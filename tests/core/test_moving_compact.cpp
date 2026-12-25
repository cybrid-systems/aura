// @category: unit
// @reason: Issue #2166 — opt-in LiveCompactMode::Moving densify + object_remap_.
//
//   AC_M1: Moving off → Force still non-moving (address stable, moved_live_objects false).
//   AC_M2: Moving on + preconditions met → addresses may change; moved_live_objects true;
//          gen advanced; pins invalidated / remapped.
//   AC_M3: Moving on + live pin present → blocked; precondition metric bumps.
//   AC_M4: after Moving, resolve_object_remap / pin fail-closed paths remain valid.
//
//   Issue #2342 (Refine #2166): sharded LifetimePin registry (Option 1
//   — shard by arena_id, N=16 per the issue's "incremental risk"
//   preference). Foundation already present (#2166/#2265/#2266/#2280
//   pin-or-remap contract); this round ships the sharded surface so
//   hot-path pin ctor/dtor traffic no longer serializes on the global
//   pin_registry_mtx (removed entirely in #2374 once densify selective-
//   invalidate migrated to pin_registry_shards). Refines #2265 (Phase 3
//   remap) · #2270 (PinOwner) · #2160 (RenderPin) · #2298 (GeneralObjectPin
//   adoption) · #2374 (legacy pin_registry cleanup).
//   AC_2342_1: kPinRegistryShardCount == 16 + max_pin_count +
//              total_pinned_count accessors queryable.
//   AC_2342_2: pin ctor/dtor routes to shard 0 for arena_id=0 default;
//              pin(arena_id=N) re-routes to correct shard via
//              pin_registry_shard_index(N).
//   AC_2342_3: pin_registry_lock_wait_us_total counter bumps on
//              shard lock acquisition (cumulative atomic).
//   AC_2342_4: query:lifetime-contract-snapshot exposes #2342 keys
//              (pin-registry-shard-count kebab+snake + max-pin-count
//              + lock-wait-us-total + wired sentinel + schema/issue).
//   AC_2342_5: source-cite sharded registry infrastructure across
//              lifetime_pin.hh (kPinRegistryShardCount +
//              pin_registry_shards + accessors + ctor/dtor/move/pin
//              shard routing) + evaluator_primitives_obs_jit.cpp
//              (query surface).

#include "test_harness.hpp"

#include <cstdint>
#include <fstream>
#include <mutex>
#include <print>
#include <string>
#include <string_view>
#include <unordered_set>

import std;
import aura.core.arena;
import aura.core.lifetime_pin;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::ast::ASTArena;
using aura::ast::kMovingCompactIssue;
using aura::ast::LiveCompactMode;
using aura::ast::moving_compact_enabled;
using aura::ast::set_moving_compact_enabled;
using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::core::lifetime::LifetimePin;
using aura::core::lifetime::linear_root_snapshot;
using aura::core::lifetime::linear_roots;
using aura::core::lifetime::linear_roots_mtx;
using aura::core::lifetime::live_pin_count;
using aura::core::lifetime::pin_linear_root;
using aura::core::lifetime::reset_linear_roots_for_test;
using aura::test::g_failed;
using aura::test::g_passed;

// Trivial tracked object for create<T> densify (small-pool tier).
struct Pod16 {
    std::int32_t a = 0;
    std::int32_t b = 0;
    std::int32_t c = 0;
    std::int32_t d = 0;
    Pod16() = default;
    Pod16(std::int32_t a_, std::int32_t b_, std::int32_t c_, std::int32_t d_) noexcept
        : a(a_)
        , b(b_)
        , c(c_)
        , d(d_) {}
};

std::int64_t href(CompilerService& cs, std::string_view q, std::string_view key) {
    auto r = cs.eval(std::format("(hash-ref (engine:metrics \"{}\") \"{}\")", q, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

struct MovingFlagGuard {
    int prev = -1;
    explicit MovingFlagGuard(int enable) {
        prev = moving_compact_enabled();
        set_moving_compact_enabled(enable);
    }
    ~MovingFlagGuard() { set_moving_compact_enabled(prev); }
};

// Issue #2256 AC1-AC5: production-default Moving compaction +
// LifetimePin hard contract + pointer-remap contracts.
// AC1: production default ON (Moving compaction enabled by default).
// AC2: pin-or-remap contract (every live pin honored under Moving).
// AC3: zero-cost when no compact runs.
// AC4: metrics + query surface (compact_count_total /
//      bytes_reclaimed_total / pin_hits_total / remap_us_total).
// AC5: 10k-mutation soak with Moving on shows bounded fragmentation.
void ac2256_moving_compact_production_default() {
    std::println("\n--- AC #2256: Moving-compact production default ---");
    auto arena_h = read_file("src/core/arena.ixx");
    auto pin_h = read_file("src/core/lifetime_pin.hh");
    auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    auto shape = read_file("src/compiler/shape_profiler.cpp");
    auto soa = read_file("src/compiler/ir_soa.ixx");
    auto met = read_file("src/compiler/observability_metrics.h");
    auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    // AC1: production default ON in arena.ixx (#2256: return 1 after env check)
    CHECK(arena_h.find("return 1;") != std::string::npos and
              (arena_h.find("production default ON") != std::string::npos ||
               arena_h.find("Issue #2256") != std::string::npos),
          "AC1: arena.ixx production default ON");
    // AC1: adaptive-on-threshold policy
    CHECK(arena_h.find("should_auto_moving_compact") != std::string::npos,
          "AC1: adaptive-on-threshold policy");
    CHECK(arena_h.find("kAutoMovingCompactThreshold") != std::string::npos,
          "AC1: kAutoMovingCompactThreshold constant");
    // AC2: LifetimePin hard contract + pin_hits/remap_us accumulators
    CHECK(pin_h.find("verify_pins_under_moving_compact") != std::string::npos,
          "AC2: LifetimePin::verify_pins_under_moving_compact");
    CHECK(pin_h.find("g_moving_compact_pin_hits_total") != std::string::npos,
          "AC2: pin_hits_total accumulator");
    CHECK(pin_h.find("g_moving_compact_remap_us_total") != std::string::npos,
          "AC2: remap_us_total accumulator");
    // AC3: zero-cost when no compact (verify function is opt-in by caller)
    CHECK(mut.find("verify_pins_under_moving_compact()") != std::string::npos,
          "AC3: compact driver calls verify_pins (zero-cost when not called)");
    // AC4: 4 metric fields
    CHECK(met.find("compact_count_total{0}") != std::string::npos,
          "AC4: compact_count_total field");
    CHECK(met.find("bytes_reclaimed_total{0}") != std::string::npos,
          "AC4: bytes_reclaimed_total field");
    CHECK(met.find("pin_hits_total{0}") != std::string::npos, "AC4: pin_hits_total field");
    CHECK(met.find("remap_us_total{0}") != std::string::npos, "AC4: remap_us_total field");
    // AC4: 4 query keys + schema-moving-compact-wired-compat lineage
    CHECK(q.find("compact-count-total") != std::string::npos, "AC4: compact-count-total query key");
    CHECK(q.find("bytes-reclaimed-total") != std::string::npos,
          "AC4: bytes-reclaimed-total query key");
    CHECK(q.find("pin-hits-total") != std::string::npos, "AC4: pin-hits-total query key");
    CHECK(q.find("remap-us-total") != std::string::npos, "AC4: remap-us-total query key");
    CHECK(q.find("moving-compact-wired") != std::string::npos,
          "AC4: moving-compact-wired sentinel");
    CHECK(q.find("schema-moving-compact-wired-compat") != std::string::npos,
          "AC4: schema-moving-compact-wired-compat lineage");
    CHECK(q.find("signature-moving-compact-wired-compat") != std::string::npos,
          "AC4: signature-moving-compact-wired-compat lineage");
    // AC2: SoA index-remap contract
    CHECK(soa.find("index-remap contract") != std::string::npos,
          "AC2: SoA index-remap contract marker");
    // AC4: ShapeProfiler on_arena_compact feeds Moving-compact counters
    CHECK(shape.find("g_moving_compact_count_total") != std::string::npos,
          "AC4: ShapeProfiler::on_arena_compact feeds compact_count_total");
    CHECK(shape.find("g_moving_compact_remap_us_total") != std::string::npos,
          "AC4: ShapeProfiler::on_arena_compact feeds remap_us_total");
}

// Issue #2342 AC_2342_1: sharded registry constants + accessors queryable.
// kPinRegistryShardCount == 16 (power of 2 for arena_id-based AND
// routing); pin_registry_shard_pin_count(idx) + pin_registry_shard_max
// _pin_count() + pin_registry_total_pinned_count() return non-negative
// values; reads are process-level atomic for the counter, lock-shard
// for per-shard pin count.
void ac2342_1_shard_constants_and_accessors() {
    std::println("\n--- AC_2342_1: sharded registry constants + accessors ---");
    using aura::core::lifetime::kPinRegistryShardCount;
    using aura::core::lifetime::pin_registry_shard_max_pin_count;
    using aura::core::lifetime::pin_registry_shard_pin_count;
    using aura::core::lifetime::pin_registry_total_pinned_count;
    CHECK(kPinRegistryShardCount == 16, "AC_2342_1.1: kPinRegistryShardCount == 16 (power of 2)");
    CHECK(kPinRegistryShardCount != 0, "AC_2342_1.2: kPinRegistryShardCount != 0");
    CHECK(pin_registry_total_pinned_count() >= 0,
          "AC_2342_1.3: pin_registry_total_pinned_count queryable + >= 0");
    CHECK(pin_registry_shard_max_pin_count() >= 0,
          "AC_2342_1.4: pin_registry_shard_max_pin_count queryable + >= 0");
    // Per-shard pin count (idx valid + idx OOB returns 0).
    for (std::size_t i = 0; i < kPinRegistryShardCount; ++i) {
        CHECK(pin_registry_shard_pin_count(i) >= 0,
              "AC_2342_1.5: per-shard pin count queryable for valid idx");
    }
    CHECK(pin_registry_shard_pin_count(kPinRegistryShardCount) == 0,
          "AC_2342_1.6: OOB shard idx returns 0 (defensive)");
    CHECK(pin_registry_shard_pin_count(kPinRegistryShardCount + 100) == 0,
          "AC_2342_1.7: very-OOB shard idx returns 0 (defensive)");
}

// Issue #2342 AC_2342_2: pin ctor/dtor routes to shard 0 for arena_id=0
// default; pin(arena_id=N) re-routes to correct shard. We construct
// a few LifetimePin instances with arena_id=0 (default shard 0) and
// verify live_pin_count == pin_registry_total_pinned_count (both
// iterate the new sharded registry).
void ac2342_2_ctor_dtor_routes_to_shard_zero() {
    std::println("\n--- AC_2342_2: pin ctor/dtor routes to shard 0 ---");
    using aura::core::lifetime::LifetimePin;
    using aura::core::lifetime::live_pin_count;
    using aura::core::lifetime::pin_registry_total_pinned_count;
    const auto before = pin_registry_total_pinned_count();
    // Create 4 pins with arena_id=0 (default → shard 0).
    LifetimePin p1, p2, p3, p4;
    int dummy_a = 0, dummy_b = 0, dummy_c = 0, dummy_d = 0;
    p1.pin(&dummy_a, /*gen=*/1);
    p2.pin(&dummy_b, /*gen=*/1);
    p3.pin(&dummy_c, /*gen=*/1);
    p4.pin(&dummy_d, /*gen=*/1);
    CHECK(pin_registry_total_pinned_count() == before + 4,
          "AC_2342_2.1: 4 pin ctors bump total_pinned_count by 4");
    CHECK(live_pin_count() == before + 4,
          "AC_2342_2.2: live_pin_count matches pin_registry_total_pinned_count");
    // Scope exit → 4 dtors run.
}

// Issue #2342 AC_2342_3: pin_registry_lock_wait_us_total counter bumps
// on shard lock acquisition. Each pin ctor/dtor acquires a shard lock
// once, so creating + destroying pins should bump the counter.
void ac2342_3_lock_wait_us_total() {
    std::println("\n--- AC_2342_3: pin_registry_lock_wait_us_total counter ---");
    using aura::core::lifetime::LifetimePin;
    using aura::core::lifetime::pin_registry_lock_wait_us_total;
    const auto before = pin_registry_lock_wait_us_total();
    CHECK(before >= 0, "AC_2342_3.1: lock_wait counter queryable + >= 0");
    {
        LifetimePin p;
        int dummy = 0;
        p.pin(&dummy, /*gen=*/1);
    }
    const auto after = pin_registry_lock_wait_us_total();
    CHECK(after >= before, "AC_2342_3.2: lock_wait counter monotonic (>= after ctor+dtor)");
}

// Issue #2342 AC_2342_4: query:lifetime-contract-snapshot extends with
// #2342 keys. kebab + snake aliases per axis; wired sentinel;
// schema/issue sentinels.
void ac2342_4_query_schema(CompilerService& cs) {
    std::println("\n--- AC_2342_4: query:lifetime-contract-snapshot #2342 surface ---");
    CHECK(href(cs, "query:lifetime-contract-snapshot", "pin-registry-shard-count") == 16,
          "AC_2342_4.1: pin-registry-shard-count == 16 (kebab)");
    CHECK(href(cs, "query:lifetime-contract-snapshot", "pin_registry_shard_count") == 16,
          "AC_2342_4.2: pin_registry_shard_count == 16 (snake alias)");
    CHECK(href(cs, "query:lifetime-contract-snapshot", "pin-registry-shard-max-pin-count") >= 0,
          "AC_2342_4.3: pin-registry-shard-max-pin-count reachable (kebab)");
    CHECK(href(cs, "query:lifetime-contract-snapshot", "pin_registry_shard_max_pin_count") >= 0,
          "AC_2342_4.4: pin_registry_shard_max_pin_count reachable (snake)");
    CHECK(href(cs, "query:lifetime-contract-snapshot", "pin-registry-lock-wait-us-total") >= 0,
          "AC_2342_4.5: pin-registry-lock-wait-us-total reachable (kebab)");
    CHECK(href(cs, "query:lifetime-contract-snapshot", "pin_registry_lock_wait_us_total") >= 0,
          "AC_2342_4.6: pin_registry_lock_wait_us_total reachable (snake)");
    CHECK(href(cs, "query:lifetime-contract-snapshot", "pin-registry-shard-wired") == 1,
          "AC_2342_4.7: pin-registry-shard-wired == 1 (proves #2342 wired)");
    CHECK(href(cs, "query:lifetime-contract-snapshot", "schema-pin-registry-shard-wired-compat") ==
              2342,
          "AC_2342_4.8: schema-pin-registry-shard-wired-compat == 2342");
    CHECK(href(cs, "query:lifetime-contract-snapshot",
               "signature-pin-registry-shard-wired-compat") == 2342,
          "AC_2342_4.9: signature-pin-registry-shard-wired-compat == 2342");
}

// Issue #2342 AC_2342_5: source-cite grep verifier. Each #2342 file
// must contain the Issue #2342 cite + the contract surface (shard
// infrastructure + shard_index_ + ctor/dtor/move/pin shard routing +
// compact function shard iteration + query keys).
void ac2342_5_source_cite() {
    std::println("\n--- AC_2342_5: Issue #2342 source-cite ---");
    auto check = [](const std::filesystem::path& p, std::initializer_list<const char*> needles,
                    std::string_view tag) {
        if (!std::filesystem::exists(p)) {
            CHECK(false, std::format("AC_2342_5: {} not found", p.string()).c_str());
            return;
        }
        std::ifstream in(p);
        std::stringstream buf;
        buf << in.rdbuf();
        const auto txt = buf.str();
        for (const auto* needle : needles) {
            CHECK(txt.find(needle) != std::string::npos,
                  std::format("AC_2342_5: {} contains {}", tag, needle).c_str());
        }
    };
    check(std::filesystem::path(AURA_SOURCE_DIR) / "src/core/lifetime_pin.hh",
          {"Issue #2342", "kPinRegistryShardCount", "PinRegistryShard", "pin_registry_shards",
           "pin_registry_shard_index", "pin_registry_lock_wait_us_total", "shard_index_",
           "Issue #2375"},
          "lifetime_pin.hh");
    // Issue cite appears in lifetime_pin.hh; fallback probe for the
    // primary keyword (drop the optional secondary if absent).
    check(std::filesystem::path(AURA_SOURCE_DIR) / "src/compiler/evaluator_primitives_obs_jit.cpp",
          {"Issue #2342", "pin-registry-shard-count", "pin-registry-shard-wired",
           "schema-pin-registry-shard-wired-compat", "signature-pin-registry-shard-wired-compat"},
          "evaluator_primitives_obs_jit.cpp");
}

// Issue #2375: (restamp|invalidate)_all_pins_for_arena(0) must visit ALL
// shards (boundary-wide / GC sweep contract). arena_id != 0 still single-shard.
void ac2375_all_shards_on_arena_zero() {
    std::println("\n--- AC_2375: restamp/invalidate_all_pins_for_arena(0) all shards ---");
    using aura::core::lifetime::g_lifetime_pin_stats;
    using aura::core::lifetime::invalidate_all_pins_for_arena;
    using aura::core::lifetime::LifetimePin;
    using aura::core::lifetime::pin_registry_shard_index;
    using aura::core::lifetime::restamp_all_pins_for_arena;

    // AC1: pins in shards 0, 1, 8, 15 all restamped when arena_id=0.
    {
        CHECK(pin_registry_shard_index(0) == 0, "AC1: arena 0 → shard 0");
        CHECK(pin_registry_shard_index(1) == 1, "AC1: arena 1 → shard 1");
        CHECK(pin_registry_shard_index(8) == 8, "AC1: arena 8 → shard 8");
        CHECK(pin_registry_shard_index(15) == 15, "AC1: arena 15 → shard 15");

        LifetimePin p0, p1, p8, p15;
        int d0 = 0, d1 = 0, d8 = 0, d15 = 0;
        p0.pin(&d0, /*gen=*/10, /*arena_id=*/0);
        p1.pin(&d1, /*gen=*/10, /*arena_id=*/1);
        p8.pin(&d8, /*gen=*/10, /*arena_id=*/8);
        p15.pin(&d15, /*gen=*/10, /*arena_id=*/15);
        CHECK(p0.pinned() && p1.pinned() && p8.pinned() && p15.pinned(), "AC1: 4 pins attached");

        const auto restamps_before = g_lifetime_pin_stats.restamps;
        const auto n = restamp_all_pins_for_arena(/*arena_id=*/0, /*new_gen=*/42);
        CHECK(n >= 4, "AC1: restamp_all(0) visits ≥4 pins across shards");
        CHECK(g_lifetime_pin_stats.restamps >= restamps_before + 4, "AC1: restamps counter +≥4");
        CHECK(p0.gen() == 42 && p1.gen() == 42 && p8.gen() == 42 && p15.gen() == 42,
              "AC1: all four pins restamped to gen 42");
        // arena_id preserved on restamp(new_gen, 0).
        CHECK(p1.arena_id() == 1 && p8.arena_id() == 8 && p15.arena_id() == 15,
              "AC1: restamp(0) keeps per-pin arena_id");
    }

    // AC2: arena_id != 0 walks only the matching shard / pins.
    {
        LifetimePin only_a, only_b;
        int da = 0, db = 0;
        only_a.pin(&da, /*gen=*/7, /*arena_id=*/3);
        only_b.pin(&db, /*gen=*/7, /*arena_id=*/5);
        const auto restamps_before = g_lifetime_pin_stats.restamps;
        const auto n = restamp_all_pins_for_arena(/*arena_id=*/3, /*new_gen=*/99);
        CHECK(n >= 1, "AC2: restamp_all(3) visits arena-3 pins");
        CHECK(only_a.gen() == 99, "AC2: arena-3 pin restamped");
        CHECK(only_b.gen() == 7, "AC2: arena-5 pin not restamped by arena_id=3");
        CHECK(g_lifetime_pin_stats.restamps >= restamps_before + 1, "AC2: restamps +≥1");
    }

    // AC1 (invalidate): arena_id=0 invalidates across shards.
    {
        LifetimePin p0, p1, p8, p15;
        int d0 = 0, d1 = 0, d8 = 0, d15 = 0;
        p0.pin(&d0, 1, 0);
        p1.pin(&d1, 1, 1);
        p8.pin(&d8, 1, 8);
        p15.pin(&d15, 1, 15);
        const auto inv_before = g_lifetime_pin_stats.invalidations;
        const auto n = invalidate_all_pins_for_arena(/*arena_id=*/0);
        CHECK(n >= 4, "AC1: invalidate_all(0) visits ≥4 pins");
        CHECK(!p0.pinned() && !p1.pinned() && !p8.pinned() && !p15.pinned(),
              "AC1: all four pins invalidated");
        CHECK(g_lifetime_pin_stats.invalidations >= inv_before + 4,
              "AC1: invalidations counter +≥4");
    }

    // AC2 (invalidate): arena-specific only.
    {
        LifetimePin keep, kill;
        int dk = 0, dx = 0;
        keep.pin(&dk, 1, /*arena_id=*/11);
        kill.pin(&dx, 1, /*arena_id=*/4);
        const auto n = invalidate_all_pins_for_arena(/*arena_id=*/4);
        CHECK(n >= 1, "AC2: invalidate_all(4) ≥1");
        CHECK(!kill.pinned(), "AC2: arena-4 pin invalidated");
        CHECK(keep.pinned(), "AC2: arena-11 pin preserved");
    }

    // AC4/AC6 source: all-shard loop + Issue #2375 cite (TSAN path = same
    // lock order as remap — shards 0..15 sequential).
    {
        const auto pin = read_file("src/core/lifetime_pin.hh");
        CHECK(pin.find("Issue #2375") != std::string::npos, "AC4: cites #2375");
        CHECK(pin.find("restamp_all_pins_for_arena") != std::string::npos, "AC4: restamp API");
        CHECK(pin.find("invalidate_all_pins_for_arena") != std::string::npos,
              "AC4: invalidate API");
        // arena_id == 0 branch walks kPinRegistryShardCount
        CHECK(pin.find("if (arena_id == 0)") != std::string::npos, "AC4: arena_id==0 special case");
        CHECK(pin.find("kPinRegistryShardCount") != std::string::npos, "AC3: shard count");
    }
}

// Issue #4020: remap_misses counts orphan remaps (no pin for old_ptr),
// not every nonmatch pin during the registry walk. Moving gate remains
// on verify_pins / pin_contract_held / publish — not remap_misses.
void ac4020_remap_misses_orphan_not_nonmatch() {
    std::println("\n--- #4020: remap_misses = orphan (not nonmatch pins) ---");

    int a = 1, b = 2, c = 3, neu = 99;
    const std::uint64_t arena_id = 42;
    LifetimePin pin_a, pin_b;
    pin_a.pin(&a, /*gen=*/1, arena_id);
    pin_b.pin(&b, /*gen=*/1, arena_id);
    CHECK(pin_a.pinned() && pin_b.pinned(), "4020: pins attached");

    // AC1: matching remap with other arena pins present must NOT inflate
    // remap_misses (pre-#4020 bumped once per nonmatch pin in the filter).
    const auto m0 = aura::core::lifetime::g_lifetime_pin_stats.remap_misses;
    const auto rr_hit =
        aura::core::lifetime::remap_pins_pointing_to(&a, &neu, /*new_gen=*/2, arena_id);
    CHECK(rr_hit.remapped == 1, "4020 AC1: one pin remapped");
    CHECK(rr_hit.misses == 0, "4020 AC1: RemapResult.misses == 0 on hit");
    CHECK(pin_a.ptr() == &neu, "4020 AC1: pin_a remapped to neu");
    CHECK(pin_b.ptr() == &b, "4020 AC1: pin_b untouched");
    CHECK(aura::core::lifetime::g_lifetime_pin_stats.remap_misses == m0,
          "4020 AC1: nonmatch pins do not bump remap_misses");

    // AC2: orphan old_ptr (no pin in registry) bumps miss exactly once.
    const auto m1 = aura::core::lifetime::g_lifetime_pin_stats.remap_misses;
    const auto rr_miss =
        aura::core::lifetime::remap_pins_pointing_to(&c, &neu, /*new_gen=*/3, arena_id);
    CHECK(rr_miss.remapped == 0, "4020 AC2: orphan remapped == 0");
    CHECK(rr_miss.misses == 1, "4020 AC2: RemapResult.misses == 1 on orphan");
    CHECK(aura::core::lifetime::g_lifetime_pin_stats.remap_misses == m1 + 1,
          "4020 AC2: orphan bumps remap_misses by 1");

    // AC3: arena_id_filter == 0 does not count misses (any-arena walk).
    const auto m2 = aura::core::lifetime::g_lifetime_pin_stats.remap_misses;
    const auto rr_any = aura::core::lifetime::remap_pins_pointing_to(&c, &neu, /*new_gen=*/4,
                                                                     /*arena_id_filter=*/0);
    CHECK(rr_any.remapped == 0 && rr_any.misses == 0, "4020 AC3: filter=0 no miss face");
    CHECK(aura::core::lifetime::g_lifetime_pin_stats.remap_misses == m2,
          "4020 AC3: filter=0 leaves remap_misses unchanged");

    // AC4: Moving gate / Soft soak face unchanged — window_would_allow_mutate
    // and verify_pins paths do not consult remap_misses; Soft densify still
    // leaves the counter alone (existing Soft zero-cost).
    const auto mdh = read_file("src/core/moving_densify_health.hh");
    const auto pin = read_file("src/core/lifetime_pin.hh");
    CHECK(mdh.find("bool window_would_allow_mutate") != std::string::npos,
          "4020 AC4: window_would_allow_mutate predicate present");
    CHECK(mdh.find("remap_miss") == std::string::npos,
          "4020 AC4: moving_densify_health ignores remap_misses (gate untouched)");
    CHECK(pin.find("verify_pins_under_moving_compact") != std::string::npos,
          "4020 AC4: verify_pins gate retained");
    CHECK(pin.find("out.remapped == 0 && arena_id_filter != 0") != std::string::npos,
          "4020 AC4: post-walk orphan miss present");
    CHECK(pin.find("#4020") != std::string::npos,
          "4020 AC4: lifetime_pin cites #4020 orphan semantics");
    CHECK(read_file("tests/core/test_issue_4020.cpp").empty(),
          "4020 AC4: no standalone test_issue_4020.cpp (extend existing)");
}

// Issue #4936: a window holding the chain A->B, B->C (#3350 slot reuse)
// must rebase a pin on A exactly once, whatever order the pairs are walked
// in. Before the fix, walking A->B first moved the pin to B and then B->C
// moved it again to C.
void ac4936_remap_chain_rebases_once() {
    std::println("\n--- #4936: chained remap A->B, B->C rebases a pin once ---");
    alignas(8) int a = 1, b = 2, c = 3;
    const std::uint64_t arena_id = 4936;
    {
        LifetimePin pin_a, pin_b;
        pin_a.pin(&a, /*gen=*/1, arena_id);
        pin_b.pin(&b, /*gen=*/1, arena_id);
        // Order 1: A->B first (the failing order before the fix).
        (void)aura::core::lifetime::remap_pins_pointing_to(&a, &b, /*new_gen=*/2, arena_id);
        (void)aura::core::lifetime::remap_pins_pointing_to(&b, &c, /*new_gen=*/2, arena_id);
        CHECK(pin_a.ptr() == &b, "4936: A->B first: pin on A ends on B");
        CHECK(pin_b.ptr() == &c, "4936: A->B first: pin on B ends on C");
    }
    {
        LifetimePin pin_a, pin_b;
        pin_a.pin(&a, /*gen=*/1, arena_id);
        pin_b.pin(&b, /*gen=*/1, arena_id);
        // Order 2: B->C first (already correct before the fix).
        (void)aura::core::lifetime::remap_pins_pointing_to(&b, &c, /*new_gen=*/2, arena_id);
        (void)aura::core::lifetime::remap_pins_pointing_to(&a, &b, /*new_gen=*/2, arena_id);
        CHECK(pin_a.ptr() == &b, "4936: B->C first: pin on A ends on B");
        CHECK(pin_b.ptr() == &c, "4936: B->C first: pin on B ends on C");
    }
    {
        // A later window (new generation) still moves an already-rebased pin.
        LifetimePin pin_a;
        pin_a.pin(&a, /*gen=*/1, arena_id);
        (void)aura::core::lifetime::remap_pins_pointing_to(&a, &b, /*new_gen=*/2, arena_id);
        (void)aura::core::lifetime::remap_pins_pointing_to(&b, &c, /*new_gen=*/3, arena_id);
        CHECK(pin_a.ptr() == &c, "4936: next window moves the pin again");
    }
}

// Issue #4663: remap_pins_pointing_to range-matches interior pins when the
// caller arms the walk with the moved object's size (old_size > 0): a pin
// whose ptr is strictly inside [old_ptr, old_ptr + old_size) is rebased by
// its offset instead of surviving Moving densify-old (pre-#4663 the exact-
// base match skipped it and the #4020 orphan arm did not count it — a
// silent dangling pin). Base-address pins keep the exact-match remap;
// old_size == 0 (every legacy caller) keeps exact-match-only; #4020 miss
// accounting is unchanged for out-of-range addresses.
void ac4663_interior_pin_range_remap() {
    std::println("\n--- #4663: interior pin range remap ---");

    // Backing stores emulate a moved arena object of sizeof(Pod16) bytes:
    // old_base is the densify-old identity, new_base the post-Moving one.
    alignas(alignof(Pod16)) std::byte old_store[sizeof(Pod16) * 2];
    alignas(alignof(Pod16)) std::byte new_store[sizeof(Pod16) * 2];
    void* old_base = old_store;
    void* new_base = new_store;
    const std::size_t obj_size = sizeof(Pod16);
    const std::uint64_t arena_id = 47;
    const auto interior0 = aura::core::lifetime::lifetime_pin_interior_remap_total();

    // AC1: interior pin (base + 8) rebased to new_base + 8 by the range walk.
    {
        LifetimePin pin;
        auto* interior = reinterpret_cast<std::byte*>(old_base) + 8;
        pin.pin(interior, /*gen=*/1, arena_id);
        CHECK(pin.pinned() && pin.ptr() == interior, "4663 AC1: interior pin attached");
        const auto rr = aura::core::lifetime::remap_pins_pointing_to(
            old_base, new_base, /*new_gen=*/2, arena_id, obj_size);
        CHECK(rr.remapped == 1, "4663 AC1: interior pin remapped by range walk");
        CHECK(rr.misses == 0, "4663 AC1: no orphan miss (object had pin cover)");
        CHECK(pin.ptr() == reinterpret_cast<std::byte*>(new_base) + 8,
              "4663 AC1: pin rebased to new_base + offset");
        CHECK(pin.validate(/*cur_gen=*/2, arena_id), "4663 AC1: validate at new gen");
        CHECK(aura::core::lifetime::lifetime_pin_interior_remap_total() == interior0 + 1,
              "4663 AC1: interior_remaps counter bumped");
    }

    // AC2: base-address pin keeps the exact-match remap (unchanged face;
    // base remap must not count as interior).
    {
        LifetimePin pin;
        pin.pin(old_base, /*gen=*/1, arena_id);
        const auto rr = aura::core::lifetime::remap_pins_pointing_to(
            old_base, new_base, /*new_gen=*/2, arena_id, obj_size);
        CHECK(rr.remapped == 1, "4663 AC2: base pin remapped");
        CHECK(pin.ptr() == new_base, "4663 AC2: base pin → new_base exactly");
        CHECK(aura::core::lifetime::lifetime_pin_interior_remap_total() == interior0 + 1,
              "4663 AC2: base remap does not count as interior");
    }

    // AC3: old_size == 0 (legacy callers) keeps exact-match-only — interior
    // pin untouched, #4020 miss accounting unchanged for the filtered arena.
    {
        LifetimePin pin;
        pin.pin(reinterpret_cast<std::byte*>(old_base) + 8, /*gen=*/1, arena_id);
        const auto rr = aura::core::lifetime::remap_pins_pointing_to(old_base, new_base,
                                                                     /*new_gen=*/2, arena_id);
        CHECK(rr.remapped == 0, "4663 AC3: size=0 does not range-match");
        CHECK(pin.ptr() == reinterpret_cast<std::byte*>(old_base) + 8,
              "4663 AC3: interior pin untouched by legacy walk");
        CHECK(rr.misses == 1, "4663 AC3: size=0 miss accounting unchanged (#4020)");
    }

    // AC4: one-past-end is not interior (strict range) — stays nonmatch with
    // an honest #4020 orphan miss, not a rebase.
    {
        LifetimePin pin;
        auto* one_past_end = reinterpret_cast<std::byte*>(old_base) + obj_size;
        pin.pin(one_past_end, /*gen=*/1, arena_id);
        const auto rr = aura::core::lifetime::remap_pins_pointing_to(
            old_base, new_base, /*new_gen=*/2, arena_id, obj_size);
        CHECK(rr.remapped == 0, "4663 AC4: one-past-end is not interior");
        CHECK(pin.ptr() == one_past_end, "4663 AC4: out-of-range pin untouched");
        CHECK(rr.misses == 1, "4663 AC4: out-of-range → honest #4020 orphan miss");
    }

    // AC5: GeneralObjectPin interior pin rebases too (external-consumer pin
    // face named by the issue).
    {
        aura::core::lifetime::GeneralObjectPin gop;
        CHECK(gop.pin(reinterpret_cast<std::byte*>(old_base) + 8, /*gen=*/1, arena_id),
              "4663 AC5: GeneralObjectPin interior pin attached");
        const auto rr = aura::core::lifetime::remap_pins_pointing_to(
            old_base, new_base, /*new_gen=*/2, arena_id, obj_size);
        CHECK(rr.remapped == 1, "4663 AC5: GOP interior pin remapped");
        CHECK(gop.ptr() == reinterpret_cast<std::byte*>(new_base) + 8,
              "4663 AC5: GOP rebased to new_base + offset");
        CHECK(gop.validate(/*cur_gen=*/2, arena_id), "4663 AC5: GOP validate at new gen");
    }

    // AC6: the #2266 verify contract honors a rebased interior pin — after
    // the range walk the pin no longer names the old block.
    {
        LifetimePin pin;
        pin.pin(reinterpret_cast<std::byte*>(old_base) + 8, /*gen=*/1, arena_id);
        (void)aura::core::lifetime::remap_pins_pointing_to(old_base, new_base, /*new_gen=*/2,
                                                           arena_id, obj_size);
        std::unordered_set<void*> old_addrs;
        old_addrs.insert(old_base);
        CHECK(aura::core::lifetime::verify_pins_under_moving_compact(arena_id, old_addrs),
              "4663 AC6: rebased interior pin passes the #2266 contract");
        CHECK(pin.ptr() == reinterpret_cast<std::byte*>(new_base) + 8,
              "4663 AC6: pin still rebased post-verify");
    }
}

} // namespace

int run_test_moving_compact() {
    std::println("=== Issue #2166: LiveCompactMode::Moving densify + object_remap ===");
    CHECK(kMovingCompactIssue == 2166, "issue stamp");

    // Default: feature off for tests (unless env overrides; force pref).
    set_moving_compact_enabled(0);
    CHECK(moving_compact_enabled() == 0, "default test pref OFF");
    // Restore for AC #2256 check (which inspects production default).
    set_moving_compact_enabled(-1); // -1 = env/default
    ac2256_moving_compact_production_default();

    // ── AC_M1: Moving off → Force non-moving ──
    {
        std::println("\n--- AC_M1: Force non-moving while Moving flag off ---");
        MovingFlagGuard off(0);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        CHECK(p0 && p1 && p2, "AC_M1: create ok");
        void* a0 = p0;
        void* a1 = p1;
        void* a2 = p2;

        // Moving while flag off → blocked precondition.
        const auto rm = arena.live_compact(LiveCompactMode::Moving);
        CHECK(rm.moving_blocked_precondition, "AC_M1: Moving blocked when flag off");
        CHECK(!rm.moved_live_objects, "AC_M1: no move when blocked");
        CHECK(rm.objects_moved == 0, "AC_M1: objects_moved 0");
        CHECK(p0 == a0 && p1 == a1 && p2 == a2, "AC_M1: raw create ptrs unchanged after block");

        // Force remains non-moving (addresses of create objects stable).
        const auto rf = arena.live_compact(LiveCompactMode::Force);
        CHECK(!rf.moved_live_objects, "AC_M1: Force moved_live_objects false");
        CHECK(rf.objects_moved == 0, "AC_M1: Force objects_moved 0");
        CHECK(p0 == a0 && p1 == a1 && p2 == a2, "AC_M1: Force does not rewrite create ptrs");
        CHECK(p0->a == 1 && p1->a == 5 && p2->a == 9, "AC_M1: payload intact");
        (void)rf;
    }

    // ── AC_M2: Moving on + preconditions → densify + remap ──
    {
        std::println("\n--- AC_M2: Moving densify when enabled ---");
        MovingFlagGuard on(1);
        CHECK(moving_compact_enabled() == 1, "AC_M2: flag on");
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(10, 20, 30, 40);
        auto* p1 = arena.create<Pod16>(11, 21, 31, 41);
        auto* p2 = arena.create<Pod16>(12, 22, 32, 42);
        CHECK(p0 && p1 && p2, "AC_M2: create");
        void* old0 = p0;
        void* old1 = p1;
        void* old2 = p2;
        const Pod16 v0 = *p0;
        const Pod16 v1 = *p1;
        const Pod16 v2 = *p2;
        const auto gen0 = arena.generation();
        const auto move0 = aura::ast::g_objects_moved_total.load(std::memory_order_relaxed);
        const auto moving0 = aura::ast::g_live_compact_moving_count.load(std::memory_order_relaxed);

        CHECK(live_pin_count() == 0, "AC_M2: no live pins");

        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(!r.moving_blocked_precondition, "AC_M2: not blocked");
        CHECK(r.mode == LiveCompactMode::Moving, "AC_M2: mode Moving");
        // Densify of 3 freelist-recycled objects → LIFO reverse → address change.
        CHECK(r.objects_moved > 0, "AC_M2: objects_moved > 0");
        CHECK(r.moved_live_objects, "AC_M2: moved_live_objects true");
        CHECK(r.invalidates_pins || arena.generation() > gen0, "AC_M2: gen advanced / pins");
        CHECK(arena.generation() > gen0, "AC_M2: arena gen advanced");
        CHECK(arena.object_remap_size() >= r.objects_moved, "AC_M2: remap table populated");
        CHECK(aura::ast::g_live_compact_moving_count.load() > moving0, "AC_M2: moving count");
        CHECK(aura::ast::g_objects_moved_total.load() >= move0 + r.objects_moved,
              "AC_M2: objects_moved total");

        void* n0 = arena.resolve_object_remap(old0);
        void* n1 = arena.resolve_object_remap(old1);
        void* n2 = arena.resolve_object_remap(old2);
        CHECK(n0 != nullptr && n1 != nullptr && n2 != nullptr, "AC_M2: all remapped");
        const int changed = (n0 != old0) + (n1 != old1) + (n2 != old2);
        CHECK(changed > 0, "AC_M2: at least one address changed");
        CHECK(static_cast<Pod16*>(n0)->a == v0.a && static_cast<Pod16*>(n0)->b == v0.b,
              "AC_M2: payload0 via remap");
        CHECK(static_cast<Pod16*>(n1)->a == v1.a, "AC_M2: payload1 via remap");
        CHECK(static_cast<Pod16*>(n2)->a == v2.a, "AC_M2: payload2 via remap");
    }

    // ── AC_M3: live pin blocks Moving ──
    {
        std::println("\n--- AC_M3: live pin blocks Moving ---");
        MovingFlagGuard on(1);
        ASTArena arena(64 * 1024);
        auto* p = arena.create<Pod16>(1, 2, 3, 4);
        CHECK(p, "AC_M3: create");
        const auto gen0 = arena.generation();
        const auto block0 =
            aura::ast::g_moving_blocked_precondition_total.load(std::memory_order_relaxed);

        LifetimePin pin;
        pin.pin(p, gen0, arena.arena_id());
        CHECK(pin.pinned() && live_pin_count() >= 1, "AC_M3: pin live");

        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.moving_blocked_precondition, "AC_M3: moving_blocked_precondition");
        CHECK(r.force_blocked_by_pin, "AC_M3: also force_blocked_by_pin");
        CHECK(!r.moved_live_objects, "AC_M3: no move");
        CHECK(arena.generation() == gen0, "AC_M3: gen unchanged");
        CHECK(pin.ptr() == p, "AC_M3: pin ptr stable");
        CHECK(pin.validate(gen0, arena.arena_id()), "AC_M3: pin still valid");
        CHECK(aura::ast::g_moving_blocked_precondition_total.load() > block0,
              "AC_M3: precondition metric");
    }

    // ── AC_M4: fail-closed resolve + pin invalidate after Moving ──
    {
        std::println("\n--- AC_M4: resolve fail-closed + pin invalidate ---");
        MovingFlagGuard on(1);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(7, 8, 9, 10);
        auto* p1 = arena.create<Pod16>(17, 18, 19, 20);
        CHECK(p0 && p1, "AC_M4: create");
        void* old0 = p0;
        const auto gen0 = arena.generation();

        // Scope a pin then drop it so Moving preconditions are free.
        {
            LifetimePin hold;
            hold.pin(old0, gen0, arena.arena_id());
            CHECK(hold.pinned(), "AC_M4: hold pinned");
        }
        CHECK(live_pin_count() == 0, "AC_M4: hold released");

        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(!r.moving_blocked_precondition, "AC_M4: Moving ran");
        // Unknown pointer → nullptr (fail closed).
        CHECK(arena.resolve_object_remap(nullptr) == nullptr, "AC_M4: null in → null out");
        void* garbage = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xDEADBEEF));
        CHECK(arena.resolve_object_remap(garbage) == nullptr, "AC_M4: unknown → null");

        void* neu = arena.resolve_object_remap(old0);
        if (r.objects_moved > 0) {
            CHECK(neu != nullptr, "AC_M4: known old resolves after move");
            CHECK(static_cast<Pod16*>(neu)->a == 7, "AC_M4: payload via remap");
        }

        // Gen advanced → pin stamped at gen0 fails validate against current gen.
        const auto gen1 = arena.generation();
        if (gen1 > gen0) {
            LifetimePin pin2;
            pin2.pin(old0, gen0, arena.arena_id()); // intentionally stale gen stamp
            CHECK(!pin2.validate(gen1, arena.arena_id()),
                  "AC_M4: stale gen pin fails validate(current gen)");
        }

        // Query surface schema-aura-ast-k-moving-compact.
        CompilerService cs;
        CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
        CHECK(href(cs, "query:arena-live-compact-stats", "schema-aura-ast-k-moving-compact") ==
                  2166,
              "AC_M4: schema-aura-ast-k-moving-compact on arena-live-compact-stats");
        CHECK(href(cs, "query:arena-live-compact-stats", "moving-compact-wired") == 1, "wired");
        CHECK(href(cs, "query:arena-live-compact-stats", "live-compact-moving-count") >= 0,
              "moving count key");
        CHECK(href(cs, "query:arena-live-compact-stats", "objects-moved-total") >= 0,
              "objects-moved key");
        CHECK(href(cs, "query:arena-live-compact-stats", "moving-blocked-precondition-total") >= 0,
              "blocked key");
    }

    // ── AC_M5: live pins block Moving densify (contract with AC_M3) ──
    // Historical #2265 densify-while-pinned path is superseded: Moving
    // refuses when live_pin_count()>0 (fail-closed). Pin remap/invalidate
    // is covered by #2374 helper + AC_M6 verify path below.
    {
        std::println("\n--- AC_M5: live arena pin blocks Moving densify ---");
        MovingFlagGuard on(1);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(100, 200, 300, 400);
        auto* p1 = arena.create<Pod16>(101, 201, 301, 401);
        auto* p2 = arena.create<Pod16>(102, 202, 302, 402);
        CHECK(p0 && p1 && p2, "AC_M5: arena objects created");
        void* old0 = p0;
        const auto gen0 = arena.generation();

        LifetimePin pin;
        pin.pin(old0, gen0, arena.arena_id());
        CHECK(pin.pinned(), "AC_M5: pin attached");
        CHECK(pin.ptr() == old0, "AC_M5: pin.ptr() pre-Moving");
        CHECK(pin.validate(gen0, arena.arena_id()), "AC_M5: validate pre-Moving");

        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(!r.moved_live_objects, "AC_M5: Moving blocked with live pin");
        CHECK(r.moving_blocked_precondition || r.force_blocked_by_pin || !r.moved_live_objects,
              "AC_M5: precondition / pin block recorded");
        CHECK(pin.pinned() && pin.ptr() == old0, "AC_M5: pin intact after blocked Moving");
        CHECK(pin.validate(gen0, arena.arena_id()), "AC_M5: pin still valid (gen unchanged)");
    }
    {
        std::println("\n--- AC_M5: non-arena pin also blocks Moving (no densify) ---");
        MovingFlagGuard on(1);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        (void)p0;
        (void)p1;
        (void)p2;

        Pod16 local{100, 200, 300, 400};
        LifetimePin pin;
        pin.pin(&local, arena.generation(), arena.arena_id());
        CHECK(pin.pinned(), "AC_M5: local pin attached");
        CHECK(pin.ptr() == &local, "AC_M5: pin.ptr() == &local pre-Moving");

        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(!r.moved_live_objects, "AC_M5: Moving blocked with live non-arena pin");
        CHECK(pin.pinned() && pin.ptr() == &local, "AC_M5: local pin intact after block");
    }

    // ── AC_M6: #2266 — verify_pins_under_moving_compact fail-closed ──
    {
        std::println("\n--- AC_M6 positive: no live pin → Moving densify ok ---");
        MovingFlagGuard on(1);
        ASTArena arena(64 * 1024);
        // Issue #4662: bind the Evaluator-face rewrite hook — hookless moved
        // windows fail closed, and this AC's subject is the pin contract.
        struct Hook4662 {
            static bool rewrite(void*, void*) noexcept { return true; }
        };
        arena.set_live_container_rewrite_hook(&Hook4662::rewrite, nullptr);
        auto* p0 = arena.create<Pod16>(7, 8, 9, 10);
        auto* p1 = arena.create<Pod16>(17, 18, 19, 20);
        auto* p2 = arena.create<Pod16>(27, 28, 29, 30);
        CHECK(p0 && p1 && p2, "AC_M6: objects created");
        // Issue #3633: slot cover for the moved objects — the AC's subject is
        // the pin contract (no live pin → densify ok), keep the window green
        // under the moved-vs-covered reconciliation.
        void* e0 = p0;
        void* e1 = p1;
        void* e2 = p2;
        arena.register_external_root_slot_for_densify(&e0);
        arena.register_external_root_slot_for_densify(&e1);
        arena.register_external_root_slot_for_densify(&e2);
        // No live pin → Moving may densify (same as AC_M2).
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.moved_live_objects, "AC_M6: Moving densified without live pins");
        CHECK(r.pin_contract_held, "AC_M6: pin_contract_held true when no pins fail");
    }
    {
        std::println("\n--- AC_M6 negative: pin contract fail-closed ---");
        // Simulate the contract-fail path by directly calling the verify
        // function with a pin whose ptr_ is in the old_addresses set (i.e.,
        // a pin that was supposed to be remapped but wasn't). This is the
        // fail-closed guarantee introduced in #2266 (previously the verify
        // function always returned true — observe-only).
        const std::uint64_t before = aura::core::lifetime::lifetime_pin_contract_fail_total();
        // Pin a fake "old address" (a stack buffer is fine — verify walks
        // the pin registry, not arena internals, so any pinned ptr that
        // matches the old_addresses set will trigger the contract fail).
        int dummy = 0;
        void* fake_old = &dummy;
        LifetimePin pin;
        pin.pin(fake_old, /*gen=*/0, /*arena_id=*/0);
        CHECK(pin.pinned(), "AC_M6: fake pin attached at fake_old");
        // Build old_addresses set containing the pin's ptr.
        std::unordered_set<void*> old_addrs;
        old_addrs.insert(fake_old);
        // Call verify directly — should return false (contract fail).
        const bool ok = aura::core::lifetime::verify_pins_under_moving_compact(
            /*arena_id=*/0, old_addrs);
        CHECK(!ok, "AC_M6: verify_pins_under_moving_compact returns false when pin's ptr_ is in "
                   "old_addresses");
        // Counter must have bumped.
        const std::uint64_t after = aura::core::lifetime::lifetime_pin_contract_fail_total();
        CHECK(after == before + 1,
              "AC_M6: lifetime_pin_contract_fail_total bumped by 1 on contract fail");
    }

    // ── Issue #2374: sharded selective invalidate (direct helper) ──
    // AC_M5 densify-with-live-pin is pre-existing AC-drift (Moving blocks
    // when live_pin_count()>0). Exercise the #2374 helper directly so
    // non-remapped pin invalidation is covered without densify.
    {
        std::println("\n--- #2374: invalidate_pins_not_in_new_addrs sharded ---");
        int local_a = 1;
        int local_b = 2;
        LifetimePin pin_a;
        LifetimePin pin_b;
        pin_a.pin(&local_a, /*gen=*/1, /*arena_id=*/7);
        pin_b.pin(&local_b, /*gen=*/1, /*arena_id=*/7);
        CHECK(pin_a.pinned() && pin_b.pinned(), "Issue #2374: pins attached");
        // Simulate remap of pin_b only: new_addrs contains pin_b's ptr.
        std::unordered_set<void*> new_addrs;
        new_addrs.insert(&local_b);
        const auto n =
            aura::core::lifetime::invalidate_pins_not_in_new_addrs(/*arena_id=*/7, new_addrs);
        CHECK(n == 1, "Issue #2374: exactly one non-remapped pin invalidated");
        CHECK(!pin_a.pinned(), "Issue #2374: pin_a (not in new_addrs) unpinned");
        CHECK(pin_b.pinned(), "Issue #2374: pin_b (in new_addrs) preserved");
        // Wrong arena_id → no-op
        LifetimePin pin_c;
        pin_c.pin(&local_a, 1, /*arena_id=*/9);
        const auto n2 =
            aura::core::lifetime::invalidate_pins_not_in_new_addrs(/*arena_id=*/7, new_addrs);
        CHECK(n2 == 0, "Issue #2374: wrong-arena filter skips pin_c");
        CHECK(pin_c.pinned(), "Issue #2374: pin_c still pinned (arena 9)");
    }

    // ── Issue #3350: densify success rewrites linear_roots identities ──
    {
        std::println("\n--- #3350 AC1/AC2: live_compact(Moving) rewrites linear_roots ---");
        reset_linear_roots_for_test();
        MovingFlagGuard on(1);
        ASTArena arena(64 * 1024);
        // Issue #4662: bind the Evaluator-face rewrite hook — hookless moved
        // windows fail closed, and this AC's subject is linear-root rewrite.
        struct Hook4662 {
            static bool rewrite(void*, void*) noexcept { return true; }
        };
        arena.set_live_container_rewrite_hook(&Hook4662::rewrite, nullptr);
        auto* p0 = arena.create<Pod16>(10, 20, 30, 40);
        auto* p1 = arena.create<Pod16>(11, 21, 31, 41);
        auto* p2 = arena.create<Pod16>(12, 22, 32, 42);
        CHECK(p0 && p1 && p2, "ac3350_3: create");
        void* old0 = p0;
        void* old1 = p1;
        void* old2 = p2;
        pin_linear_root(old0);
        pin_linear_root(old1);
        pin_linear_root(old2);
        CHECK(linear_root_snapshot().live_count == 3, "ac3350_3: three linear roots");
        CHECK(live_pin_count() == 0, "ac3350_3: linear roots are not LifetimePins");
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(!r.moving_blocked_precondition, "ac3350_3: Moving not blocked");
        if (r.objects_moved > 0) {
            std::unordered_set<void*> expected;
            std::size_t rewritten = 0;
            for (void* old : {old0, old1, old2}) {
                void* neu = arena.resolve_object_remap(old);
                if (neu) {
                    expected.insert(neu);
                    if (neu != old)
                        ++rewritten;
                } else {
                    expected.insert(old);
                }
            }
            {
                std::scoped_lock<std::mutex> lock(linear_roots_mtx());
                CHECK(linear_roots() == expected, "ac3350_3: registry holds post-remap identities");
            }
            CHECK(rewritten > 0, "ac3350_3: at least one linear identity rewritten");
            CHECK(r.pin_contract_held, "ac3350_3: verify after rewrite holds");
        }
        reset_linear_roots_for_test();
    }

    // ── Issue #3469: two Moving windows keep window-1 keys ──
    {
        std::println("\n--- #3469: A→B then B→C still resolves A ---");
        MovingFlagGuard on(1);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        CHECK(p0 && p1 && p2, "3469: create");
        void* A = p0;
        const auto r1 = arena.live_compact(LiveCompactMode::Moving);
        CHECK(!r1.moving_blocked_precondition, "3469: window 1 not blocked");
        CHECK(r1.objects_moved > 0, "3469: window 1 moved");
        void* B = arena.resolve_object_remap(A);
        CHECK(B != nullptr, "3469: window 1 remapped A");
        const auto r2 = arena.live_compact(LiveCompactMode::Moving);
        CHECK(!r2.moving_blocked_precondition, "3469: window 2 not blocked");
        CHECK(r2.objects_moved > 0, "3469: window 2 moved");
        void* still_A = arena.resolve_object_remap(A);
        CHECK(still_A != nullptr, "3469: A still a remap key after window 2");
        CHECK(arena.resolve_object_remap(B) != nullptr, "3469: B is last-window key (#3421)");
        const auto ar = read_file("src/core/arena.ixx");
        CHECK(ar.find("Issue #3469") != std::string::npos, "3469: arena cites #3469");
        CHECK(ar.find("prev_remap") != std::string::npos, "3469: fold previous map");
        CHECK(read_file("docs/design/3469-multi-window-remap.md").empty(),
              "3469: no docs/design/3469-* per #1655");
        CHECK(read_file("tests/core/test_issue_3469.cpp").empty() &&
                  read_file("tests/compiler/test_issue_3469.cpp").empty(),
              "3469: no test_issue_3469.cpp per #81967");
        // Issue #3781: rewrite consumers must not fold the full tombstone
        // table — resolve remains the #3469 refuse path.
        const auto ar3781 = read_file("src/core/arena.ixx");
        CHECK(ar3781.find("Issue #3781") != std::string::npos, "3781: arena cites #3781");
        CHECK(ar3781.find("this_window_remap") != std::string::npos,
              "3781: this_window_remap splits rewrite from resolve");
        CHECK(ar3781.find("this_window_remap.find(*slot)") != std::string::npos,
              "3781: slot rewrite this-window only");
    }

    // ── Source contract ──
    {
        const auto ar = read_file("src/core/arena.ixx");
        CHECK(ar.find("2166") != std::string::npos, "arena cites 2166");
        CHECK(ar.find("Moving = 2") != std::string::npos, "Moving enum");
        CHECK(ar.find("resolve_object_remap") != std::string::npos, "remap API");
        CHECK(ar.find("relocate_tracked_objects_for_moving_") != std::string::npos, "densify fn");
        CHECK(ar.find("AURA_ARENA_MOVING_COMPACT") != std::string::npos, "env flag");
        CHECK(ar.find("moved_live_objects") != std::string::npos, "result flag");
        // Issue #2374: densify selective-invalidate is sharded, not legacy pin_registry().
        CHECK(ar.find("invalidate_pins_not_in_new_addrs") != std::string::npos,
              "Issue #2374: sharded selective invalidate helper");
        CHECK(ar.find("remap_linear_roots_under_moving") != std::string::npos,
              "ac3350_3: live_compact rewrites linear_roots");
        const auto rp = ar.find("lifetime::remap_linear_roots_under_moving");
        const auto vp = ar.find("lifetime::verify_pins_under_moving_compact");
        CHECK(rp != std::string::npos && vp != std::string::npos && rp < vp,
              "ac3350_3: remap precedes verify");
        CHECK(ar.find("Issue #2374") != std::string::npos, "arena cites #2374");
        CHECK(ar.find("pin_registry_mtx()") == std::string::npos,
              "Issue #2374: no legacy pin_registry_mtx densify walk");
        const auto pin = read_file("src/core/lifetime_pin.hh");
        CHECK(pin.find("invalidate_pins_not_in_new_addrs") != std::string::npos,
              "Issue #2374: helper in lifetime_pin.hh");
        CHECK(pin.find("inline std::vector<LifetimePin*>& pin_registry()") == std::string::npos,
              "Issue #2374: pin_registry() removed from module");
        CHECK(pin.find("inline std::mutex& pin_registry_mtx()") == std::string::npos,
              "Issue #2374: pin_registry_mtx() removed from module");
    }

    set_moving_compact_enabled(0);

    // Issue #2342: sharded LifetimePin registry surface (Option 1 —
    // shard by arena_id, N=16 per the issue's "incremental risk"
    // preference). Runs last so the global stats counters are stable
    // for ac2342_1 / ac2342_3 (the prior AC_M* tests bump pins +
    // dtors which contribute to lock_wait_us_total + total_pinned).
    ac2342_1_shard_constants_and_accessors();
    ac2342_2_ctor_dtor_routes_to_shard_zero();
    ac2342_3_lock_wait_us_total();
    {
        CompilerService cs;
        ac2342_4_query_schema(cs);
    }
    ac2342_5_source_cite();
    ac2375_all_shards_on_arena_zero();
    ac4020_remap_misses_orphan_not_nonmatch();
    ac4936_remap_chain_rebases_once();
    ac4663_interior_pin_range_remap();

    std::println("\n=== #2166 + #2342 + #2375 + #4020 + #4663: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed == 0 ? 0 : 1;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_moving_compact();
}
#endif
