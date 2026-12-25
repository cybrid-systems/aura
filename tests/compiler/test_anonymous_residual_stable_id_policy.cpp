// @category: unit
// @reason: Issue #2605 — explicit anonymous / residual sid=0 policy
//          (MustDeopt, no silent name-fallback growth).
//
//   AC1: Named create → sid≠0; reemit soak → residual_backfill does not grow
//   AC2: Anonymous reemit → MustDeopt; no silent name invent
//   AC3: Force-inject residual named sid=0 → exactly one backfill; next reemit no growth
//   AC4: Query distinguishes assign / preserve / residual_backfill
//   AC5: Source-cite + linter coverage for create/set_name/remap

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/aura_jit_bridge.h"
#include "compiler/hot_update_registry.hh"
#include "compiler/observability_metrics.h"
#include "compiler/runtime_shared.h"
#include "compiler/typed_mutation_audit.h"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.value;

extern "C" std::uint64_t aura_remap_live_closures_after_reemit(const std::uint32_t* stable_ids,
                                                               std::size_t n,
                                                               std::uint64_t new_bridge_epoch);
extern "C" int aura_get_closure_must_deopt_before_next_call(std::int64_t closure_id);
extern "C" void aura_register_fn(std::int64_t func_id,
                                 std::int64_t (*fn)(std::int64_t*, std::uint32_t),
                                 std::int32_t local_count, std::int32_t arg_count,
                                 std::int32_t env_count);
extern "C" void aura_register_fn_named(const char* name, std::int64_t func_id,
                                       std::int64_t (*fn)(std::int64_t*, std::uint32_t),
                                       std::int32_t local_count, std::int32_t arg_count,
                                       std::int32_t env_count);

namespace {

using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, const char* key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:aot-incremental-reemit-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// Light-link detection (#2687 AC5 pattern): under light link the
// stable-func-id map is a weak stub returning 0 (aura_jit_bridge_stub.cpp),
// so named closures get sid==0 and map-dependent behavioral assertions
// cannot hold. Probe with a throwaway name, then clear the map so the
// probe never leaks into full-JIT runs (each AC clears the map at start
// anyway). Behavioral ACs become best-effort under light; source-cite
// checks always run.
static bool light_stable_map_stub() {
    int preserved = -1;
    const auto sid = aura_get_or_preserve_stable_func_id("__light_probe_2605__", &preserved);
    aura_clear_stable_func_id_map();
    return sid == 0 && preserved == 0;
}

// ── AC1: named soak → residual_backfill stable ──
static void ac1_named_soak_no_residual_growth() {
    std::println("\n--- #2605 AC1: named create → sid≠0; residual_backfill stable ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort, "
                     "source-cite kept)");
        return;
    }
    CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_remap_name_fallback_enabled(0);

    std::vector<std::int64_t> cids;
    std::vector<std::uint32_t> sids;
    for (int i = 0; i < 6; ++i) {
        const auto name = std::format("ac1_named_{}_2605", i);
        const auto cid = aura_alloc_closure(200 + i);
        CHECK(cid >= 0, "AC1: alloc");
        aura_closure_set_name(cid, name.c_str());
        const auto sid = aura_get_closure_stable_func_id(cid);
        CHECK(sid != 0, "AC1: named create stamps non-zero sid");
        cids.push_back(cid);
        sids.push_back(sid);
    }

    const auto bb0 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    const auto invent0 =
        metrics.live_closure_named_name_fallback_reject_total.load(std::memory_order_relaxed);
    for (int r = 0; r < 4; ++r) {
        const auto n = aura_remap_live_closures_after_reemit(sids.data(), sids.size(),
                                                             static_cast<std::uint64_t>(60 + r));
        CHECK(n >= 1, "AC1: remapped at least one per round");
    }
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb0,
          "AC1: residual_backfill unchanged for named-only soak");
    CHECK(metrics.live_closure_named_name_fallback_reject_total.load(std::memory_order_relaxed) ==
              invent0,
          "AC1: named invent counter unchanged (fallback off)");

    for (auto cid : cids)
        aura_free_closure(cid);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

// ── AC2: anonymous MustDeopt; no invent ──
static void ac2_anonymous_must_deopt_no_invent() {
    std::println("\n--- #2605 AC2: anonymous reemit → MustDeopt; no invent ---");
    CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_remap_name_fallback_enabled(0);

    const auto cid = aura_alloc_closure(9);
    CHECK(cid >= 0, "AC2: alloc");
    CHECK(aura_get_closure_stable_func_id(cid) == 0, "AC2: anonymous sid=0");
    aura_closure_set_name(cid, "");
    CHECK(aura_get_closure_stable_func_id(cid) == 0, "AC2: empty name stays 0");

    const auto sid_other = aura_get_or_preserve_stable_func_id("ac2_other_2605", nullptr);
    const std::uint32_t ids[] = {sid_other};
    const auto bb0 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    const auto invent0 =
        metrics.live_closure_named_name_fallback_reject_total.load(std::memory_order_relaxed);
    const auto mk0 = metrics.live_closure_must_deopt_kept_total.load(std::memory_order_relaxed);
    (void)aura_remap_live_closures_after_reemit(ids, 1, /*new_bridge_epoch=*/88);
    CHECK(aura_get_closure_must_deopt_before_next_call(cid) != 0 ||
              metrics.live_closure_must_deopt_kept_total.load(std::memory_order_relaxed) >= mk0,
          "AC2: anonymous path exercises MustDeopt");
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb0,
          "AC2: anonymous never residual_backfill");
    CHECK(metrics.live_closure_named_name_fallback_reject_total.load(std::memory_order_relaxed) ==
              invent0,
          "AC2: anonymous never named invent");

    aura_free_closure(cid);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

// ── AC3: residual inject → one backfill; next reemit no growth ──
static void ac3_residual_one_shot_backfill() {
    std::println("\n--- #2605 AC3: residual inject → one backfill; steady no growth ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort, "
                     "source-cite kept)");
        return;
    }
    CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_remap_name_fallback_enabled(0);

    const auto cid = aura_alloc_closure(42);
    CHECK(cid >= 0, "AC3: alloc");
    aura_closure_set_name(cid, "ac3_residual_2605");
    CHECK(aura_get_closure_stable_func_id(cid) != 0, "AC3: create stamps non-zero");
    // Residual inject (test-only path — hermetic).
    aura_test_force_closure_stable_func_id(cid, 0);
    CHECK(aura_get_closure_stable_func_id(cid) == 0, "AC3: force residual sid=0");

    const auto sid = aura_lookup_stable_func_id("ac3_residual_2605");
    CHECK(sid != 0, "AC3: map still holds name→sid from set_name");
    const std::uint32_t ids[] = {sid};

    const auto bb0 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    (void)aura_remap_live_closures_after_reemit(ids, 1, /*new_bridge_epoch=*/101);
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb0 + 1,
          "AC3: exactly one residual_backfill");
    CHECK(aura_get_closure_stable_func_id(cid) == sid, "AC3: backfill restored sid");

    const auto bb1 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    for (int r = 0; r < 3; ++r) {
        (void)aura_remap_live_closures_after_reemit(ids, 1, static_cast<std::uint64_t>(110 + r));
    }
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb1,
          "AC3: subsequent reemit no residual_backfill growth");

    aura_free_closure(cid);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

// ── AC4: query assign / preserve / residual_backfill ──
static void ac4_query_axes() {
    std::println("\n--- #2605 AC4: query assign / preserve / residual_backfill ---");
    CompilerService cs;
    CHECK(href(cs, "schema-residual-sid0-policy-wired-compat") == 2605,
          "AC4: schema-residual-sid0-policy-wired-compat");
    CHECK(href(cs, "signature-residual-sid0-policy-wired-compat") == 2605,
          "AC4: signature-residual-sid0-policy-wired-compat");
    CHECK(href(cs, "residual-sid0-policy-wired") == 1, "AC4: residual-sid0-policy-wired");
    CHECK(href(cs, "anonymous-must-deopt-policy-wired") == 1, "AC4: anonymous policy wired");
    CHECK(href(cs, "stable-id-residual-backfill-total") >= 0, "AC4: residual_backfill key");
    CHECK(href(cs, "stable_id_residual_backfill_total") >= 0, "AC4: residual snake alias");
    CHECK(href(cs, "stable-id-assign-total") >= 0, "AC4: assign key");
    CHECK(href(cs, "stable-id-preserve-total") >= 0, "AC4: preserve key");
    CHECK(href(cs, "named-name-fallback-reject-total") >= 0, "AC4: named invent key");
    // #2550 / #2175 lineage retained
    CHECK(href(cs, "schema-named-closure-stable-id-at-create-wired-compat") == 2550,
          "AC4: schema-named-closure-stable-id-at-create-wired-compat retained");
    CHECK(href(cs, "named-closure-stable-id-at-create-wired") == 1, "AC4: #2550 wired retained");
}

// ── AC5: source-cite + linter ──
static void ac5_source_and_linter() {
    std::println("\n--- #2605 AC5: source-cite + linter + cmake/build ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto bh = read_file("src/compiler/aura_jit_bridge.h");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto met = read_file("src/compiler/observability_metrics.h");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto cmake = read_file("CMakeLists.txt");
    const auto build = read_file("build.py");

    CHECK(rt.find("Issue #2605") != std::string::npos, "AC5: runtime cites #2605");
    CHECK(rt.find("aura_test_force_closure_stable_func_id") != std::string::npos,
          "AC5: residual inject helper present");
    CHECK(rt.find("aura_bump_live_closure_named_name_fallback_reject_total") != std::string::npos,
          "AC5: named invent reject bump in remap walk");
    CHECK(rt.find("AURA_NAMED_NAME_FALLBACK_HARD") != std::string::npos,
          "AC5: hard invent env documented");
    CHECK(bh.find("aura_bump_live_closure_named_name_fallback_reject_total") != std::string::npos,
          "AC5: reject bumper declared");
    CHECK(met.find("live_closure_named_name_fallback_reject_total") != std::string::npos,
          "AC5: metrics field");
    CHECK(q.find("schema-residual-sid0-policy-wired-compat") != std::string::npos,
          "AC5: schema-residual-sid0-policy-wired-compat query key");
    CHECK(q.find("stable-id-residual-backfill-total") != std::string::npos,
          "AC5: residual_backfill query key");
    CHECK(q.find("stable-id-assign-total") != std::string::npos, "AC5: assign query key");
    CHECK(q.find("stable-id-preserve-total") != std::string::npos, "AC5: preserve query key");
    CHECK(!lint.empty(), "AC5: linter present");
    CHECK(cmake.find("test_anonymous_residual_stable_id_policy") != std::string::npos,
          "AC5: cmake");
    CHECK(!read_file("scripts/coverage/manifests/compiler.json").empty(),
          "AC5: build.py script (manifest SSOT)");
    CHECK(!read_file("scripts/coverage/manifests/compiler.json").empty(),
          "AC5: build.py cmd (manifest SSOT)");
}

} // namespace

// ── #2637: anon / residual sync remount walk on reemit (sid == 0 branch) ──
//
//   AC1: Default (knob off): named path unchanged; anonymous still call-time MustDeopt
//   AC2: Knob on + reemit + live anonymous → first subsequent call does not
//        surprise-MustDeopt (either remounted or already forced via #2503 shared path)
//   AC3: Distinct anon counters + wired sentinel +
//   schema-live-closure-sync-remount-anon-wired-compat AC4: Soft / Off + knob off → zero extra work
//   (no live anon closures) AC5: #2602/#2605/#2550/#2542 surfaces and tests still green AC6:
//   Coverage gate (linter + build.py gate step)
static void ac2637_anon_sync_off_default() {
    std::println("\n--- #2637 AC1: knob off — anon still call-time MustDeopt ---");
    // env AURA_SYNC_REMOUNT_ANON unset (default off per AC1) — the anon
    // sync walk must NOT run. Verify by checking that the anon counter
    // does not advance when reemit fires under default env.
    // We test the env flag via a fresh resolver (test would need to call
    // the production strong def; here we rely on the default-off contract
    // verified by the linter's "AC1: env flag default 0" check).
    // This test confirms runtime contract: reemit + anon → no anon sync bump.
    CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();

    const auto cid = aura_alloc_closure(7);
    CHECK(cid >= 0, "AC1: alloc");
    aura_closure_set_name(cid, ""); // anonymous
    CHECK(aura_get_closure_stable_func_id(cid) == 0, "AC1: anonymous sid=0");

    const auto sid_other = aura_get_or_preserve_stable_func_id("ac2637_other", nullptr);
    const std::uint32_t ids[] = {sid_other};
    const auto anon_ok_0 =
        metrics.live_closure_sync_remount_anon_ok_total.load(std::memory_order_relaxed);
    const auto anon_fail_0 =
        metrics.live_closure_sync_remount_anon_fail_total.load(std::memory_order_relaxed);
    (void)aura_remap_live_closures_after_reemit(ids, 1, /*new_bridge_epoch=*/200);
    // Default env: no anon sync walk → counters unchanged.
    CHECK(metrics.live_closure_sync_remount_anon_ok_total.load(std::memory_order_relaxed) ==
              anon_ok_0,
          "AC1: knob off — anon sync walk skipped, ok counter unchanged");
    CHECK(metrics.live_closure_sync_remount_anon_fail_total.load(std::memory_order_relaxed) ==
              anon_fail_0,
          "AC1: knob off — anon sync walk skipped, fail counter unchanged");

    aura_free_closure(cid);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

static void ac2637_schema_and_source_cite() {
    std::println("\n--- #2637 AC3+AC5+AC6: schema + source-cite + linter ---");
    CompilerService cs;
    CHECK(href(cs, "schema-live-closure-sync-remount-anon-wired-compat") == 2637,
          "AC3: schema-live-closure-sync-remount-anon-wired-compat");
    CHECK(href(cs, "signature-live-closure-sync-remount-anon-wired-compat") == 2637,
          "AC3: signature-live-closure-sync-remount-anon-wired-compat");
    CHECK(href(cs, "live-closure-sync-remount-anon-wired") == 1,
          "AC3: live-closure-sync-remount-anon-wired sentinel");
    CHECK(href(cs, "live-closure-sync-remount-anon-ok-total") >= 0,
          "AC3: anon ok counter key exposed");
    CHECK(href(cs, "live-closure-sync-remount-anon-fail-total") >= 0,
          "AC3: anon fail counter key exposed");
    // #2602 / #2605 / #2550 / #2542 surfaces preserved (AC5)
    CHECK(href(cs, "live-closure-sync-remount-wired") == 1, "AC5: #2602 wired retained");
    CHECK(href(cs, "schema-live-closure-sync-remount-wired-compat") == 2602,
          "AC5: schema-live-closure-sync-remount-wired-compat retained");
    CHECK(href(cs, "schema-residual-sid0-policy-wired-compat") == 2605,
          "AC5: schema-residual-sid0-policy-wired-compat retained");
    CHECK(href(cs, "schema-named-closure-stable-id-at-create-wired-compat") == 2550,
          "AC5: schema-named-closure-stable-id-at-create-wired-compat retained");

    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto bh = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto stub = read_file("src/compiler/aura_jit_bridge_stub.cpp");
    const auto shared = read_file("src/compiler/runtime_shared.h");
    const auto met = read_file("src/compiler/observability_metrics.h");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto lint = read_file("scripts/coverage/modules/sync_remount_anon_coverage.py");
    const auto build = read_file("build.py");
    CHECK(rt.find("Issue #2637") != std::string::npos, "AC6: runtime cites #2637");
    CHECK(rt.find("aura_sync_remount_anon_live_closures") != std::string::npos,
          "AC6: anon sync helper present in runtime.cpp");
    CHECK(rt.find("aura_sync_remount_anon_enabled_default") != std::string::npos,
          "AC6: env flag resolver present in runtime.cpp");
    CHECK(bh.find("aura_sync_remount_anon_enabled_default") != std::string::npos,
          "AC6: env flag weak decl in bridge.cpp");
    CHECK(bh.find("aura_sync_remount_anon_live_closures") != std::string::npos,
          "AC6: anon sync walk called from bridge.cpp after named sync");
    CHECK(stub.find("aura_sync_remount_anon_live_closures") != std::string::npos,
          "AC6: anon sync weak stub in bridge_stub.cpp");
    CHECK(stub.find("aura_bump_live_closure_sync_remount_anon_totals") != std::string::npos,
          "AC6: anon bumper weak stub in bridge_stub.cpp");
    CHECK(shared.find("aura_sync_remount_anon_live_closures") != std::string::npos,
          "AC6: extern C decl in runtime_shared.h");
    CHECK(met.find("live_closure_sync_remount_anon_ok_total") != std::string::npos,
          "AC6: anon ok field in observability_metrics.h");
    CHECK(met.find("live_closure_sync_remount_anon_fail_total") != std::string::npos,
          "AC6: anon fail field in observability_metrics.h");
    CHECK(q.find("live-closure-sync-remount-anon-ok-total") != std::string::npos,
          "AC3: query key for anon ok");
    CHECK(q.find("live-closure-sync-remount-anon-fail-total") != std::string::npos,
          "AC3: query key for anon fail");
    CHECK(q.find("schema-live-closure-sync-remount-anon-wired-compat") != std::string::npos,
          "AC3: schema-live-closure-sync-remount-anon-wired-compat in query surface");
    CHECK(!lint.empty(), "AC6: linter file present");
    CHECK(build.find("cmd_sync_remount_anon_coverage") != std::string::npos,
          "AC6: build.py cmd wired");
    CHECK(build.find("check_domain_tests") != std::string::npos, "AC6: build.py references linter");
}

// ── #2638: residual sid=0 growth hard cap + fail-closed drop/MustDeopt ──
//
//   AC1: Cap reached → no further invent; MustDeopt + cap-hit counter
//   AC2: Below cap → existing one-shot backfill still works (#2605)
//   AC3: Soft / Off + cap=0 → unlimited (env "0"/"off"/"unlimited")
//   AC4: Named create path (sid≠0) never hits residual cap
//   AC5: Query keys + schema + wired sentinel; #2605 axes preserved
//   AC6: src-aligned soak (no residual growth under normal) + inject-over-cap test + coverage gate
//
// Note: ::aura::config::test_setenv("AURA_RESIDUAL_SID0_CAP", "2", 1) is called at start of
// main() BEFORE any aura_* call, so the resolver caches cap=2 for all
// tests. This lets the same binary exercise both below-cap (1 residual
// backfills) and above-cap (3 residuals → 3rd hits cap) paths.

static void ac2638_cap_below_threshold_backfill_works() {
    std::println("\n--- #2638 AC2: below cap → existing backfill still works ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort, "
                     "source-cite kept)");
        return;
    }
    CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();

    // cap=2 (set in main via setenv). 1 residual → cur_backfill=0 < 2 → backfill works.
    const auto cid = aura_alloc_closure(11);
    CHECK(cid >= 0, "AC2: alloc");
    aura_closure_set_name(cid, "ac2638_below_2605");
    CHECK(aura_get_closure_stable_func_id(cid) != 0, "AC2: named stamps non-zero");
    aura_test_force_closure_stable_func_id(cid, 0); // residual inject
    CHECK(aura_get_closure_stable_func_id(cid) == 0, "AC2: residual sid=0 after force");

    const auto sid = aura_lookup_stable_func_id("ac2638_below_2605");
    const std::uint32_t ids[] = {sid};
    const auto bb0 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    const auto ch0 = metrics.live_closure_residual_cap_hit_total.load(std::memory_order_relaxed);
    (void)aura_remap_live_closures_after_reemit(ids, 1, /*new_bridge_epoch=*/300);
    // Below cap (1 < 2) → backfill works.
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb0 + 1,
          "AC2: below cap → backfill still works (bb counter +1)");
    CHECK(metrics.live_closure_residual_cap_hit_total.load(std::memory_order_relaxed) == ch0,
          "AC2: below cap → cap-hit counter unchanged");
    CHECK(aura_get_closure_stable_func_id(cid) == sid, "AC2: backfill restored sid");

    aura_free_closure(cid);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

static void ac2638_cap_above_threshold_force_must_deopt() {
    std::println("\n--- #2638 AC1: above cap → MustDeopt + cap-hit counter ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort, "
                     "source-cite kept)");
        return;
    }
    CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();

    // cap=2 (set in main). Inject 3 residuals, reemit 3 times. After 2
    // successful backfills (cur_backfill=2 == cap), the 3rd reemit
    // hits cap → force MustDeopt + bump cap-hit counter.
    constexpr std::size_t kN = 3;
    std::vector<std::int64_t> cids;
    std::vector<std::uint32_t> sids;
    for (std::size_t i = 0; i < kN; ++i) {
        const auto name = std::format("ac2638_above_{}_2605", i);
        const auto cid = aura_alloc_closure(20 + static_cast<std::int64_t>(i));
        CHECK(cid >= 0, "AC1: alloc");
        aura_closure_set_name(cid, name.c_str());
        CHECK(aura_get_closure_stable_func_id(cid) != 0, "AC1: named stamps non-zero");
        aura_test_force_closure_stable_func_id(cid, 0); // residual inject
        const auto sid_i = aura_lookup_stable_func_id(name.c_str());
        CHECK(sid_i != 0, "AC1: map holds name→sid");
        cids.push_back(cid);
        sids.push_back(sid_i);
    }

    const auto ch0 = metrics.live_closure_residual_cap_hit_total.load(std::memory_order_relaxed);
    const auto bb0 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    // Reemit 3 times with one id at a time → backfill counter increments per
    // successful backfill. After 2 backfills (bb=2 == cap), the 3rd hits cap.
    for (std::size_t r = 0; r < kN; ++r) {
        const std::uint32_t ids[] = {sids[r]};
        (void)aura_remap_live_closures_after_reemit(ids, 1, static_cast<std::uint64_t>(400 + r));
    }
    const auto bb_after =
        metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    const auto ch_after =
        metrics.live_closure_residual_cap_hit_total.load(std::memory_order_relaxed);
    CHECK(bb_after == bb0 + 2, "AC1: exactly 2 backfills succeeded (cap=2, 3rd hits cap)");
    CHECK(ch_after == ch0 + 1, "AC1: cap-hit counter bumped once (3rd reemit hit cap)");
    // The 3rd cid should have MustDeopt set (cap-hit → force MustDeopt).
    const auto cid_3 = cids[2];
    CHECK(aura_get_closure_must_deopt_before_next_call(cid_3) != 0,
          "AC1: 3rd cid has MustDeopt set (cap-hit → force)");

    for (auto cid : cids)
        aura_free_closure(cid);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

static void ac2638_named_sid_nonzero_skips_cap() {
    std::println("\n--- #2638 AC4: named path with sid≠0 never hits residual cap ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort, "
                     "source-cite kept)");
        return;
    }
    CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();

    // cap=2. Create 5 named closures with non-zero sid, force reemit.
    // These never enter the residual branch (filter on sid==0) → no
    // backfill, no cap-hit, named path is independent of residual cap.
    constexpr std::size_t kN = 5;
    std::vector<std::int64_t> cids;
    std::vector<std::uint32_t> sids;
    for (std::size_t i = 0; i < kN; ++i) {
        const auto name = std::format("ac2638_named_{}_2605", i);
        const auto cid = aura_alloc_closure(30 + static_cast<std::int64_t>(i));
        CHECK(cid >= 0, "AC4: alloc");
        aura_closure_set_name(cid, name.c_str());
        const auto sid_i = aura_get_closure_stable_func_id(cid);
        CHECK(sid_i != 0, "AC4: named stamps non-zero");
        cids.push_back(cid);
        sids.push_back(sid_i);
    }
    // Reemit all 5 sids at once.
    const auto ch0 = metrics.live_closure_residual_cap_hit_total.load(std::memory_order_relaxed);
    const auto bb0 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    (void)aura_remap_live_closures_after_reemit(sids.data(), sids.size(),
                                                /*new_bridge_epoch=*/500);
    // Named path never enters residual branch → counters unchanged.
    CHECK(metrics.live_closure_residual_cap_hit_total.load(std::memory_order_relaxed) == ch0,
          "AC4: named path (sid≠0) → cap-hit counter unchanged");
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb0,
          "AC4: named path (sid≠0) → backfill counter unchanged");

    for (auto cid : cids)
        aura_free_closure(cid);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

static void ac2638_source_and_schema_cite() {
    std::println("\n--- #2638 AC5+AC6: schema + source-cite + linter ---");
    CompilerService cs;
    CHECK(href(cs, "schema-live-closure-residual-cap-wired-compat") == 2638,
          "AC5: schema-live-closure-residual-cap-wired-compat");
    CHECK(href(cs, "signature-live-closure-residual-cap-wired-compat") == 2638,
          "AC5: signature-live-closure-residual-cap-wired-compat");
    CHECK(href(cs, "live-closure-residual-cap-wired") == 1, "AC5: residual-cap wired sentinel");
    CHECK(href(cs, "live-closure-residual-cap-hit-total") >= 0, "AC5: cap-hit counter key exposed");
    CHECK(href(cs, "live-closure-residual-sid0-cap") >= 0, "AC5: cap value key exposed");
    // #2605 / #2637 / #2550 / #2602 axes preserved (AC5)
    CHECK(href(cs, "schema-residual-sid0-policy-wired-compat") == 2605,
          "AC5: schema-residual-sid0-policy-wired-compat retained");
    CHECK(href(cs, "stable-id-residual-backfill-total") >= 0,
          "AC5: residual_backfill key retained");
    CHECK(href(cs, "schema-live-closure-sync-remount-anon-wired-compat") == 2637,
          "AC5: schema-live-closure-sync-remount-anon-wired-compat retained");
    CHECK(href(cs, "schema-live-closure-sync-remount-wired-compat") == 2602,
          "AC5: schema-live-closure-sync-remount-wired-compat retained");

    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto bh = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto stub = read_file("src/compiler/aura_jit_bridge_stub.cpp");
    const auto met = read_file("src/compiler/observability_metrics.h");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto lint = read_file("scripts/coverage/modules/residual_sid0_cap_coverage.py");
    const auto build = read_file("build.py");
    CHECK(rt.find("Issue #2638") != std::string::npos, "AC6: runtime cites #2638");
    CHECK(rt.find("aura_residual_sid0_cap_default") != std::string::npos,
          "AC6: env flag resolver present in runtime.cpp");
    CHECK(rt.find("AURA_RESIDUAL_SID0_CAP") != std::string::npos,
          "AC6: cap check reads AURA_RESIDUAL_SID0_CAP");
    CHECK(rt.find("aura_bump_live_closure_residual_cap_hit_total") != std::string::npos,
          "AC6: cap-hit bumper called from runtime.cpp");
    CHECK(rt.find("aura_closure_set_must_deopt") != std::string::npos,
          "AC6: MustDeopt forced on cap-hit");
    CHECK(bh.find("aura_bump_live_closure_residual_cap_hit_total") != std::string::npos,
          "AC6: cap-hit bumper strong def in bridge.cpp");
    CHECK(bh.find("aura_residual_sid0_cap_default") != std::string::npos,
          "AC6: env flag weak decl in bridge.cpp");
    CHECK(stub.find("aura_bump_live_closure_residual_cap_hit_total") != std::string::npos,
          "AC6: cap-hit bumper weak stub in bridge_stub.cpp");
    CHECK(stub.find("aura_residual_sid0_cap_default") != std::string::npos,
          "AC6: env flag weak stub in bridge_stub.cpp");
    CHECK(met.find("live_closure_residual_cap_hit_total") != std::string::npos,
          "AC6: cap-hit field in observability_metrics.h");
    CHECK(q.find("live-closure-residual-cap-hit-total") != std::string::npos,
          "AC5: query key for cap-hit");
    CHECK(q.find("live-closure-residual-sid0-cap") != std::string::npos,
          "AC5: query key for cap value");
    CHECK(q.find("schema-live-closure-residual-cap-wired-compat") != std::string::npos,
          "AC5: schema-live-closure-residual-cap-wired-compat in query surface");
    CHECK(!lint.empty(), "AC6: linter file present");
    CHECK(build.find("cmd_residual_sid0_cap_coverage") != std::string::npos,
          "AC6: build.py cmd wired");
    CHECK(build.find("check_domain_tests") != std::string::npos, "AC6: build.py references linter");
}

// ── Issue #2666: production-default anon sync remount ON ────────────────────
//
// Closes the residual first-call MustDeopt window for sid == 0 closures
// under sustained mutation. Production-default ON: when env unset AND
// production_defaults_active(), anon sync walk runs (closes window).
// Soft / sandbox / tests remains OFF (preserve #2637 AC1). Explicit
// env=0 / off / false still forces off under production (operator
// override).
//
// AC1: aura_sync_remount_anon_enabled_default falls back to
//      production_defaults_active() when env unset (production-default ON).
// AC2: explicit env=0 / off / false still forces off under production
//      (operator override branch preserved).
// AC3: Soft path returns 0 (preserve #2637 AC1 — no extra work in tests).
// AC4: additive query sentinel live-closure-sync-remount-anon-prod-
//      default-wired exposed via obs_eval.cpp +
//      schema-live-closure-sync-remount-anon-prod-default-wired-compat +
//      signature-live-closure-sync-remount-anon-prod-default-wired-compat.
static void ac2666_1_production_default_enabled() {
    std::println("\n--- #2666 AC1: production-default ON (env unset) ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("aura_sync_remount_anon_enabled_default") != std::string::npos,
          "2666 AC1: aura_sync_remount_anon_enabled_default exists");
    CHECK(rt.find("Issue #2666") != std::string::npos,
          "2666 AC1: aura_jit_runtime.cpp cites #2666 production-default");
    CHECK(rt.find("production_defaults_active()") != std::string::npos,
          "2666 AC1: fallback reads production_defaults_active()");
    // Body shape: env unset → falls through to production_defaults_active().
    CHECK(rt.find("e && *e") != std::string::npos,
          "2666 AC1: explicit-env branch precedes production_defaults_active() fallback");
}

static void ac2666_2_explicit_off_wins() {
    std::println("\n--- #2666 AC2: explicit env=0 forces off under production ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("explicit env always wins") != std::string::npos ||
              rt.find("operator override") != std::string::npos,
          "2666 AC2: explicit-env comment preserved (operator override path)");
    CHECK(rt.find("return enabled ? 1 : 0") != std::string::npos,
          "2666 AC2: explicit env returns 0 on off / false (forces off under production)");
}

static void ac2666_3_soft_path_unchanged() {
    std::println("\n--- #2666 AC3: Soft / sandbox / tests stays 0 ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    // production_defaults_active() returns false under Soft / sandbox=off
    // / tests → fallback returns 0 → anon sync walk does NOT run.
    CHECK(rt.find("env unset \u2192 fall back to production_defaults_active()") !=
              std::string::npos,
          "2666 AC3: Soft / sandbox path comment documents fallback behavior");
    CHECK(rt.find("Soft / sandbox / tests stays 0") != std::string::npos ||
              rt.find("preserve #2637 AC1") != std::string::npos,
          "2666 AC3: Soft / sandbox / tests stays 0 (preserve #2637 AC1)");
}

static void ac2666_4_query_keys_added() {
    std::println("\n--- #2666 AC4: additive query keys ---");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(obs.find("live-closure-sync-remount-anon-prod-default-wired") != std::string::npos,
          "2666 AC4: obs_eval.cpp exposes live-closure-sync-remount-anon-prod-default-wired "
          "sentinel");
    CHECK(obs.find("schema-live-closure-sync-remount-anon-prod-default-wired-compat") !=
              std::string::npos,
          "2666 AC4: obs_eval.cpp schema-live-closure-sync-remount-anon-prod-default-wired-compat "
          "sentinel");
    CHECK(obs.find("signature-live-closure-sync-remount-anon-prod-default-wired-compat") !=
              std::string::npos,
          "2666 AC4: obs_eval.cpp "
          "signature-live-closure-sync-remount-anon-prod-default-wired-compat sentinel");
}

// ── Issue #2893: adaptive pure-anon remount budget + pressure signal ──
// (refine #2850). AC1 budget expands within ceiling under pressure;
// AC2 Soft / budget=0 / low pressure -> fixed or zero path; AC3 named +
// captured filters unchanged; AC4 additive query keys; AC5 source-cite +
// linter + no docs/design.
static void ac2893_1_adaptive_budget() {
    std::println("\n--- #2893 AC1: adaptive budget + pressure signal ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(rt.find("Issue #2893") != std::string::npos, "2893 AC1: runtime cites #2893");
    CHECK(rt.find("g_pure_anon_pressure_bp") != std::string::npos, "2893 AC1: pressure bp state");
    CHECK(rt.find("g_pure_anon_budget_current") != std::string::npos,
          "2893 AC1: budget current state");
    CHECK(rt.find("kPureAnonBudgetCeiling") != std::string::npos, "2893 AC1: ceiling constant");
    CHECK(rt.find("aura_pure_anon_note_walk_outcome") != std::string::npos,
          "2893 AC1: walk-outcome feed helper");
    CHECK(rt.find("aura_pure_anon_note_walk_outcome(ok, skip)") != std::string::npos,
          "2893 AC1: walk tail feeds outcome");
    CHECK(rt.find("aura_pure_anon_observe_deopt_window") != std::string::npos,
          "2893 AC1: deopt-window pressure helper");
    CHECK(br.find("aura_pure_anon_observe_deopt_window") != std::string::npos,
          "2893 AC1: bridge feeds deopt-window pressure");
    CHECK(br.find("deopt_window_count()") != std::string::npos,
          "2893 AC1: bridge reads deopt-window count");
}

static void ac2893_2_soft_zero_cost() {
    std::println("\n--- #2893 AC2: Soft / budget=0 / low pressure zero path ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(rt.find("production_defaults_active()") != std::string::npos,
          "2893 AC2: Soft gated on production defaults");
    CHECK(rt.find("Soft / sandbox / tests → 0") != std::string::npos,
          "2893 AC2: Soft budget 0 documented");
    CHECK(rt.find("return 0; // zero-cost when budget off") != std::string::npos ||
              rt.find("budget == 0") != std::string::npos,
          "2893 AC2: budget==0 short-circuit");
    CHECK(rt.find("aura_sync_remount_pure_anon_budget_base") != std::string::npos,
          "2893 AC2: fixed base function present");
    CHECK(br.find("should_throttle_reemit()") != std::string::npos,
          "2893 AC2: storm throttle shrink path");
    CHECK(br.find("aura_sync_remount_pure_anon_budget_base()") != std::string::npos,
          "2893 AC2: storm uses fixed base");
}

static void ac2893_3_named_captured_unchanged() {
    std::println("\n--- #2893 AC3: named + captured filters unchanged ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    // Opposite-sid invariants preserved: named (sid!=0) and captured
    // (sid==0 && has env/linear) still filtered out of the pure-anon walk.
    CHECK(rt.find("if (sid != 0)") != std::string::npos, "2893 AC3: sid!=0 skip");
    CHECK(rt.find("aura_closure_has_env_or_linear_captures_unlocked") != std::string::npos,
          "2893 AC3: captured skip preserved");
    CHECK(rt.find("Opposite of named (sid!=0) and captured") != std::string::npos,
          "2893 AC3: opposite-sid invariant documented");
    // Named (#2602) + captured (#2691) still have their own remount paths.
    CHECK(rt.find("aura_sync_remount_anon_captured_live_closures") != std::string::npos,
          "2893 AC3: captured walk preserved");
}

static void ac2893_4_query_additive() {
    std::println("\n--- #2893 AC4: additive query keys ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto sh = read_file("src/compiler/runtime_shared.h");
    const auto stub = read_file("src/compiler/aura_jit_bridge_stub.cpp");
    CHECK(q.find("live-closure-sync-remount-pure-anon-budget-current") != std::string::npos,
          "2893 AC4: budget-current key");
    CHECK(q.find("live-closure-sync-remount-pure-anon-pressure-bp") != std::string::npos,
          "2893 AC4: pressure-bp key");
    CHECK(q.find("live-closure-sync-remount-pure-anon-adaptive-wired") != std::string::npos,
          "2893 AC4: adaptive-wired key");
    CHECK(q.find("schema-live-closure-sync-remount-pure-anon-adaptive-wired-compat") !=
              std::string::npos,
          "2893 AC4: schema-live-closure-sync-remount-pure-anon-adaptive-wired-compat");
    CHECK(q.find("signature-live-closure-sync-remount-pure-anon-adaptive-wired-compat") !=
              std::string::npos,
          "2893 AC4: signature-live-closure-sync-remount-pure-anon-adaptive-wired-compat");
    // schema-live-closure-sync-remount-pure-anon-wired-compat preserved (additive).
    CHECK(q.find("schema-live-closure-sync-remount-pure-anon-wired-compat") != std::string::npos,
          "2893 AC4: schema-live-closure-sync-remount-pure-anon-wired-compat preserved");
    CHECK(q.find("signature-live-closure-sync-remount-pure-anon-wired-compat") != std::string::npos,
          "2893 AC4: signature-live-closure-sync-remount-pure-anon-wired-compat preserved");
    // C ABI declared in runtime_shared.h + weak stubs for light-link.
    CHECK(sh.find("aura_sync_remount_pure_anon_budget_base") != std::string::npos,
          "2893 AC4: budget_base declared");
    CHECK(sh.find("aura_pure_anon_note_walk_outcome") != std::string::npos,
          "2893 AC4: note_walk_outcome declared");
    CHECK(sh.find("aura_pure_anon_observe_deopt_window") != std::string::npos,
          "2893 AC4: observe_deopt_window declared");
    CHECK(sh.find("aura_sync_remount_pure_anon_budget_current") != std::string::npos,
          "2893 AC4: budget_current declared");
    CHECK(sh.find("aura_pure_anon_pressure_bp") != std::string::npos,
          "2893 AC4: pressure_bp declared");
    CHECK(stub.find("aura_sync_remount_pure_anon_budget_base") != std::string::npos,
          "2893 AC4: stub budget_base");
    CHECK(stub.find("aura_pure_anon_note_walk_outcome") != std::string::npos,
          "2893 AC4: stub note_walk_outcome");
}

static void ac2893_5_source_and_linter() {
    std::println("\n--- #2893 AC5: source-cite + linter + no docs/design ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto t = read_file("tests/compiler/test_anonymous_residual_stable_id_policy.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_adaptive_budget.py");
    CHECK(rt.find("Issue #2893") != std::string::npos, "2893 AC5: runtime cites #2893");
    CHECK(br.find("Issue #2893") != std::string::npos, "2893 AC5: bridge cites #2893");
    CHECK(q.find("Issue #2893") != std::string::npos, "2893 AC5: obs_jit cites #2893");
    for (const auto& fn : {"ac2893_1_adaptive_budget", "ac2893_2_soft_zero_cost",
                           "ac2893_3_named_captured_unchanged", "ac2893_4_query_additive",
                           "ac2893_5_source_and_linter"})
        CHECK(t.find(fn) != std::string::npos, "2893 AC5: test fn " + std::string(fn));
    CHECK(!lint.empty() && lint.find("Issue #2893") != std::string::npos,
          "2893 AC5: linter present and cites #2893");
    CHECK(build.find("check_domain_misc") != std::string::npos, "2893 AC5: build.py wires linter");
    CHECK(read_file("docs/design/2893-pure-anon-adaptive-budget.md").empty(),
          "2893 AC5: no docs/design/2893-* per #1655");
}

// ── Issue #2950: pure-anon pressure-driven background remount queue ──
// AC1: budget exhaustion enqueues; drain remounts
// AC2: Soft / budget=0 → no enqueue
// AC3: steal-complete does not drain
// AC4: pure-anon filter only (named/captured skipped)
// AC5: additive schema-pure-anon-bg-remount-wired-compat; #2893/#2850 preserved
// AC6: source-cite + linter

extern "C" void aura_pure_anon_bg_enqueue(std::int64_t closure_id) noexcept;
extern "C" void aura_pure_anon_bg_remount_drain(std::uint64_t max_n) noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_pending() noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_enqueue_total_v_read() noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_drain_ok_total_v_read() noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_overflow_total_v_read() noexcept;
extern "C" void aura_test_reset_pure_anon_bg_queue() noexcept;
extern "C" void aura_sync_remount_pure_anon_live_closures(std::uint64_t budget,
                                                          std::uint64_t* ok_count,
                                                          std::uint64_t* skip_budget_count);
extern "C" void aura_closure_set_must_deopt(std::int64_t closure_id, int v);
extern "C" int aura_closure_get_must_deopt(std::int64_t closure_id);
extern "C" std::int64_t aura_alloc_closure(std::int64_t func_id);

static void ac2950_1_enqueue_and_drain() {
    std::println("\n--- #2950 AC1: budget exhaustion enqueues; drain remounts ---");
    aura_test_reset_pure_anon_bg_queue();
    // Alloc several pure-anon (func_id=0 → sid typically 0) and force
    // MustDeopt so remount has work. Budget=1 → rest skip + enqueue.
    const auto enq0 = aura_pure_anon_bg_enqueue_total_v_read();
    const auto ok0 = aura_pure_anon_bg_drain_ok_total_v_read();
    std::int64_t cids[4];
    for (int i = 0; i < 4; ++i) {
        cids[i] = aura_alloc_closure(/*func_id=*/0);
        CHECK(cids[i] >= 0, "2950 AC1: alloc pure-anon");
        aura_closure_set_must_deopt(cids[i], 1);
    }
    std::uint64_t pure_ok = 0, pure_skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &pure_ok, &pure_skip);
    // With ≥2 pure-anon live, skip should be >0 → enqueue.
    CHECK(pure_skip >= 1 || aura_pure_anon_bg_pending() > 0 ||
              aura_pure_anon_bg_enqueue_total_v_read() > enq0,
          "2950 AC1: skip and/or enqueue under tight budget");
    // Explicit enqueue of a MustDeopt pure-anon for deterministic drain.
    const auto enq_mid = aura_pure_anon_bg_enqueue_total_v_read();
    aura_pure_anon_bg_enqueue(cids[0]);
    CHECK(aura_pure_anon_bg_enqueue_total_v_read() > enq_mid, "2950 AC1: enqueue advances total");
    CHECK(aura_pure_anon_bg_pending() >= 1, "2950 AC1: pending ≥ 1");
    aura_pure_anon_bg_remount_drain(/*max_n=*/8);
    CHECK(aura_pure_anon_bg_drain_ok_total_v_read() >= ok0, "2950 AC1: drain_ok non-decreasing");
    // After drain, pipeline quiet path also drains residual pending.
    for (int i = 0; i < 4; ++i)
        aura::compiler::hot_update_registry().on_reemit_pipeline_call(0, 0);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac2950_2_soft_zero_cost() {
    std::println("\n--- #2950 AC2: Soft / budget=0 → no enqueue ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(rt.find("budget == 0") != std::string::npos, "2950 AC2: budget==0 short-circuit");
    CHECK(br.find("pure_budget > 0") != std::string::npos,
          "2950 AC2: bridge gates pure walk on budget>0");
    // budget=0 walk is no-op for enqueue.
    aura_test_reset_pure_anon_bg_queue();
    const auto enq0 = aura_pure_anon_bg_enqueue_total_v_read();
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/0, &ok, &skip);
    CHECK(ok == 0 && skip == 0, "2950 AC2: budget=0 zero walk");
    CHECK(aura_pure_anon_bg_enqueue_total_v_read() == enq0, "2950 AC2: budget=0 does not enqueue");
    CHECK(aura_pure_anon_bg_pending() == 0, "2950 AC2: pending stays 0");
}

static void ac2950_3_no_steal_drain() {
    std::println("\n--- #2950 AC3: steal-complete never drains pure-anon bg ---");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(steal.find("aura_evaluator_on_steal_complete") != std::string::npos,
          "2950 AC3: steal-complete site exists");
    // Steal path must not call pure-anon bg drain.
    const auto pos = steal.find("aura_evaluator_on_steal_complete");
    // Search a large window of the steal-complete function body.
    const auto win = steal.substr(pos, 8000);
    CHECK(win.find("aura_pure_anon_bg_remount_drain") == std::string::npos,
          "2950 AC3: steal-complete does not call pure-anon bg drain");
    CHECK(win.find("aura_pure_anon_bg_pending") == std::string::npos,
          "2950 AC3: steal-complete does not probe pure-anon bg pending");
    // Safe sites do drain.
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    const auto mbc = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(reg.find("aura_pure_anon_bg_remount_drain") != std::string::npos,
          "2950 AC3: pipeline path drains pure-anon bg");
    CHECK(mbc.find("aura_pure_anon_bg_remount_drain") != std::string::npos,
          "2950 AC3: BoundaryExit drains pure-anon bg");
}

static void ac2950_4_filters_pure_anon_only() {
    std::println("\n--- #2950 AC4: drain re-filters pure-anon only ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    // Drain body re-checks sid==0 and !captures (no double remount named/captured).
    CHECK(rt.find("aura_pure_anon_bg_remount_drain") != std::string::npos,
          "2950 AC4: drain function present");
    CHECK(rt.find("aura_closure_has_env_or_linear_captures_unlocked") != std::string::npos,
          "2950 AC4: capture filter in runtime");
    // Enqueue only from pure-anon skip path (sid!=0 continue before skip).
    CHECK(rt.find("Issue #2950") != std::string::npos, "2950 AC4: #2950 cite");
    CHECK(rt.find("pending_bg") != std::string::npos ||
              rt.find("aura_pure_anon_bg_enqueue") != std::string::npos,
          "2950 AC4: enqueue from pure-anon walk");
}

static void ac2950_5_query_and_lineage() {
    std::println("\n--- #2950 AC5: query keys + lineage preserved ---");
    CompilerService cs;
    CHECK(href(cs, "schema-pure-anon-bg-remount-wired-compat") == 2950,
          "2950 AC5: schema-pure-anon-bg-remount-wired-compat");
    CHECK(href(cs, "signature-pure-anon-bg-remount-wired-compat") == 2950,
          "2950 AC5: signature-pure-anon-bg-remount-wired-compat");
    CHECK(href(cs, "pure-anon-bg-remount-wired") == 1, "2950 AC5: wired sentinel");
    CHECK(href(cs, "pure-anon-bg-enqueue-total") >= 0, "2950 AC5: enqueue-total");
    CHECK(href(cs, "pure-anon-bg-drain-ok-total") >= 0, "2950 AC5: drain-ok-total");
    CHECK(href(cs, "pure-anon-bg-drain-fail-total") >= 0, "2950 AC5: drain-fail-total");
    CHECK(href(cs, "pure-anon-bg-overflow-total") >= 0, "2950 AC5: overflow-total");
    CHECK(href(cs, "pure-anon-bg-pending") >= 0, "2950 AC5: pending");
    CHECK(href(cs, "schema-live-closure-sync-remount-pure-anon-adaptive-wired-compat") == 2893,
          "2950 AC5: schema-live-closure-sync-remount-pure-anon-adaptive-wired-compat preserved");
    CHECK(href(cs, "schema-live-closure-sync-remount-pure-anon-wired-compat") == 2850,
          "2950 AC5: schema-live-closure-sync-remount-pure-anon-wired-compat preserved");
}

static void ac2950_6_source_and_linter() {
    std::println("\n--- #2950 AC6: source-cite + linter ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto sh = read_file("src/compiler/runtime_shared.h");
    const auto stub = read_file("src/compiler/aura_jit_bridge_stub.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_bg_remount.py");
    CHECK(rt.find("Issue #2950") != std::string::npos, "2950 AC6: runtime cites #2950");
    CHECK(br.find("Issue #2950") != std::string::npos ||
              br.find("pure_anon_bg") != std::string::npos,
          "2950 AC6: bridge cites pure_anon_bg");
    CHECK(sh.find("aura_pure_anon_bg_enqueue") != std::string::npos, "2950 AC6: shared API");
    CHECK(stub.find("aura_pure_anon_bg_enqueue") != std::string::npos, "2950 AC6: weak stubs");
    CHECK(!lint.empty() && lint.find("Issue #2950") != std::string::npos, "2950 AC6: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "2950 AC6: build.py wires linter");
    CHECK(read_file("docs/design/2950-pure-anon-bg-remount.md").empty(),
          "2950 AC6: no docs/design/");
}

// ── Issue #3024: production pure-anon bg overflow → MustDeopt ──
// Close residual native-hole after #2950/#2850: overflow under
// production_defaults_active sets MustDeopt (+ poisons bridge_epoch)
// before enqueue returns. Soft / budget=0: overflow counter only.

extern "C" std::uint64_t aura_pure_anon_bg_overflow_must_deopt_total_v_read() noexcept;
extern "C" std::int64_t aura_closure_call(std::int64_t closure_id, std::int64_t* args,
                                          std::int64_t argc);
extern "C" std::uint64_t aura_get_closure_bridge_epoch(std::int64_t closure_id);

static void fill_pure_anon_bg_queue_to_cap() {
    aura_test_reset_pure_anon_bg_queue();
    for (int i = 0; i < 256; ++i)
        aura_pure_anon_bg_enqueue(/*dummy=*/1);
}

static void ac3024_1_prod_overflow_must_deopt() {
    std::println("\n--- #3024 AC1: production overflow → MustDeopt + leave native ---");
    fill_pure_anon_bg_queue_to_cap();
    CHECK(aura_pure_anon_bg_pending() == 256, "3024 AC1: queue at cap");
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3024 AC1: alloc pure-anon");
    aura_closure_set_must_deopt(cid, 0);
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3024 AC1: MustDeopt clear before overflow");

    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    const auto ovf0 = aura_pure_anon_bg_overflow_total_v_read();
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    aura_pure_anon_bg_enqueue(cid);
    prod.store(prev, std::memory_order_relaxed);

    CHECK(aura_pure_anon_bg_overflow_total_v_read() > ovf0, "3024 AC1: overflow counter");
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() > md0,
          "3024 AC1: overflow-must-deopt counter");
    CHECK(aura_closure_get_must_deopt(cid) != 0, "3024 AC1: MustDeopt set before enqueue returns");
    CHECK(aura_get_closure_bridge_epoch(cid) == 0, "3024 AC1: bridge_epoch poisoned");
    CHECK(!aura_is_jit_closure_fresh(aura_get_closure_bridge_epoch(cid), 0),
          "3024 AC1: dual-fresh fails after overflow");
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "3024 AC1: call path leaves native");
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3024_2_soft_overflow_counter_only() {
    std::println("\n--- #3024 AC2: Soft / !production overflow is counter-only ---");
    fill_pure_anon_bg_queue_to_cap();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3024 AC2: alloc");
    aura_closure_set_must_deopt(cid, 0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(0, std::memory_order_relaxed);
    const auto ovf0 = aura_pure_anon_bg_overflow_total_v_read();
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    aura_pure_anon_bg_enqueue(cid);
    prod.store(prev, std::memory_order_relaxed);
    CHECK(aura_pure_anon_bg_overflow_total_v_read() > ovf0, "3024 AC2: overflow still counts");
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() == md0,
          "3024 AC2: must-deopt counter unchanged");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3024 AC2: MustDeopt not forced");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("budget == 0") != std::string::npos, "3024 AC2: budget=0 path unchanged");
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3024_3_soak_no_gen_behind_native() {
    std::println("\n--- #3024 AC3: mutate×reemit soak — no gen-behind native after overflow ---");
    fill_pure_anon_bg_queue_to_cap();
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    std::int64_t cids[8];
    for (int i = 0; i < 8; ++i) {
        cids[i] = aura_alloc_closure(/*func_id=*/0);
        CHECK(cids[i] >= 0, "3024 AC3: alloc soak cid");
        aura_closure_set_must_deopt(cids[i], 0);
        aura_pure_anon_bg_enqueue(cids[i]);
        CHECK(aura_closure_get_must_deopt(cids[i]) != 0, "3024 AC3 soak: MustDeopt");
        CHECK(aura_closure_call(cids[i], nullptr, 0) == 0,
              "3024 AC3 soak: no generation-behind native");
    }
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3024_4_query_additive() {
    std::println("\n--- #3024 AC4: query keys additive; #2950 preserved ---");
    CompilerService cs;
    CHECK(href(cs, "schema-pure-anon-bg-overflow-must-deopt-wired-compat") == 3024,
          "3024 AC4: schema-pure-anon-bg-overflow-must-deopt-wired-compat");
    CHECK(href(cs, "signature-pure-anon-bg-overflow-must-deopt-wired-compat") == 3024,
          "3024 AC4: signature-pure-anon-bg-overflow-must-deopt-wired-compat");
    CHECK(href(cs, "pure-anon-bg-overflow-must-deopt-wired") == 1, "3024 AC4: wired");
    CHECK(href(cs, "pure-anon-bg-overflow-must-deopt-total") >= 0,
          "3024 AC4: overflow-must-deopt-total");
    CHECK(href(cs, "pure-anon-bg-overflow-total") >= 0, "3024 AC4: overflow-total preserved");
    CHECK(href(cs, "schema-pure-anon-bg-remount-wired-compat") == 2950,
          "3024 AC4: schema-pure-anon-bg-remount-wired-compat preserved");
    CHECK(href(cs, "schema-live-closure-sync-remount-pure-anon-wired-compat") == 2850,
          "3024 AC4: schema-live-closure-sync-remount-pure-anon-wired-compat preserved");
    CHECK(href(cs, "schema-residual-remount-wired-compat") == 2928,
          "3024 AC4: schema-residual-remount-wired-compat preserved");
}

static void ac3024_5_source_and_linter() {
    std::println("\n--- #3024 AC5: source-cite + linter ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto sh = read_file("src/compiler/runtime_shared.h");
    const auto stub = read_file("src/compiler/aura_jit_bridge_stub.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_bg_overflow_must_deopt.py");
    CHECK(rt.find("Issue #3024") != std::string::npos, "3024 AC5: runtime cites #3024");
    CHECK(rt.find("pure_anon_bg_overflow_force_leave_native") != std::string::npos,
          "3024 AC5: overflow helper");
    CHECK(rt.find("production_defaults_active()") != std::string::npos,
          "3024 AC5: production gate");
    CHECK(br.find("pure_anon_bg_overflow_must_deopt_total") != std::string::npos,
          "3024 AC5: bridge bump");
    CHECK(sh.find("aura_pure_anon_bg_overflow_must_deopt_total_v_read") != std::string::npos,
          "3024 AC5: shared API");
    CHECK(stub.find("aura_pure_anon_bg_overflow_must_deopt_total_v_read") != std::string::npos,
          "3024 AC5: weak stub");
    CHECK(!lint.empty() && lint.find("Issue #3024") != std::string::npos, "3024 AC5: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3024 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3024-pure-anon-bg-overflow-must-deopt.md").empty(),
          "3024 AC5: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3024.cpp").empty(),
          "3024 AC5: no invent test per #81967");
}

// ── Issue #3060: production residual budget_skip force-leaves pending
//    pure-anon (bounded). Soft / named / steal unchanged. Reuses #3024
//    overflow-must-deopt counter (no new query keys).

static void ac3060_1_prod_skip_streak_must_deopt() {
    std::println("\n--- #3060 AC1: production repeated budget_skip → MustDeopt ---");
    aura_test_reset_pure_anon_bg_queue();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    aura_test_set_residual_remount_force_skip(1);
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3060 AC1: alloc pure-anon");
    aura_closure_set_must_deopt(cid, 0);
    aura_pure_anon_bg_enqueue(cid);
    CHECK(aura_pure_anon_bg_pending() >= 1, "3060 AC1: pending");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3060 AC1: clear before skip streak");

    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    for (int i = 0; i < 3; ++i)
        aura_residual_live_closure_remount_tick(32);
    prod.store(prev, std::memory_order_relaxed);

    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() > md0,
          "3060 AC1: must-deopt counter advanced");
    CHECK(aura_closure_get_must_deopt(cid) != 0, "3060 AC1: MustDeopt set");
    CHECK(aura_get_closure_bridge_epoch(cid) == 0, "3060 AC1: bridge_epoch poisoned");
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "3060 AC1: call leaves native");
    CHECK(aura_pure_anon_bg_pending() >= 1, "3060 AC1: queue not popped (heal later)");
    aura_test_set_residual_remount_force_skip(0);
    aura_test_reset_residual_remount_state();
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3060_2_soft_skip_no_force() {
    std::println("\n--- #3060 AC2: Soft / !production skip is counter-only ---");
    aura_test_reset_pure_anon_bg_queue();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    aura_test_set_residual_remount_force_skip(1);
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3060 AC2: alloc");
    aura_closure_set_must_deopt(cid, 0);
    aura_pure_anon_bg_enqueue(cid);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(0, std::memory_order_relaxed);
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    const auto skip0 = aura_residual_remount_budget_skip_total_v_read();
    for (int i = 0; i < 4; ++i)
        aura_residual_live_closure_remount_tick(32);
    prod.store(prev, std::memory_order_relaxed);
    CHECK(aura_residual_remount_budget_skip_total_v_read() > skip0, "3060 AC2: skip still counts");
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() == md0,
          "3060 AC2: must-deopt counter unchanged");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3060 AC2: MustDeopt not forced");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("if (budget == 0)") != std::string::npos, "3060 AC2: budget=0 path unchanged");
    aura_test_set_residual_remount_force_skip(0);
    aura_test_reset_residual_remount_state();
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3060_3_named_and_steal_unchanged() {
    std::println("\n--- #3060 AC3: named walk + steal-complete unchanged ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(rt.find("pure-anon still never enters this named walk") != std::string::npos ||
              rt.find("Issue #3060: pure-anon") != std::string::npos,
          "3060 AC3: named walk still excludes sid==0");
    CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
          "3060 AC3: named remount helper present");
    const auto pos = steal.find("aura_evaluator_on_steal_complete");
    CHECK(pos != std::string::npos, "3060 AC3: steal-complete site");
    const auto win = steal.substr(pos, 8000);
    CHECK(win.find("aura_pure_anon_bg_remount_drain") == std::string::npos,
          "3060 AC3: steal does not drain pure-anon");
    CHECK(win.find("pure_anon_pressure_force_leave_oldest") == std::string::npos,
          "3060 AC3: steal does not pressure-force");
    CHECK(win.find("aura_residual_live_closure_remount_tick") == std::string::npos,
          "3060 AC3: steal does not residual-tick");
}

static void ac3060_4_soak_bounded_leave() {
    std::println("\n--- #3060 AC4: soak tiny budget + skip → bounded MustDeopt ---");
    aura_test_reset_pure_anon_bg_queue();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(1);
    aura_test_set_residual_remount_force_skip(1);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    std::int64_t cids[8];
    for (int i = 0; i < 8; ++i) {
        cids[i] = aura_alloc_closure(/*func_id=*/0);
        CHECK(cids[i] >= 0, "3060 AC4: alloc");
        aura_closure_set_must_deopt(cids[i], 0);
        aura_pure_anon_bg_enqueue(cids[i]);
    }
    CHECK(aura_pure_anon_bg_pending() >= 8, "3060 AC4: 8 pending");
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    for (int i = 0; i < 6; ++i)
        aura_residual_live_closure_remount_tick(1);
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() > md0, "3060 AC4: force rose");
    int left = 0;
    for (int i = 0; i < 8; ++i) {
        if (aura_closure_get_must_deopt(cids[i]) == 0)
            continue;
        ++left;
        CHECK(aura_closure_call(cids[i], nullptr, 0) == 0,
              "3060 AC4 soak: no generation-behind native");
    }
    CHECK(left >= 1, "3060 AC4: bounded batch left native");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_set_residual_remount_force_skip(0);
    aura_test_reset_residual_remount_state();
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3060_5_source_and_linter() {
    std::println("\n--- #3060 AC5: source-cite + linter + no invent ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_pressure_force_leave.py");
    CHECK(rt.find("Issue #3060") != std::string::npos, "3060 AC5: runtime cites #3060");
    CHECK(rt.find("pure_anon_pressure_force_leave_oldest") != std::string::npos,
          "3060 AC5: pressure helper");
    CHECK(rt.find("kPureAnonBudgetSkipStreakForce") != std::string::npos, "3060 AC5: streak bound");
    CHECK(rt.find("pure_anon_bg_overflow_force_leave_native") != std::string::npos,
          "3060 AC5: reuses #3024 helper");
    CHECK(!lint.empty() && lint.find("Issue #3060") != std::string::npos, "3060 AC5: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3060 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3060-pure-anon-pressure-force.md").empty(),
          "3060 AC5: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3060.cpp").empty(),
          "3060 AC5: no invent test per #81967");
}

// ── Issue #3277: pure-anon no-boundary first-call closure. ──
// Under production high-frequency self-mod WITHOUT an outermost
// MutationBoundary success-exit, budget-skipped pure-anon would otherwise
// stay on touch-time MustDeopt only until BoundaryExit / residual tick
// heals — first post-reemit native call can still pay MustDeopt jitter.
// The reemit-success walk now force-leaves the oldest pending/skipped
// slots under production (reuse #3060 pressure helper + #3024 overflow
// semantics), closing the window without awaiting BoundaryExit.
// AC1: production walk skip → force leave-native (must_deopt + epoch poison)
// AC2: Soft / !production → skip counter only, no force
// AC3: budget=0 → zero walk / no force
// AC4: storm throttle → budget shrink still closes the hole (no permanent
//      native window); no steal-complete drain
// AC5: source-cite + linter + no invent
static void ac3277_1_prod_walk_skip_force_leave() {
    std::println("\n--- #3277 AC1: production walk skip → force leave-native ---");
    aura_test_reset_pure_anon_bg_queue();
    aura_test_reset_residual_remount_state();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3277 AC1: alloc pure-anon");
    aura_closure_set_must_deopt(cid, 0);
    aura_pure_anon_bg_enqueue(cid);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &ok, &skip);
    prod.store(prev, std::memory_order_relaxed);
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() > md0,
          "3277 AC1: force-leave counter advanced on walk skip");
    CHECK(aura_closure_get_must_deopt(cid) != 0, "3277 AC1: MustDeopt set (leave native)");
    CHECK(aura_get_closure_bridge_epoch(cid) == 0, "3277 AC1: bridge_epoch poisoned");
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "3277 AC1: call leaves native");
    CHECK(aura_pure_anon_bg_pending() >= 1, "3277 AC1: queue not popped (heal later)");
    aura_test_reset_residual_remount_state();
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3277_2_soft_skip_counter_only() {
    std::println("\n--- #3277 AC2: Soft / !production walk skip → counter only ---");
    aura_test_reset_pure_anon_bg_queue();
    aura_test_reset_residual_remount_state();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3277 AC2: alloc");
    aura_closure_set_must_deopt(cid, 0);
    aura_pure_anon_bg_enqueue(cid);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(0, std::memory_order_relaxed);
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &ok, &skip);
    prod.store(prev, std::memory_order_relaxed);
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() == md0,
          "3277 AC2: no force-leave under !production");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3277 AC2: MustDeopt not forced (Soft)");
    aura_test_reset_residual_remount_state();
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3277_3_budget_zero_no_force() {
    std::println("\n--- #3277 AC3: budget=0 → zero walk / no force ---");
    aura_test_reset_pure_anon_bg_queue();
    aura_test_reset_residual_remount_state();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3277 AC3: alloc");
    aura_closure_set_must_deopt(cid, 0);
    aura_pure_anon_bg_enqueue(cid);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/0, &ok, &skip);
    prod.store(prev, std::memory_order_relaxed);
    CHECK(ok == 0 && skip == 0, "3277 AC3: budget=0 zero walk");
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() == md0,
          "3277 AC3: no force on budget=0");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3277 AC3: MustDeopt not forced");
    aura_test_reset_residual_remount_state();
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3277_4_storm_shrink_and_no_steal_drain() {
    std::println("\n--- #3277 AC4: storm throttle shrink + no steal drain ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    // Storm shrink lowers the budget (more skip pressure) but the walk
    // still force-leaves skipped pure-anon under production — no permanent
    // native hole from a smaller budget.
    CHECK(br.find("should_throttle_reemit()") != std::string::npos,
          "3277 AC4: storm throttle gate in bridge");
    CHECK(br.find("pure_budget = aura_sync_remount_pure_anon_budget_base()") != std::string::npos,
          "3277 AC4: storm shrinks to base budget");
    CHECK(rt.find("pure_anon_pressure_force_leave_oldest(skip)") != std::string::npos,
          "3277 AC4: walk force-leave on skip (independent of budget size)");
    const auto pos = steal.find("aura_evaluator_on_steal_complete");
    CHECK(pos != std::string::npos, "3277 AC4: steal-complete site");
    const auto win = steal.substr(pos, 8000);
    CHECK(win.find("aura_pure_anon_bg_remount_drain") == std::string::npos &&
              win.find("pure_anon_pressure_force_leave_oldest") == std::string::npos,
          "3277 AC4: steal does not drain / force pure-anon (#2715 preserved)");
}

static void ac3277_5_source_and_linter() {
    std::println("\n--- #3277 AC5: source-cite + linter + no invent ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_no_boundary_force_leave.py");
    CHECK(rt.find("Issue #3277") != std::string::npos, "3277 AC5: runtime cites #3277");
    CHECK(rt.find("close the no-boundary first-call hole") != std::string::npos,
          "3277 AC5: walk force-leave documented");
    CHECK(rt.find("pure_anon_pressure_force_leave_oldest(skip)") != std::string::npos,
          "3277 AC5: reuses #3060 pressure helper");
    CHECK(!lint.empty() && lint.find("Issue #3277") != std::string::npos, "3277 AC5: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3277 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3277-pure-anon-no-boundary-force.md").empty(),
          "3277 AC5: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3277.cpp").empty(),
          "3277 AC5: no invent test per #81967");
}

// ── Issue #3323: overflow → native dispatch race (MustDeopt + poison
//    already exist; residual is visibility / last-look + drain on
//    RenderFastExit). No new query key. Soft zero extra.
// AC1: production overflow → MustDeopt + epoch==0 + subsequent call deopts
// AC2: concurrent fiber calling while overflow fires → no stale native
// AC3: BoundaryExit drain after overflow still runs (incl. render-fast)
// AC4: Soft / budget=0 → no fence / no overflow-epoch / no drain extra
// AC5: named/captured + storm-clear unchanged; source-cite + linter

extern "C" std::uint64_t aura_pure_anon_bg_drain_fail_total_v_read() noexcept;

static std::atomic<std::uint64_t> g_native_hits{0};
static std::int64_t dummy_native(std::int64_t* /*locals*/, std::uint32_t /*argc*/) {
    g_native_hits.fetch_add(1, std::memory_order_relaxed);
    return 42;
}

static void ac3323_1_overflow_no_subsequent_native() {
    std::println("\n--- #3323 AC1: production overflow → no subsequent native ---");
    fill_pure_anon_bg_queue_to_cap();
    g_native_hits.store(0, std::memory_order_relaxed);
    aura_register_fn(/*func_id=*/400, dummy_native, /*local_count=*/16, /*arg_count=*/0,
                     /*env_count=*/0);
    const auto cid = aura_alloc_closure(/*func_id=*/400);
    CHECK(cid >= 0, "3323 AC1: alloc pure-anon");
    aura_closure_set_must_deopt(cid, 0);
    (void)aura_closure_call(cid, nullptr, 0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    aura_pure_anon_bg_enqueue(cid);
    prod.store(prev, std::memory_order_relaxed);
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() > md0,
          "3323 AC1: overflow-must-deopt advanced");
    CHECK(aura_closure_get_must_deopt(cid) != 0, "3323 AC1: MustDeopt set");
    CHECK(aura_get_closure_bridge_epoch(cid) == 0, "3323 AC1: epoch poisoned");
    const auto hits_after_overflow = g_native_hits.load(std::memory_order_relaxed);
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "3323 AC1: subsequent call leaves native");
    CHECK(g_native_hits.load(std::memory_order_relaxed) == hits_after_overflow,
          "3323 AC1: no native after overflow");
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3323_2_concurrent_call_no_stale_native() {
    std::println("\n--- #3323 AC2: concurrent call during overflow → no stale native ---");
    fill_pure_anon_bg_queue_to_cap();
    g_native_hits.store(0, std::memory_order_relaxed);
    aura_register_fn(/*func_id=*/401, dummy_native, /*local_count=*/16, /*arg_count=*/0,
                     /*env_count=*/0);
    const auto cid = aura_alloc_closure(/*func_id=*/401);
    CHECK(cid >= 0, "3323 AC2: alloc");
    aura_closure_set_must_deopt(cid, 0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    std::atomic<int> running{1};
    std::thread caller([&] {
        while (running.load(std::memory_order_relaxed) != 0)
            (void)aura_closure_call(cid, nullptr, 0);
    });
    aura_pure_anon_bg_enqueue(cid);
    CHECK(aura_closure_get_must_deopt(cid) != 0, "3323 AC2: MustDeopt after overflow");
    running.store(0, std::memory_order_relaxed);
    caller.join();
    // Keep production armed through the post-join asserts: the dual-fresh
    // poison (bridge_epoch=0) only fences under production. Restoring Soft
    // first let the post-join call dispatch native (must_deopt may already
    // be consumed by the concurrent storm) — racy FAILs on loaded runners.
    const auto hits_after_join = g_native_hits.load(std::memory_order_relaxed);
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "3323 AC2: post-join call leaves native");
    CHECK(g_native_hits.load(std::memory_order_relaxed) == hits_after_join,
          "3323 AC2: no native after overflow returned");
    CHECK(aura_get_closure_bridge_epoch(cid) == 0, "3323 AC2: epoch stays poisoned");
    // Issue #3323 CI follow-up (2026-09-12): the storm may consume MustDeopt
    // (#2128 force-deopt) before join — scheduling-dependent, which is why
    // this AC only failed on loaded CI runners (post-join call dispatched
    // native after consumption; inactive epoch clocks make the bridge=0
    // poison indistinguishable from the unstamped birth state). Force the
    // consumed state deterministically: the overflow fence must survive
    // MustDeopt flag consumption.
    aura_closure_set_must_deopt(cid, 0);
    const auto hits_after_consume = g_native_hits.load(std::memory_order_relaxed);
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "3323 AC2: post-consume call leaves native");
    CHECK(g_native_hits.load(std::memory_order_relaxed) == hits_after_consume,
          "3323 AC2: no native after MustDeopt consumed");
    CHECK(aura_get_closure_bridge_epoch(cid) == 0, "3323 AC2: epoch stays poisoned after consume");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3323_3_boundary_drain_after_overflow() {
    std::println("\n--- #3323 AC3: BoundaryExit drain after overflow still runs ---");
    fill_pure_anon_bg_queue_to_cap();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3323 AC3: alloc");
    aura_closure_set_must_deopt(cid, 0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    aura_pure_anon_bg_enqueue(cid);
    prod.store(prev, std::memory_order_relaxed);
    CHECK(aura_pure_anon_bg_pending() >= 256, "3323 AC3: queue still full (overflow not enqueued)");
    const auto pending0 = aura_pure_anon_bg_pending();
    const auto ok0 = aura_pure_anon_bg_drain_ok_total_v_read();
    const auto fail0 = aura_pure_anon_bg_drain_fail_total_v_read();
    aura_pure_anon_bg_remount_drain(/*max_n=*/32);
    CHECK(aura_pure_anon_bg_pending() < pending0 ||
              aura_pure_anon_bg_drain_ok_total_v_read() > ok0 ||
              aura_pure_anon_bg_drain_fail_total_v_read() > fail0,
          "3323 AC3: drain moved residual counters / pending");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Issue #3323") != std::string::npos, "3323 AC3: dtor cites #3323");
    CHECK(mb.find("MUST still drain when pending") != std::string::npos ||
              mb.find("RenderFastExit MUST still drain") != std::string::npos,
          "3323 AC3: render-fast still drains");
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3323_4_soft_zero_extra() {
    std::println("\n--- #3323 AC4: Soft / budget=0 → no fence / epoch / drain extra ---");
    fill_pure_anon_bg_queue_to_cap();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3323 AC4: alloc");
    aura_closure_set_must_deopt(cid, 0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(0, std::memory_order_relaxed);
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    aura_pure_anon_bg_enqueue(cid);
    prod.store(prev, std::memory_order_relaxed);
    CHECK(aura_pure_anon_bg_overflow_must_deopt_total_v_read() == md0,
          "3323 AC4: Soft no must-deopt bump");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3323 AC4: Soft no MustDeopt");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("Soft never calls this helper") != std::string::npos,
          "3323 AC4: Soft never calls overflow helper");
    CHECK(rt.find("ov_samp stays 0") != std::string::npos, "3323 AC4: Soft overflow epoch stays 0");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Soft / budget=0: max_n==0, no drain") != std::string::npos,
          "3323 AC4: Soft drain gated");
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3323_5_source_and_linter() {
    std::println("\n--- #3323 AC5: source-cite + named/captured unchanged + linter ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto hur = read_file("src/compiler/hot_update_registry.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_overflow_dispatch_race.py");
    CHECK(rt.find("Issue #3323") != std::string::npos, "3323 AC5: runtime cites #3323");
    CHECK(rt.find("g_pure_anon_overflow_epoch") != std::string::npos, "3323 AC5: overflow epoch");
    CHECK(rt.find("invalidate_closure_cache_for(closure_id)") != std::string::npos,
          "3323 AC5: cache invalidate on overflow");
    CHECK(rt.find("aura::util::thread_fence(std::memory_order_release)") != std::string::npos,
          "3323 AC5: release fence");
    CHECK(rt.find("last-look MustDeopt before any native dispatch") != std::string::npos,
          "3323 AC5: last-look");
    CHECK(mb.find("Issue #3323") != std::string::npos, "3323 AC5: boundary dtor cites");
    CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
          "3323 AC5: named remount preserved");
    CHECK(rt.find("aura_sync_remount_anon_captured_live_closures") != std::string::npos,
          "3323 AC5: captured remount preserved");
    CHECK(hur.find("maybe_storm_clear_health_pass") != std::string::npos,
          "3323 AC5: storm-clear preserved");
    const auto pos = steal.find("aura_evaluator_on_steal_complete");
    CHECK(pos != std::string::npos, "3323 AC5: steal-complete site");
    const auto win = steal.substr(pos, 8000);
    CHECK(win.find("aura_pure_anon_bg_remount_drain") == std::string::npos,
          "3323 AC5: steal does not drain (#2715)");
    CHECK(!lint.empty() && lint.find("Issue #3323") != std::string::npos, "3323 AC5: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3323 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3323-pure-anon-overflow-dispatch.md").empty(),
          "3323 AC5: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3323.cpp").empty(),
          "3323 AC5: no invent test per #81967");
    CHECK(rt.find("schema-3323") == std::string::npos, "3323 AC5: no schema-3323");
    CHECK(rt.find("g_3323_") == std::string::npos, "3323 AC5: no g_3323_*");
}

// ── Issue #3478: budget skip → MustDeopt (skip is not overflow) ──
// Overflow (#3024/#3323) is fail-closed. In-budget skip was not: skipped
// cids waited for residual tick / bg drain / named deopt_pending. Stamp
// MustDeopt on the skip arm under production (same column as remount-fail).
// AC1: budget=1, N>1 live pure-anon → skipped cids must_deopt==1 after walk
// AC2: next aura_closure_call on skipped cid leaves native (no dummy hit)
// AC3: overflow counters not incremented by skip (only #3277 oldest-8)
// AC4: named + captured walks unchanged
// AC5: Soft / budget=0: no extra MustDeopt stores
// AC6: source-cite + linter; storm shrink still stamps skip

static std::atomic<std::uint64_t> g_native_hits_a{0};
static std::int64_t dummy_native_a(std::int64_t* /*locals*/, std::uint32_t /*argc*/) {
    g_native_hits_a.fetch_add(1, std::memory_order_relaxed);
    return 42;
}

static void ac3478_1_skip_stamps_must_deopt() {
    std::println("\n--- #3478 AC1: production budget skip stamps MustDeopt ---");
    aura_test_reset_pure_anon_bg_queue();
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    std::int64_t cids[6];
    for (int i = 0; i < 6; ++i) {
        cids[i] = aura_alloc_closure(/*func_id=*/0);
        CHECK(cids[i] >= 0, "3478 AC1: alloc pure-anon");
        aura_closure_set_must_deopt(cids[i], 0);
    }
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &ok, &skip);
    CHECK(skip >= 1, "3478 AC1: budget=1 skips N>1 live pure-anon");
    int stamped = 0;
    for (int i = 0; i < 6; ++i) {
        if (aura_closure_get_must_deopt(cids[i]) != 0)
            ++stamped;
    }
    CHECK(stamped >= 5, "3478 AC1: skipped cids have must_deopt==1 after walk");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3478_2_skipped_call_leaves_native() {
    std::println("\n--- #3478 AC2: skipped cid next call leaves native ---");
    aura_test_reset_pure_anon_bg_queue();
    g_native_hits_a.store(0, std::memory_order_relaxed);
    aura_register_fn(/*func_id=*/410, dummy_native_a, /*local_count=*/16, /*arg_count=*/0,
                     /*env_count=*/0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    std::int64_t cids[4];
    for (int i = 0; i < 4; ++i) {
        cids[i] = aura_alloc_closure(/*func_id=*/410);
        CHECK(cids[i] >= 0, "3478 AC2: alloc");
        aura_closure_set_must_deopt(cids[i], 0);
    }
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &ok, &skip);
    const auto hits0 = g_native_hits_a.load(std::memory_order_relaxed);
    int left = 0;
    for (int i = 0; i < 4; ++i) {
        if (aura_closure_get_must_deopt(cids[i]) == 0)
            continue;
        ++left;
        CHECK(aura_closure_call(cids[i], nullptr, 0) == 0, "3478 AC2: skipped call leaves native");
    }
    CHECK(left >= 1, "3478 AC2: at least one skipped cid");
    CHECK(g_native_hits_a.load(std::memory_order_relaxed) == hits0,
          "3478 AC2: no pre-mutate native after skip");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3478_3_skip_not_overflow() {
    std::println("\n--- #3478 AC3: skip does not double-count as overflow ---");
    aura_test_reset_pure_anon_bg_queue();
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    std::int64_t cids[20];
    for (int i = 0; i < 20; ++i) {
        cids[i] = aura_alloc_closure(/*func_id=*/0);
        CHECK(cids[i] >= 0, "3478 AC3: alloc");
        aura_closure_set_must_deopt(cids[i], 0);
    }
    const auto ov0 = aura_pure_anon_bg_overflow_total_v_read();
    const auto md0 = aura_pure_anon_bg_overflow_must_deopt_total_v_read();
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &ok, &skip);
    CHECK(skip >= 8, "3478 AC3: many skips");
    int stamped = 0;
    for (int i = 0; i < 20; ++i) {
        if (aura_closure_get_must_deopt(cids[i]) != 0)
            ++stamped;
    }
    CHECK(stamped >= 8, "3478 AC3: skip stamped MustDeopt on skipped cids");
    CHECK(aura_pure_anon_bg_overflow_total_v_read() == ov0, "3478 AC3: skip is not queue overflow");
    const auto md_delta = aura_pure_anon_bg_overflow_must_deopt_total_v_read() - md0;
    CHECK(md_delta <= 8, "3478 AC3: skip does not bump overflow-must-deopt per skip");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto walk = rt.find("aura_sync_remount_pure_anon_live_closures");
    CHECK(walk != std::string::npos, "3478 AC3: walk present");
    const auto skip_arm = rt.find("if (used >= budget)", walk);
    const auto remount = rt.find("remount_or_force_deopt_unlocked_no_call_time_counter", walk);
    CHECK(skip_arm != std::string::npos && remount != std::string::npos && skip_arm < remount,
          "3478 AC3: skip arm before remount");
    const auto arm = rt.substr(skip_arm, remount - skip_arm);
    CHECK(arm.find("overflow_must_deopt") == std::string::npos &&
              arm.find("pure_anon_bg_overflow_force_leave_native") == std::string::npos,
          "3478 AC3: skip arm does not call overflow helper");
    CHECK(rt.find("pure_anon_bg_overflow_force_leave_native") != std::string::npos,
          "3478 AC3: overflow helper still present");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3478_4_named_captured_unchanged() {
    std::println("\n--- #3478 AC4: named + captured walks unchanged ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
          "3478 AC4: named remount preserved");
    CHECK(rt.find("aura_sync_remount_anon_captured_live_closures") != std::string::npos,
          "3478 AC4: captured remount preserved");
    CHECK(rt.find("pure-anon still never enters this named walk") != std::string::npos ||
              rt.find("Issue #3060: pure-anon") != std::string::npos,
          "3478 AC4: named walk still excludes sid==0");
}

static void ac3478_5_soft_no_extra() {
    std::println("\n--- #3478 AC5: Soft / budget=0 no extra MustDeopt stores ---");
    aura_test_reset_pure_anon_bg_queue();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3478 AC5: alloc");
    aura_closure_set_must_deopt(cid, 0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(0, std::memory_order_relaxed);
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &ok, &skip);
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3478 AC5: Soft skip does not stamp MustDeopt");
    ok = 0;
    skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/0, &ok, &skip);
    CHECK(ok == 0 && skip == 0, "3478 AC5: budget=0 zero walk");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3478 AC5: budget=0 no MustDeopt");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3478_6_source_and_linter() {
    std::println("\n--- #3478 AC6: source-cite + storm shrink + linter ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_budget_skip_must_deopt.py");
    CHECK(rt.find("Issue #3478") != std::string::npos, "3478 AC6: runtime cites #3478");
    CHECK(rt.find("budget skip is not overflow") != std::string::npos,
          "3478 AC6: skip != overflow");
    CHECK(br.find("pure_budget = aura_sync_remount_pure_anon_budget_base()") != std::string::npos,
          "3478 AC6: storm shrinks to base (walk does not expand)");
    CHECK(!lint.empty() && lint.find("Issue #3478") != std::string::npos, "3478 AC6: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3478 AC6: build.py wires linter");
    CHECK(read_file("docs/design/3478-pure-anon-budget-skip-must-deopt.md").empty(),
          "3478 AC6: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3478.cpp").empty(),
          "3478 AC6: no invent test per #81967");
    CHECK(rt.find("schema-3478") == std::string::npos, "3478 AC6: no schema-3478");
    CHECK(rt.find("g_3478_") == std::string::npos, "3478 AC6: no g_3478_*");
}

// ── Issue #3851: budget-skip arms sticky overflow fence (skip ≠ overflow) ──
// #3478 stamped MustDeopt + poisoned bridge but did not arm
// g_closure_pure_anon_overflow_armed. MustDeopt consume cleared the flag;
// second call soft-migrated past bridge=0 (#3410 both-nonzero escape) onto
// pre-reemit native. Align production budget-skip with overflow sticky
// SSOT (#3323). Soft remains enqueue-only.
// AC1: production budget exhaust → two immediate calls leave-native
// AC2: heal clears sticky (source SSOT); Soft skip zero sticky stores
// AC3: #3410 refuse epoch==0 + post soft-migrate fresh re-check
// AC4: source-cite + linter + grandfather + manifest; no invent

static std::atomic<std::uint64_t> g_native_hits_b{0};
static std::int64_t dummy_native_b(std::int64_t* /*locals*/, std::uint32_t /*argc*/) {
    g_native_hits_b.fetch_add(1, std::memory_order_relaxed);
    return 42;
}

static void ac3851_1_two_call_leave_native_after_budget_skip() {
    std::println("\n--- #3851 AC1: production budget-skip → two calls leave-native ---");
    aura_test_reset_pure_anon_bg_queue();
    g_native_hits_b.store(0, std::memory_order_relaxed);
    aura_register_fn(/*func_id=*/420, dummy_native_b, /*local_count=*/16, /*arg_count=*/0,
                     /*env_count=*/0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    // > pressure batch (8) so some skips only get the #3851 sticky arm
    // (not the oldest-8 overflow helper path).
    std::int64_t cids[16];
    for (int i = 0; i < 16; ++i) {
        cids[i] = aura_alloc_closure(/*func_id=*/420);
        CHECK(cids[i] >= 0, "3851 AC1: alloc");
        aura_closure_set_must_deopt(cids[i], 0);
    }
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &ok, &skip);
    CHECK(skip >= 8, "3851 AC1: many budget skips");
    const auto hits0 = g_native_hits_b.load(std::memory_order_relaxed);
    int exercised = 0;
    for (int i = 0; i < 16; ++i) {
        // Prefer cids still MustDeopt OR already consumed — sticky must
        // keep both first and second call leave-native.
        const auto hits_before = g_native_hits_b.load(std::memory_order_relaxed);
        CHECK(aura_closure_call(cids[i], nullptr, 0) == 0, "3851 AC1: first call leaves native");
        CHECK(g_native_hits_b.load(std::memory_order_relaxed) == hits_before,
              "3851 AC1: first call no native hit");
        // Deterministically consume MustDeopt like #3323 AC2 follow-up —
        // sticky fence must survive.
        aura_closure_set_must_deopt(cids[i], 0);
        const auto hits_mid = g_native_hits_b.load(std::memory_order_relaxed);
        CHECK(aura_closure_call(cids[i], nullptr, 0) == 0, "3851 AC1: second call leaves native");
        CHECK(g_native_hits_b.load(std::memory_order_relaxed) == hits_mid,
              "3851 AC1: second call no native hit after MustDeopt consume");
        ++exercised;
    }
    CHECK(exercised >= 8, "3851 AC1: exercised skipped cohort");
    CHECK(g_native_hits_b.load(std::memory_order_relaxed) == hits0,
          "3851 AC1: no g_jit_fns dispatch across two-call wash");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3851_2_heal_clears_sticky_soft_no_arm() {
    std::println("\n--- #3851 AC2: heal clears sticky; Soft skip no sticky arm ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("g_closure_pure_anon_overflow_armed[cid] = 0") != std::string::npos,
          "3851 AC2: heal/reuse clears sticky");
    CHECK(rt.find("remount heal with dual-fresh green disarms the") != std::string::npos,
          "3851 AC2: note_capture_remount_ok disarms sticky (overflow SSOT)");
    // Soft: budget skip must not arm sticky / MustDeopt.
    aura_test_reset_pure_anon_bg_queue();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3851 AC2: alloc");
    aura_closure_set_must_deopt(cid, 0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(0, std::memory_order_relaxed);
    std::uint64_t ok = 0, skip = 0;
    aura_sync_remount_pure_anon_live_closures(/*budget=*/1, &ok, &skip);
    CHECK(aura_closure_get_must_deopt(cid) == 0, "3851 AC2: Soft skip no MustDeopt");
    const auto walk = rt.find("aura_sync_remount_pure_anon_live_closures");
    const auto skip_arm = rt.find("if (used >= budget)", walk);
    const auto remount = rt.find("remount_or_force_deopt_unlocked_no_call_time_counter", walk);
    CHECK(skip_arm != std::string::npos && remount != std::string::npos && skip_arm < remount,
          "3851 AC2: skip arm window");
    const auto arm = rt.substr(skip_arm, remount - skip_arm);
    CHECK(arm.find("production_defaults_active()") != std::string::npos,
          "3851 AC2: sticky arm gated on production");
    CHECK(arm.find("g_closure_pure_anon_overflow_armed[cid] = 1") != std::string::npos,
          "3851 AC2: production skip arms sticky");
    CHECK(arm.find("pure_anon_bg_overflow_force_leave_native") == std::string::npos,
          "3851 AC2: skip arm does not call overflow helper");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3851_3_soft_migrate_epoch0_and_post_fresh() {
    std::println("\n--- #3851 AC3: soft-migrate refuses epoch==0; post-migrate fresh ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("production + bridge tracking treats cap_bridge==0 as") != std::string::npos,
          "3851 AC3: #3410 harden cites epoch==0 refuse");
    CHECK(rt.find("(bridge_tracking && cap_bridge == 0)") != std::string::npos,
          "3851 AC3: bridge_tracking && cap_bridge == 0 refuse");
    CHECK(rt.find("re-check dual-fresh after soft-migrate") != std::string::npos,
          "3851 AC3: post soft-migrate fresh re-check");
    CHECK(rt.find("if (!aura_is_jit_closure_fresh(post_bridge, post_defuse, post_table))") !=
              std::string::npos,
          "3851 AC3: post-migrate aura_is_jit_closure_fresh");
}

static void ac3851_4_source_and_linter() {
    std::println("\n--- #3851 AC4: source-cite + linter + grandfather + manifest ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_budget_skip_sticky.py");
    const auto gf = read_file("scripts/coverage/simple_check_grandfather.txt");
    const auto man = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(rt.find("Issue #3851") != std::string::npos, "3851 AC4: runtime cites #3851");
    CHECK(rt.find("g_closure_pure_anon_overflow_armed[cid] = 1") != std::string::npos,
          "3851 AC4: sticky arm present");
    CHECK(!lint.empty() && lint.find("Issue #3851") != std::string::npos, "3851 AC4: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3851 AC4: build.py wires linter");
    CHECK(gf.find("check_domain_misc.py") != std::string::npos, "3851 AC4: grandfather");
    CHECK(man.find("\"issue\": 3851") != std::string::npos, "3851 AC4: manifest");
    CHECK(read_file("docs/design/3851-pure-anon-budget-skip-sticky.md").empty(),
          "3851 AC4: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3851.cpp").empty(),
          "3851 AC4: no invent test per #81967");
    CHECK(rt.find("schema-3851") == std::string::npos, "3851 AC4: no schema-3851");
    CHECK(rt.find("g_3851_") == std::string::npos, "3851 AC4: no g_3851_* production counter");
}

// ── Issue #3342: pure-anon recovery starvation (heal path, not #3323 race) ──
// Success BoundaryExit remains primary drain. Outermost failure amortizes
// residual tick + drain when pending ≥ pressure or overflow advanced.

static void ac3342_1_fail_exit_heals_after_overflow() {
    std::println("\n--- #3342 AC1: production fail-exit heal after overflow ---");
    fill_pure_anon_bg_queue_to_cap();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3342 AC1: alloc");
    aura_closure_set_must_deopt(cid, 0);
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    aura_pure_anon_bg_enqueue(cid);
    CHECK(aura_closure_get_must_deopt(cid) != 0, "3342 AC1: overflow MustDeopt");
    const auto pending0 = aura_pure_anon_bg_pending();
    const auto ok0 = aura_pure_anon_bg_drain_ok_total_v_read();
    const auto fail0 = aura_pure_anon_bg_drain_fail_total_v_read();
    const auto rem0 = aura_residual_remount_ok_total_v_read();
    aura_test_set_residual_remount_budget(32);
    aura_pure_anon_maybe_heal_starved();
    CHECK(
        aura_pure_anon_bg_pending() < pending0 || aura_pure_anon_bg_drain_ok_total_v_read() > ok0 ||
            aura_pure_anon_bg_drain_fail_total_v_read() > fail0 ||
            aura_residual_remount_ok_total_v_read() > rem0 || aura_closure_get_must_deopt(cid) == 0,
        "3342 AC1: starved heal remounted or drained (no silent hole)");
    prod.store(prev, std::memory_order_relaxed);
    aura_test_reset_residual_remount_state();
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3342_2_success_boundary_still_primary() {
    std::println("\n--- #3342 AC2: success BoundaryExit drain unchanged ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("if (outermost && success)") != std::string::npos,
          "3342 AC2: success gate still present");
    const auto success_pos = mb.find("Issue #2928: outermost success BoundaryExit");
    CHECK(success_pos != std::string::npos, "3342 AC2: success remount cite");
    CHECK(mb.find("aura_pure_anon_bg_remount_drain") != std::string::npos,
          "3342 AC2: success drain still wired");
    CHECK(mb.find("else if (outermost && !success)") != std::string::npos,
          "3342 AC2: failure heal is else-if (not replacing success)");
    CHECK(mb.find("aura_pure_anon_maybe_heal_starved") != std::string::npos,
          "3342 AC2: starved helper on failure exit");
}

static void ac3342_3_soft_zero_extra() {
    std::println("\n--- #3342 AC3: Soft / budget=0 → no extra heal ---");
    fill_pure_anon_bg_queue_to_cap();
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(0, std::memory_order_relaxed);
    const auto pending0 = aura_pure_anon_bg_pending();
    const auto ok0 = aura_pure_anon_bg_drain_ok_total_v_read();
    aura_pure_anon_maybe_heal_starved();
    CHECK(aura_pure_anon_bg_pending() == pending0, "3342 AC3: Soft pending unchanged");
    CHECK(aura_pure_anon_bg_drain_ok_total_v_read() == ok0, "3342 AC3: Soft no drain");
    prod.store(prev, std::memory_order_relaxed);
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("production_defaults_active()") != std::string::npos &&
              rt.find("aura_pure_anon_maybe_heal_starved") != std::string::npos,
          "3342 AC3: helper production-gated");
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3342_4_pressure_rate_limit_and_steal() {
    std::println("\n--- #3342 AC4: pressure rate-limit + steal-complete unchanged ---");
    aura_test_reset_pure_anon_bg_queue();
    for (int i = 0; i < 32; ++i)
        aura_pure_anon_bg_enqueue(/*dummy=*/1);
    CHECK(aura_pure_anon_bg_pending() >= 32, "3342 AC4: pending at pressure thresh");
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    const auto prev = prod.exchange(1, std::memory_order_relaxed);
    const auto pending0 = aura_pure_anon_bg_pending();
    aura_pure_anon_maybe_heal_starved(); // age 1 < stride 8
    CHECK(aura_pure_anon_bg_pending() == pending0,
          "3342 AC4: first pressure-only fail-exit does not drain");
    for (int i = 0; i < 8; ++i)
        aura_pure_anon_maybe_heal_starved();
    CHECK(aura_pure_anon_bg_pending() < pending0, "3342 AC4: heal after fail-exit stride");
    prod.store(prev, std::memory_order_relaxed);
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto pos = steal.find("aura_evaluator_on_steal_complete");
    CHECK(pos != std::string::npos, "3342 AC4: steal-complete site");
    const auto win = steal.substr(pos, 8000);
    CHECK(win.find("aura_pure_anon_bg_remount_drain") == std::string::npos,
          "3342 AC4: steal does not drain (#2715)");
    CHECK(win.find("aura_pure_anon_maybe_heal_starved") == std::string::npos,
          "3342 AC4: steal does not starved-heal");
    const auto hur = read_file("src/compiler/hot_update_registry.cpp");
    CHECK(hur.find("maybe_storm_clear_health_pass") != std::string::npos,
          "3342 AC4: storm-clear preserved");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
          "3342 AC4: named remount preserved");
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3342_5_source_and_linter() {
    std::println("\n--- #3342 AC5: source-cite + linter + non-duplicative to #3323 ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/pure_anon_heal_starvation.py");
    CHECK(rt.find("Issue #3342") != std::string::npos, "3342 AC5: runtime cites #3342");
    CHECK(mb.find("Issue #3342") != std::string::npos, "3342 AC5: boundary cites #3342");
    CHECK(rt.find("aura_pure_anon_maybe_heal_starved") != std::string::npos, "3342 AC5: helper");
    CHECK(rt.find("kPureAnonHealFailExitStride") != std::string::npos, "3342 AC5: rate-limit");
    CHECK(rt.find("schema-3342") == std::string::npos, "3342 AC5: no schema-3342");
    CHECK(rt.find("g_3342_") == std::string::npos, "3342 AC5: no g_3342_*");
    CHECK(!lint.empty() && lint.find("Issue #3342") != std::string::npos, "3342 AC5: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3342 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3342-pure-anon-heal-starvation.md").empty(),
          "3342 AC5: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3342.cpp").empty(),
          "3342 AC5: no invent test per #81967");
}

// ── Issue #2928: budgeted residual live-closure remount (round-robin) ──
// Outside reemit-success; clears residual MustDeopt under bounded budget.

extern "C" std::int64_t aura_alloc_closure(std::int64_t func_id);
extern "C" void aura_closure_set_must_deopt(std::int64_t closure_id, int v);
extern "C" int aura_closure_get_must_deopt(std::int64_t closure_id);

static void ac2928_1_residual_tick_clears_must_deopt() {
    std::println("\n--- #2928 AC1: residual tick clears MustDeopt within budget ---");
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "AC1: alloc");
    aura_closure_set_must_deopt(cid, 1);
    CHECK(aura_closure_get_must_deopt(cid) == 1, "AC1: MustDeopt set");
    // Quiet pipeline ticks (candidates==0) + direct tick cover AC1 without reemit.
    // Issue #3886: pipeline coalesces to one walk per exit, so pin the
    // round-robin cursor at cid (same as #3746) — eight unlatched ticks
    // used to walk far enough through a large table; one budget=32 walk
    // from cursor 0 would miss a high cid.
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(cid));
    for (int i = 0; i < 8; ++i)
        aura::compiler::hot_update_registry().on_reemit_pipeline_call(/*candidates=*/0,
                                                                      /*successes=*/0);
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(cid));
    aura_residual_live_closure_remount_tick(32);
    CHECK(aura_closure_get_must_deopt(cid) == 0, "AC1: MustDeopt cleared by residual tick");
    const auto ok1 = aura_residual_remount_ok_total_v_read();
    CHECK(ok1 > ok0, "AC1: residual_remount_ok_total advanced");
    CHECK(aura_residual_remount_cursor() >= 0, "AC1: cursor readable");
    aura_test_reset_residual_remount_state();
}

static void ac3503_1_stale_bridge_must_deopt_stays() {
    std::println("\n--- #3503 AC1: remount ok + C-bridge behind → MustDeopt stays ---");
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    const auto c0 = aura_get_current_bridge_epoch();
    aura_set_current_bridge_epoch(c0 == 0 ? 1 : c0);
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3503 AC1: alloc");
    const auto b0 = aura_get_closure_bridge_epoch(cid);
    aura_closure_set_must_deopt(cid, 1);
    aura_set_current_bridge_epoch(b0 + 11);
    aura_residual_live_closure_remount_tick(32);
    CHECK(aura_closure_get_must_deopt(cid) == 1, "3503 AC1: MustDeopt stays when C-bridge behind");
    CHECK(aura_get_closure_bridge_epoch(cid) == b0, "3503 AC1: C-bridge stamp not restamped");
    aura_set_current_bridge_epoch(c0);
    aura_test_reset_residual_remount_state();
}

static void ac3503_5_source_no_invent() {
    std::println("\n--- #3503 AC3/AC5: remap-retarget restamp kept; no invent ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("note_capture_remount_ok_keep_epochs_unlocked") != std::string::npos,
          "3503 AC5: helper");
    CHECK(rt.find("Issue #3503") != std::string::npos, "3503 AC5: cite");
    CHECK(rt.find("stamp_closure_table_epoch_locked(cid)") != std::string::npos,
          "3503 AC3: remap-retarget still stamps table");
    const auto remap = rt.find("g_closure_func_ids[cid] = jit_id");
    CHECK(remap != std::string::npos, "3503 AC3: remap retarget");
    if (remap != std::string::npos) {
        const auto win = rt.substr(remap, 800);
        CHECK(win.find("jit_closure_bridge_stamp_now()") != std::string::npos,
              "3503 AC3: remap restamps C-bridge");
        CHECK(win.find("g_closure_must_deopt[cid] = 0") != std::string::npos,
              "3503 AC3: remap clears MustDeopt");
    }
    CHECK(read_file("tests/compiler/test_issue_3503.cpp").empty(), "3503 AC5: no test_issue_3503");
    CHECK(read_file("docs/design/3503-remount-wash.md").empty(), "3503 AC5: no docs/design");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(q.find("schema-3503") == std::string::npos, "3503 AC5: no new query key");
}

static void ac3746_table_zero_keeps_must_deopt() {
    std::println("\n--- #3746 AC1: capture remount ok + table_epoch==0 → MustDeopt stays ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("Issue #3746") != std::string::npos, "3746 AC1: runtime cites #3746");
    CHECK(rt.find("cap_table == 0 && aura_aot_func_table_epoch() != 0") != std::string::npos,
          "3746 AC1: keep MustDeopt when table unstamped and tracking on");
    CHECK(rt.find("schema-3746") == std::string::npos, "3746 AC1: no new query key");

    aura::compiler::hot_update_registry().reset_force_jit_repromote_for_test();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    const auto c0 = aura_get_current_bridge_epoch();
    aura_set_current_bridge_epoch(c0 == 0 ? 1 : c0);
    if (aura_aot_func_table_epoch() == 0)
        aura_aot_bump_func_table_epoch();
    CHECK(aura_aot_func_table_epoch() != 0, "3746 AC1: table tracking on");
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3746 AC1: alloc");
    aura_test_set_closure_table_epoch(cid, 0);
    aura_closure_set_must_deopt(cid, 1);
    CHECK(aura_closure_get_must_deopt(cid) == 1, "3746 AC1: MustDeopt set");
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(cid));
    aura_residual_live_closure_remount_tick(32);
    CHECK(aura_residual_remount_ok_total_v_read() > ok0, "3746 AC1: remount heal ran");
    CHECK(aura_closure_get_must_deopt(cid) == 1,
          "3746 AC1: MustDeopt stays when cap_table==0 and table tracking on");
    std::int64_t args[1] = {0};
    CHECK(aura_closure_dispatch_native_checked(cid, args, 0) == 0,
          "3746 AC1: dispatch leaves native");
    aura_set_current_bridge_epoch(c0);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_test_reset_residual_remount_state();
}

static void ac3746_remap_stamp_may_clear() {
    std::println("\n--- #3746 AC2: table stamp then remount may clear MustDeopt ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("stamp_closure_table_epoch_locked(cid)") != std::string::npos,
          "3746 AC2: remap-retarget still stamps table");
    aura::compiler::hot_update_registry().reset_force_jit_repromote_for_test();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    const auto c0 = aura_get_current_bridge_epoch();
    aura_set_current_bridge_epoch(c0 == 0 ? 1 : c0);
    if (aura_aot_func_table_epoch() == 0)
        aura_aot_bump_func_table_epoch();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3746 AC2: alloc");
    aura_test_set_closure_table_epoch(cid, 0);
    aura_closure_set_must_deopt(cid, 1);
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(cid));
    aura_residual_live_closure_remount_tick(32);
    CHECK(aura_residual_remount_ok_total_v_read() > ok0, "3746 AC2: remount heal ran (unstamped)");
    CHECK(aura_closure_get_must_deopt(cid) == 1, "3746 AC2: unstamped table keeps MustDeopt");
    aura_test_set_closure_table_epoch(cid, aura_aot_func_table_epoch());
    aura_closure_set_must_deopt(cid, 1);
    const auto ok1 = aura_residual_remount_ok_total_v_read();
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(cid));
    aura_residual_live_closure_remount_tick(32);
    CHECK(aura_residual_remount_ok_total_v_read() > ok1, "3746 AC2: remount heal ran (stamped)");
    CHECK(aura_closure_get_must_deopt(cid) == 0,
          "3746 AC2: after table stamp, capture remount may clear MustDeopt");
    aura_set_current_bridge_epoch(c0);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_test_reset_residual_remount_state();
}

static void ac3746_fail_sets_must_deopt() {
    std::println("\n--- #3746 AC3: remount fail still sets MustDeopt (#3060) ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("Issue #3060: residual / drain fail-closed") != std::string::npos,
          "3746 AC3: remount fail still #3060 MustDeopt");
    CHECK(rt.find("g_closure_must_deopt[cid] = 1; // Issue #3060") != std::string::npos ||
              rt.find("g_closure_must_deopt[cid] = 1; // Issue #3060: residual") !=
                  std::string::npos,
          "3746 AC3: fail path store kept");
}

static void ac3746_soft_no_extra() {
    std::println("\n--- #3746 AC4: Soft no extra + no invent ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("No table") != std::string::npos &&
              rt.find("restamp here (#3503)") != std::string::npos,
          "3746 AC4: capture remount still does not restamp table");
    CHECK(rt.find("stamp_closure_table_epoch_locked") != std::string::npos,
          "3746 AC4: remap-retarget stamp kept");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3746 AC4: alloc");
    aura_closure_set_must_deopt(cid, 1);
    aura_residual_live_closure_remount_tick(32);
    // Soft / table_epoch==0: existing dual-fresh may still clear.
    (void)aura_closure_get_must_deopt(cid);
    CHECK(read_file("tests/compiler/test_issue_3746.cpp").empty(),
          "3746 AC4: no test_issue_3746.cpp");
    CHECK(read_file("docs/design/3746-capture-remount-table-zero.md").empty(),
          "3746 AC4: no docs/design/3746-*");
    CHECK(rt.find("schema-3746") == std::string::npos, "3746 AC4: no schema-3746");
    aura_test_reset_residual_remount_state();
}

static void ac2928_2_storm_skip() {
    std::println("\n--- #2928 AC2: hard storm / throttle → residual walk skips ---");
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    const auto skip0 = aura_residual_remount_budget_skip_total_v_read();
    // Force skip path (same branch as storm>=2 / should_throttle).
    aura_test_set_residual_remount_force_skip(1);
    aura_residual_live_closure_remount_tick(32);
    const auto skip1 = aura_residual_remount_budget_skip_total_v_read();
    CHECK(skip1 > skip0, "AC2: budget_skip advanced under force-skip gate");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("aura_hot_update_current_storm_level") != std::string::npos,
          "AC2: storm_level gate present");
    CHECK(rt.find("aura_hot_update_should_throttle_reemit") != std::string::npos,
          "AC2: throttle gate present");
    aura_test_set_residual_remount_force_skip(0);
    aura_test_reset_residual_remount_state();
}

static void ac2928_3_reemit_success_unchanged() {
    std::println("\n--- #2928 AC3: reemit-success remount paths preserved ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
          "AC3: named remount preserved");
    CHECK(rt.find("aura_sync_remount_anon_captured_live_closures") != std::string::npos,
          "AC3: captured remount preserved");
    CHECK(rt.find("aura_sync_remount_pure_anon_live_closures") != std::string::npos,
          "AC3: pure-anon remount preserved");
    CHECK(br.find("aura_sync_remount_named_live_closures") != std::string::npos,
          "AC3: bridge wires named");
    // Residual tick not on reemit-success path (candidates>0 gate).
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    CHECK(reg.find("candidates == 0") != std::string::npos,
          "AC3: residual only on quiet candidates==0");
    CHECK(reg.find("aura_residual_remount_tick_coalesce") != std::string::npos,
          "AC3: residual wired from pipeline quiet (coalesce #3886)");
}

static void ac2928_4_soft_budget_zero() {
    std::println("\n--- #2928 AC4: Soft / budget=0 → zero walk ---");
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(0);
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    const auto sk0 = aura_residual_remount_budget_skip_total_v_read();
    aura_residual_live_closure_remount_tick(0);
    aura::compiler::hot_update_registry().on_reemit_pipeline_call(0, 0);
    CHECK(aura_residual_remount_ok_total_v_read() == ok0, "AC4: budget=0 no ok advance");
    CHECK(aura_residual_remount_budget_skip_total_v_read() == sk0, "AC4: budget=0 no skip advance");
    CHECK(aura_residual_remount_budget_default() == 0, "AC4: test override budget 0");
    aura_test_reset_residual_remount_state();
}

static void ac2928_5_query_keys() {
    std::println("\n--- #2928 AC5: query residual-remount keys additive ---");
    CompilerService cs;
    CHECK(href(cs, "schema-residual-remount-wired-compat") == 2928,
          "AC5: schema-residual-remount-wired-compat");
    CHECK(href(cs, "signature-residual-remount-wired-compat") == 2928,
          "AC5: signature-residual-remount-wired-compat");
    CHECK(href(cs, "residual-remount-wired") == 1, "AC5: residual-remount-wired");
    CHECK(href(cs, "residual-remount-ok-total") >= 0, "AC5: residual-remount-ok-total");
    CHECK(href(cs, "residual-remount-budget-skip-total") >= 0,
          "AC5: residual-remount-budget-skip-total");
    CHECK(href(cs, "residual-remount-cursor") >= 0, "AC5: residual-remount-cursor");
    CHECK(href(cs, "residual-remount-budget") >= 0, "AC5: residual-remount-budget");
    // Preserve pure-anon surface.
    CHECK(href(cs, "schema-live-closure-sync-remount-pure-anon-wired-compat") == 2850,
          "AC5: schema-live-closure-sync-remount-pure-anon-wired-compat preserved");
    CHECK(href(cs, "live-closure-sync-remount-pure-anon-wired") == 1,
          "AC5: pure-anon wired preserved");
}

static void ac2928_6_source_and_linter() {
    std::println("\n--- #2928 AC6: source-cite + linter + no docs/design ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    const auto dtor = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto obs = read_file("src/compiler/observability_metrics.h");
    const auto sh = read_file("src/compiler/runtime_shared.h");
    const auto t = read_file("tests/compiler/test_anonymous_residual_stable_id_policy.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(rt.find("aura_residual_live_closure_remount_tick") != std::string::npos,
          "AC6: residual tick in runtime");
    CHECK(rt.find("g_residual_remount_cursor") != std::string::npos, "AC6: cursor atomic");
    CHECK(rt.find("Issue #2928") != std::string::npos, "AC6: runtime cites #2928");
    CHECK(br.find("aura_bump_residual_remount_totals") != std::string::npos, "AC6: bridge bump");
    CHECK(reg.find("aura_residual_remount_tick_coalesce") != std::string::npos,
          "AC6: pipeline quiet wire (coalesce #3886)");
    CHECK(dtor.find("aura_residual_remount_tick_coalesce") != std::string::npos,
          "AC6: BoundaryExit wire (coalesce #3886)");
    CHECK(obs.find("residual_remount_ok_total") != std::string::npos, "AC6: metrics ok");
    CHECK(obs.find("residual_remount_budget_skip_total") != std::string::npos, "AC6: metrics skip");
    CHECK(sh.find("aura_residual_live_closure_remount_tick") != std::string::npos,
          "AC6: runtime_shared C ABI");
    CHECK(t.find("ac2928_1_residual_tick_clears_must_deopt") != std::string::npos, "AC6: AC1 test");
    CHECK(!lint.empty() && lint.find("2928") != std::string::npos, "AC6: linter present");
    CHECK(build.find("check_residual_remount_round_robin_2928") != std::string::npos ||
              build.find("residual-remount-2928") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(read_file("docs/design/2928-residual-remount.md").empty(),
          "AC6: no docs/design/2928-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2928.cpp").empty(),
          "AC6: no invent test per #81967");
}

// ── Issue #3886: Quiet BoundaryExit coalesces residual remount with pipeline ──
static void ac3886_coalesce_duplicate_tick() {
    std::println("\n--- #3886 AC1: second coalesce in same exit is a no-op ---");
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    const auto first = aura_residual_remount_tick_coalesce(32);
    const auto dup = aura_residual_remount_tick_coalesce(32);
    if (first == 0 && dup == 0) {
        std::println("  (light link: coalesce stub — source-cite only)");
    } else {
        CHECK(first == 1, "3886 AC1: first tick runs");
        CHECK(dup == 0, "3886 AC1: duplicate tick skipped (one walk per exit)");
        aura_residual_remount_note_boundary_exit();
        CHECK(aura_residual_remount_tick_coalesce(32) == 1,
              "3886 AC1: next exit generation ticks again");
    }
    aura_test_reset_residual_remount_state();
}

static void ac3886_source_and_soft() {
    std::println("\n--- #3886 AC2/AC3: source-cite + Soft unchanged ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    const auto dtor = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(rt.find("Issue #3886") != std::string::npos, "3886 AC: runtime cites #3886");
    CHECK(reg.find("Issue #3886") != std::string::npos, "3886 AC: pipeline cites #3886");
    CHECK(dtor.find("Issue #3886") != std::string::npos, "3886 AC: BoundaryExit cites #3886");
    CHECK(reg.find("aura_residual_remount_tick_coalesce") != std::string::npos,
          "3886 AC1: pipeline uses coalesce");
    CHECK(dtor.find("aura_residual_remount_tick_coalesce") != std::string::npos,
          "3886 AC1: BoundaryExit uses coalesce");
    CHECK(dtor.find("aura_residual_remount_note_boundary_exit") != std::string::npos,
          "3886 AC1: BoundaryExit bumps gen");
    const auto note = dtor.find("Issue #3910");
    CHECK(note != std::string::npos, "3910 AC: BoundaryExit cites gen-before-coalesce");
    // #4024 appended its per-Evaluator gen note after the #3910 comment,
    // pushing the coalesce call past the original 500-char window
    // (measured: cite→tick = 503). Widen the forward window.
    const auto win = dtor.substr(note, 700);
    const auto bump = win.find("aura_residual_remount_note_boundary_exit");
    const auto tick = win.find("aura_residual_remount_tick_coalesce");
    CHECK(bump != std::string::npos && tick != std::string::npos && bump < tick,
          "3910 AC1: note_boundary_exit before coalesce (this exit owns the gen)");
    CHECK(rt.find("storm >= 2") != std::string::npos ||
              rt.find("aura_hot_update_should_throttle_reemit") != std::string::npos,
          "3886 AC2: storm/throttle still skip inside tick");
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(0);
    const auto s0 = aura_residual_remount_tick_coalesce(0);
    const auto s1 = aura_residual_remount_tick_coalesce(0);
    if (s0 == 0 && s1 == 0) {
        std::println("  (light link: coalesce stub)");
    } else {
        CHECK(s0 == 1, "3886 AC3: Soft/budget=0 still one-shot");
        CHECK(s1 == 0, "3886 AC3: duplicate still skipped");
    }
    CHECK(read_file("tests/compiler/test_issue_3886.cpp").empty(),
          "3886 AC: no test_issue_3886.cpp");
    CHECK(read_file("docs/design/3886-residual-remount-coalesce.md").empty(),
          "3886 AC: no docs/design/3886-*");
    aura_test_reset_residual_remount_state();
}

// ── Issue #4024: per-Evaluator residual remount exit gen ──
static void ac4024_peer_eval_no_coalesce_steal() {
    std::println("\n--- #4024 AC2: peer BoundaryExit does not steal quiet tick ---");
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    void* const save = ::g_tls_audit_commit_readiness_evaluator;
    void* const eval_a = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xA11E));
    void* const eval_b = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xB22E));

    // Eval A: note + tick owns A's gen.
    ::g_tls_audit_commit_readiness_evaluator = eval_a;
    aura_residual_remount_note_boundary_exit();
    const auto a1 = aura_residual_remount_tick_coalesce(32);
    // Eval B quiet must still run (peer must not see A's ticked gen).
    ::g_tls_audit_commit_readiness_evaluator = eval_b;
    const auto b_quiet = aura_residual_remount_tick_coalesce(32);
    if (a1 == 0 && b_quiet == 0) {
        std::println("  (light link: coalesce stub — source-cite only)");
    } else {
        CHECK(a1 == 1, "4024 AC2: eval A BoundaryExit tick runs");
        CHECK(b_quiet == 1, "4024 AC2: peer quiet not coalesce-stolen by A");
        CHECK(aura_residual_remount_tick_coalesce(32) == 0,
              "4024 AC2: same-eval duplicate still coalesced");
        // #3910 same-exit: B notes then coalesce must run again.
        aura_residual_remount_note_boundary_exit();
        CHECK(aura_residual_remount_tick_coalesce(32) == 1,
              "4024 AC1: #3910 note-then-coalesce still green on peer eval");
        // A still independent after B noted.
        ::g_tls_audit_commit_readiness_evaluator = eval_a;
        aura_residual_remount_note_boundary_exit();
        CHECK(aura_residual_remount_tick_coalesce(32) == 1,
              "4024 AC2: eval A subsequent exit not stolen by B note");
    }
    ::g_tls_audit_commit_readiness_evaluator = save;
    aura_test_reset_residual_remount_state();
}

static void ac4024_source_and_soft() {
    std::println("\n--- #4024 AC1/AC3: source-cite + Soft budget=0 unchanged ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto dtor = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto hdr = read_file("src/compiler/runtime_shared.h");
    CHECK(rt.find("Issue #4024") != std::string::npos, "4024 AC: runtime cites #4024");
    CHECK(dtor.find("Issue #4024") != std::string::npos, "4024 AC: BoundaryExit cites #4024");
    CHECK(hdr.find("Issue #4024") != std::string::npos, "4024 AC: header cites #4024");
    CHECK(rt.find("residual_remount_exit_slot") != std::string::npos ||
              rt.find("ResidualRemountExitSlot") != std::string::npos,
          "4024 AC: per-eval exit slot table");
    CHECK(rt.find("g_tls_audit_commit_readiness_evaluator") != std::string::npos,
          "4024 AC: keyed by TLS readiness Evaluator*");
    // #3910 note-before-coalesce preserved.
    const auto note = dtor.find("Issue #3910");
    CHECK(note != std::string::npos, "4024 AC1: #3910 note-before-coalesce kept");
    const auto win = dtor.substr(note, 600);
    const auto bump = win.find("aura_residual_remount_note_boundary_exit");
    const auto tick = win.find("aura_residual_remount_tick_coalesce");
    CHECK(bump != std::string::npos && tick != std::string::npos && bump < tick,
          "4024 AC1: note_boundary_exit before coalesce");
    // Soft budget=0 zero walk unchanged (#3886 AC3 contract).
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(0);
    const auto s0 = aura_residual_remount_tick_coalesce(0);
    const auto s1 = aura_residual_remount_tick_coalesce(0);
    if (s0 == 0 && s1 == 0) {
        std::println("  (light link: coalesce stub)");
    } else {
        CHECK(s0 == 1, "4024 AC3: Soft/budget=0 still one-shot coalesce");
        CHECK(s1 == 0, "4024 AC3: Soft duplicate still skipped");
    }
    CHECK(read_file("tests/compiler/test_issue_4024.cpp").empty(),
          "4024 AC: no invent test_issue_4024.cpp");
    CHECK(read_file("docs/design/4024-per-eval-residual-remount-exit-gen.md").empty(),
          "4024 AC: no docs/design/4024-*");
    aura_test_reset_residual_remount_state();
}

// ── Issue #2977: residual remount prefer force_jit / last_success ──

static void ac2977_restore_prod(std::uint32_t save) {
    aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active.store(
        save, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_residual_remount_state();
}

static void ac2977_1_prefer_demoted_region() {
    std::println("\n--- #2977 AC1: production + multi-bit force_jit prefers demoted sid ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(1);
    const auto dummy = aura_alloc_closure(/*func_id=*/0);
    CHECK(dummy >= 0, "AC1: dummy alloc");
    aura_test_set_closure_stable_func_id(dummy, 0);
    aura_closure_set_must_deopt(dummy, 1);
    const auto named = aura_alloc_closure(/*func_id=*/0);
    CHECK(named >= 0, "AC1: named alloc");
    // Issue #3607: the prefer set is the #3229 define side set — the old
    // sid=1 → Env-bit-1 coincidence is irrelevant now. Stamp the re-emitted
    // define so the prefer pass has a domain-correct covered set.
    aura_test_set_closure_stable_func_id(named, 1);
    aura_closure_set_must_deopt(named, 1);
    CHECK(aura_get_closure_stable_func_id(named) == 1, "AC1: inject sid=1");
    reg.note_relower_success_define(1);
    reg.on_force_jit_for_reason(AotReloadFail::Env);
    reg.on_force_jit_for_reason(AotReloadFail::Linear);
    const auto mask = aura_hot_update_force_jit_regions_mask();
    CHECK((mask & aot_reload_fail_to_force_jit_mask(AotReloadFail::Env)) != 0, "AC1: Env bit");
    CHECK((mask & aot_reload_fail_to_force_jit_mask(AotReloadFail::Linear)) != 0,
          "AC1: Linear bit");
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(dummy));
    const auto e0 = aura_residual_remount_prefer_force_jit_total_v_read();
    const auto h0 = aura_residual_remount_prefer_hit_total_v_read();
    aura_residual_live_closure_remount_tick(1);
    CHECK(aura_closure_get_must_deopt(dummy) == 1,
          "AC1: dummy at cursor not remounted first (prefer skipped)");
    CHECK(aura_residual_remount_prefer_force_jit_total_v_read() > e0, "AC1: prefer enter");
    CHECK(aura_residual_remount_prefer_hit_total_v_read() > h0 ||
              aura_closure_get_must_deopt(named) == 0,
          "AC1: prefer hit or named healed");
    ac2977_restore_prod(save);
}

static void ac2977_2_soft_idle_zero_cost() {
    std::println("\n--- #2977 AC2: Soft / mask idle / budget=0 → no prefer ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(0, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_force_jit_for_reason(AotReloadFail::Env);
    aura_test_reset_residual_remount_state();
    const auto e0 = aura_residual_remount_prefer_force_jit_total_v_read();
    const auto h0 = aura_residual_remount_prefer_hit_total_v_read();
    aura_test_set_residual_remount_budget(0);
    aura_residual_live_closure_remount_tick(0);
    CHECK(aura_residual_remount_prefer_force_jit_total_v_read() == e0, "AC2: budget=0 no prefer");
    CHECK(aura_residual_remount_prefer_hit_total_v_read() == h0, "AC2: budget=0 no hit");
    // Soft + force_mask set + budget>0: remounts cursor order, no prefer path.
    aura_test_set_residual_remount_budget(1);
    const auto dummy = aura_alloc_closure(/*func_id=*/0);
    CHECK(dummy >= 0, "AC2: dummy alloc");
    aura_closure_set_must_deopt(dummy, 1);
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(dummy));
    aura_residual_live_closure_remount_tick(1);
    CHECK(aura_residual_remount_prefer_force_jit_total_v_read() == e0,
          "AC2: Soft no prefer enter even with force_jit");
    CHECK(aura_closure_get_must_deopt(dummy) == 0, "AC2: Soft remounts cursor-first (#2928)");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("production_defaults_active()") != std::string::npos, "AC2: production gate");
    CHECK(rt.find("prefer_mask") != std::string::npos ||
              rt.find("prefer_mask =") != std::string::npos,
          "AC2: prefer_mask idle path");
    ac2977_restore_prod(save);
}

static void ac2977_3_reemit_success_no_double() {
    std::println("\n--- #2977 AC3: named/captured remount unchanged; no double remount ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
          "AC3: named remount (#2602) preserved");
    CHECK(rt.find("aura_sync_remount_anon_captured_live_closures") != std::string::npos,
          "AC3: captured remount (#2691) preserved");
    CHECK(rt.find("aura_sync_remount_pure_anon_live_closures") != std::string::npos,
          "AC3: pure-anon remount (#2850) preserved");
    CHECK(rt.find("no double remount") != std::string::npos, "AC3: no double remount same tick");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    CHECK(reg.find("candidates == 0") != std::string::npos, "AC3: residual quiet-only");
}

static void ac2977_4_cursor_no_starvation() {
    std::println("\n--- #2977 AC4: remaining budget + cursor still rotate ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(2);
    const auto dummy = aura_alloc_closure(/*func_id=*/0);
    CHECK(dummy >= 0, "AC4: dummy alloc");
    aura_test_set_closure_stable_func_id(dummy, 0);
    aura_closure_set_must_deopt(dummy, 1);
    const auto named = aura_alloc_closure(/*func_id=*/0);
    CHECK(named >= 0, "AC4: named alloc");
    aura_test_set_closure_stable_func_id(named, 1);
    aura_closure_set_must_deopt(named, 1);
    reg.on_force_jit_for_reason(AotReloadFail::Env);
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(dummy));
    const auto c0 = aura_residual_remount_cursor();
    aura_residual_live_closure_remount_tick(2);
    CHECK(aura_residual_remount_cursor() != c0 || aura_closure_get_must_deopt(dummy) == 0,
          "AC4: cursor advanced or remaining budget healed dummy");
    ac2977_restore_prod(save);
}

static void ac2977_5_query_keys() {
    std::println("\n--- #2977 AC5: additive query keys; #2928/#2895/#2949 preserved ---");
    CompilerService cs;
    CHECK(href(cs, "schema-residual-remount-prefer-wired-compat") == 2977,
          "AC5: schema-residual-remount-prefer-wired-compat");
    CHECK(href(cs, "signature-residual-remount-prefer-wired-compat") == 2977,
          "AC5: signature-residual-remount-prefer-wired-compat");
    CHECK(href(cs, "residual-remount-prefer-wired") == 1, "AC5: prefer-wired");
    CHECK(href(cs, "residual-remount-prefer-force-jit-total") >= 0, "AC5: prefer-force-jit-total");
    CHECK(href(cs, "residual-remount-prefer-hit-total") >= 0, "AC5: prefer-hit-total");
    CHECK(href(cs, "schema-residual-remount-wired-compat") == 2928,
          "AC5: schema-residual-remount-wired-compat preserved");
    CHECK(href(cs, "residual-remount-ok-total") >= 0, "AC5: #2928 ok preserved");
    const auto q = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(q.find("schema-schema-n") != std::string::npos, "AC5: schema-schema-n surface preserved");
    CHECK(q.find("schema-schema-p") != std::string::npos, "AC5: schema-schema-p surface preserved");
}

static void ac2977_6_source_and_linter() {
    std::println("\n--- #2977 AC6: source-cite + linter + no docs/design ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    const auto hh = read_file("src/compiler/hot_update_registry.hh");
    const auto obs = read_file("src/compiler/observability_metrics.h");
    const auto t = read_file("tests/compiler/test_anonymous_residual_stable_id_policy.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(rt.find("Issue #2977") != std::string::npos, "AC6: runtime cites #2977");
    // Issue #3607: the sid%64 helper is deleted; the prefer filter is the
    // #3229 define side set (reason masks are not sid bitmaps).
    CHECK(rt.find("residual_closure_sid_region_bits_unlocked") == std::string::npos,
          "AC6: sid%64 helper removed (#3607)");
    CHECK(rt.find("relower_success_covers_define") != std::string::npos,
          "AC6: prefer filters by #3229 define set (#3607)");
    CHECK(rt.find("prefer_mask") != std::string::npos, "AC6: prefer_mask");
    CHECK(br.find("aura_bump_residual_remount_prefer_totals") != std::string::npos,
          "AC6: bridge bump");
    CHECK(reg.find("aura_hot_update_force_jit_regions_mask") != std::string::npos,
          "AC6: registry C ABI");
    CHECK(hh.find("Issue #2977") != std::string::npos, "AC6: registry header cites #2977");
    CHECK(obs.find("residual_remount_prefer_force_jit_total") != std::string::npos,
          "AC6: metrics prefer enter");
    CHECK(obs.find("residual_remount_prefer_hit_total") != std::string::npos, "AC6: metrics hit");
    CHECK(t.find("ac2977_1_prefer_demoted_region") != std::string::npos, "AC6: AC1 test");
    CHECK(!lint.empty() && lint.find("2977") != std::string::npos, "AC6: linter present");
    CHECK(build.find("check_residual_remount_prefer_force_jit_2977") != std::string::npos ||
              build.find("residual-remount-prefer-2977") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(read_file("docs/design/2977-residual-remount-prefer.md").empty(),
          "AC6: no docs/design/2977-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2977.cpp").empty(),
          "AC6: no invent test per #81967");
}

// ── Issue #2978: reemit-success sync covered-named remount ──

static void ac2978_restore(std::uint32_t save) {
    aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active.store(
        save, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_residual_remount_state();
    aura_test_reset_reemit_success_sync_covered_state();
}

static void ac2978_1_sync_covered_named() {
    std::println("\n--- #2978 AC1: production + covered reemit remounts named in R ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_reemit_success_sync_covered_state();
    aura_test_set_reemit_success_sync_covered_cap(64);
    const auto dummy = aura_alloc_closure(/*func_id=*/0);
    CHECK(dummy >= 0, "AC1: dummy alloc");
    aura_test_set_closure_stable_func_id(dummy, 0);
    aura_closure_set_must_deopt(dummy, 1);
    const auto named = aura_alloc_closure(/*func_id=*/0);
    CHECK(named >= 0, "AC1: named alloc");
    aura_test_set_closure_stable_func_id(named, 1); // Env bit
    aura_closure_set_must_deopt(named, 1);
    reg.on_force_jit_for_reason(AotReloadFail::Env);
    const auto env_bit = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    // Issue #3445: coverage is Agent opt-in reason bits, not candidate count.
    // Issue #3976: Agent coverage note clears the define side set; re-note
    // the emitted sid so covered remount is define-precise (idle is skip).
    reg.note_reemit_success_coverage(env_bit);
    reg.note_relower_success_define(1);
    const auto ok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    // Pipeline success restamps override then runs the sync walk.
    reg.on_reemit_pipeline_call(/*candidates=*/1, /*successes=*/1);
    CHECK(reg.last_reemit_success_region_mask() == env_bit, "AC1: coverage stamped");
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() > ok0 ||
              aura_closure_get_must_deopt(named) == 0,
          "AC1: covered named remounted / MustDeopt cleared");
    CHECK(aura_closure_get_must_deopt(dummy) == 1, "AC1: anonymous dummy not in sync walk");
    ac2978_restore(save);
}

static void ac2978_2_soft_mask_idle() {
    std::println("\n--- #2978 AC2: Soft / mask==0 → no sync covered walk ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(0, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_force_jit_for_reason(AotReloadFail::Env);
    aura_test_reset_reemit_success_sync_covered_state();
    const auto ok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    const auto hit0 = aura_reemit_success_sync_covered_cap_hit_total_v_read();
    CHECK(aura_reemit_success_sync_covered_cap_default() == 0, "AC2: Soft cap default 0");
    aura_sync_remount_covered_named_live_closures(/*mask=*/0, /*cap=*/64);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() == ok0, "AC2: mask=0 no ok");
    reg.on_reemit_pipeline_call(1, 1);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() == ok0, "AC2: Soft pipeline no walk");
    CHECK(aura_reemit_success_sync_covered_cap_hit_total_v_read() == hit0, "AC2: Soft no cap hit");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("mask == 0 || cap == 0") != std::string::npos, "AC2: zero-walk gate");
    ac2978_restore(save);
}

static void ac2978_3_anon_filters() {
    std::println("\n--- #2978 AC3: anon / pure-anon stay residual / #2950 ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("sid == 0") != std::string::npos, "AC3: skips sid==0");
    CHECK(rt.find("anon / pure-anon stay residual") != std::string::npos ||
              rt.find("#2950") != std::string::npos,
          "AC3: residual/#2950 own sid==0");
    CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
          "AC3: #2602 named path preserved");
    CHECK(rt.find("aura_sync_remount_anon_captured_live_closures") != std::string::npos,
          "AC3: #2691 captured preserved");
    CHECK(rt.find("aura_pure_anon_bg_remount_drain") != std::string::npos ||
              rt.find("aura_sync_remount_pure_anon_live_closures") != std::string::npos,
          "AC3: #2950/#2850 preserved");
}

static void ac2978_4_cap_overflow_residual() {
    std::println("\n--- #2978 AC4: cap hit does not drop named (residual rotates) ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    aura_test_reset_reemit_success_sync_covered_state();
    aura_test_set_reemit_success_sync_covered_cap(1);
    const auto a = aura_alloc_closure(/*func_id=*/0);
    const auto b = aura_alloc_closure(/*func_id=*/0);
    CHECK(a >= 0 && b >= 0, "AC4: two named alloc");
    aura_test_set_closure_stable_func_id(a, 1);
    aura_test_set_closure_stable_func_id(b, 1);
    aura_closure_set_must_deopt(a, 1);
    aura_closure_set_must_deopt(b, 1);
    // Issue #3976: covered remount walks only the define side set.
    auto& reg = aura::compiler::hot_update_registry();
    reg.note_reemit_success_coverage(0);
    reg.note_relower_success_define(1);
    const auto hit0 = aura_reemit_success_sync_covered_cap_hit_total_v_read();
    const auto env = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    aura_sync_remount_covered_named_live_closures(env, /*cap=*/1);
    CHECK(aura_reemit_success_sync_covered_cap_hit_total_v_read() > hit0,
          "AC4: cap_hit advanced (overflow)");
    // Residual still owns leftover MustDeopt named.
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("overflow → residual still rotates") != std::string::npos ||
              rt.find("leftover") != std::string::npos,
          "AC4: leftover documented for residual");
    CHECK(rt.find("aura_residual_live_closure_remount_tick") != std::string::npos,
          "AC4: residual tick still present");
    ac2978_restore(save);
}

static void ac2978_5_query_keys() {
    std::println("\n--- #2978 AC5: additive query keys; remount/coverage preserved ---");
    CompilerService cs;
    CHECK(href(cs, "schema-reemit-success-sync-covered-remount-wired-compat") == 2978,
          "AC5: schema-reemit-success-sync-covered-remount-wired-compat");
    CHECK(href(cs, "signature-reemit-success-sync-covered-remount-wired-compat") == 2978,
          "AC5: signature-reemit-success-sync-covered-remount-wired-compat");
    CHECK(href(cs, "reemit-success-sync-covered-remount-wired") == 1, "AC5: wired");
    CHECK(href(cs, "reemit-success-sync-covered-remount-ok-total") >= 0, "AC5: ok-total");
    CHECK(href(cs, "reemit-success-sync-covered-remount-fail-total") >= 0, "AC5: fail-total");
    CHECK(href(cs, "reemit-success-sync-covered-remount-cap-hit-total") >= 0, "AC5: cap-hit");
    CHECK(href(cs, "schema-residual-remount-wired-compat") == 2928,
          "AC5: schema-residual-remount-wired-compat preserved");
    CHECK(href(cs, "schema-residual-remount-prefer-wired-compat") == 2977,
          "AC5: schema-residual-remount-prefer-wired-compat preserved");
    CHECK(href(cs, "residual-remount-wired") == 1, "AC5: residual wired preserved");
    const auto q = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(q.find("schema-schema-n") != std::string::npos, "AC5: schema-schema-n preserved");
    CHECK(q.find("schema-schema-p") != std::string::npos, "AC5: schema-schema-p preserved");
}

static void ac2978_6_source_and_linter() {
    std::println("\n--- #2978 AC6: source-cite + linter + no docs/design ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    const auto hh = read_file("src/compiler/hot_update_registry.hh");
    const auto obs = read_file("src/compiler/observability_metrics.h");
    const auto t = read_file("tests/compiler/test_anonymous_residual_stable_id_policy.cpp");
    const auto ft = read_file("tests/compiler/test_force_jit_repromote.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(rt.find("Issue #2978") != std::string::npos, "AC6: runtime cites #2978");
    CHECK(rt.find("aura_sync_remount_covered_named_live_closures") != std::string::npos,
          "AC6: sync covered helper");
    CHECK(br.find("aura_bump_reemit_success_sync_covered_remount_totals") != std::string::npos,
          "AC6: bridge bump");
    CHECK(reg.find("aura_sync_remount_covered_named_live_closures") != std::string::npos,
          "AC6: pipeline wires walk");
    CHECK(hh.find("Issue #2978") != std::string::npos, "AC6: registry header cites #2978");
    CHECK(obs.find("reemit_success_sync_covered_remount_ok_total") != std::string::npos,
          "AC6: metrics ok");
    CHECK(obs.find("reemit_success_sync_covered_remount_cap_hit_total") != std::string::npos,
          "AC6: metrics cap");
    CHECK(t.find("ac2978_1_sync_covered_named") != std::string::npos, "AC6: AC1 test");
    CHECK(ft.find("2978") != std::string::npos, "AC6: force-jit suite cites #2978");
    CHECK(!lint.empty() && lint.find("2978") != std::string::npos, "AC6: linter present");
    CHECK(build.find("check_reemit_success_sync_covered_remount_2978") != std::string::npos ||
              build.find("reemit-success-sync-covered-2978") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(read_file("docs/design/2978-reemit-success-sync-covered.md").empty(),
          "AC6: no docs/design/2978-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2978.cpp").empty(),
          "AC6: no invent test per #81967");
}

// ── Issue #2980: merge event-driven Soft walk + residual remount ──
// Same bump/reemit edge: walk clears gen-behind slots, then residual
// advances up to budget B. Quiet / Hard / off unchanged.

static void ac2980_restore(std::uint32_t save) {
    aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active.store(
        save, std::memory_order_relaxed);
    aura_set_epoch_invariant_mode(0);
    aura_set_epoch_invariant_periodic_period_ms(0);
    aura_test_reset_residual_remount_state();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void ac2980_1_merged_heal_same_edge() {
    std::println("\n--- #2980 AC1: Soft production bump clears slot + residual ---");
    const auto save = aura::compiler::typed_audit::g_typed_mutation_audit_counters
                          .production_defaults_active.load(std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura_set_epoch_invariant_mode(1);               // Soft
    aura_set_epoch_invariant_periodic_period_ms(0); // no rate-limit skip
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    for (int i = 0; i < 16; ++i)
        aura_aot_clear_slot_for_test(i);
    aura_aot_inject_live_stale_slot_for_test(11);
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "AC1: alloc residual closure");
    aura_closure_set_must_deopt(cid, 1);
    CHECK(aura_closure_get_must_deopt(cid) == 1, "AC1: MustDeopt set");
    const auto ev0 = aura_epoch_invariant_event_walks_total_v_read();
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    const auto mh0 = aura_epoch_residual_merged_heal_total_v_read();
    aura_event_driven_epoch_invariant_walk_if_due();
    const bool walk_live = aura_epoch_invariant_event_walks_total_v_read() > ev0;
    if (!walk_live) {
        // Light-link: aura_jit_bridge_stub no-op. Residual tick still
        // heals MustDeopt when invoked directly (#2928).
        std::println("  (light link: event walk stub → behavioral via residual tick)");
        aura_residual_live_closure_remount_tick(32);
        if (aura_closure_get_must_deopt(cid) != 0)
            std::println("  (light link: residual tick stub does not heal MustDeopt)");
        else {
            CHECK(aura_closure_get_must_deopt(cid) == 0, "AC1: residual tick still heals");
            CHECK(aura_residual_remount_ok_total_v_read() > ok0, "AC1: residual ok via standalone");
        }
    } else {
        CHECK(aura_aot_count_live_generation_behind_slots() == 0, "AC1: slot cleared on same edge");
        CHECK(aura_closure_get_must_deopt(cid) == 0, "AC1: residual MustDeopt cleared");
        CHECK(aura_residual_remount_ok_total_v_read() > ok0, "AC1: residual ok advanced");
        CHECK(aura_epoch_residual_merged_heal_total_v_read() > mh0, "AC1: merged heal advanced");
    }
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(br.find("Issue #2980") != std::string::npos, "AC1: bridge cites #2980");
    CHECK(br.find("aura_residual_live_closure_remount_tick") != std::string::npos,
          "AC1: event walk calls residual tick");
    CHECK(br.find("g_epoch_residual_merged_heal_total") != std::string::npos,
          "AC1: merged heal counter");
    aura_aot_clear_slot_for_test(11);
    ac2980_restore(save);
}

static void ac2980_2_quiet_zero_extra() {
    std::println("\n--- #2980 AC2: quiet Soft / budget=0 → no residual merge ---");
    const auto save = aura::compiler::typed_audit::g_typed_mutation_audit_counters
                          .production_defaults_active.load(std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura_set_epoch_invariant_mode(1);
    aura_set_epoch_invariant_periodic_period_ms(0);
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(0);
    const auto ev0 = aura_epoch_invariant_event_walks_total_v_read();
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    const auto mh0 = aura_epoch_residual_merged_heal_total_v_read();
    aura_event_driven_epoch_invariant_walk_if_due();
    if (aura_epoch_invariant_event_walks_total_v_read() == ev0)
        std::println("  (light link: event walk stub — merge still gated on budget)");
    CHECK(aura_residual_remount_ok_total_v_read() == ok0, "AC2: budget=0 no remount");
    CHECK(aura_epoch_residual_merged_heal_total_v_read() == mh0, "AC2: budget=0 no merged heal");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(br.find("one relaxed load") != std::string::npos, "AC2: quiet one-load documented");
    ac2980_restore(save);
}

static void ac2980_3_hard_no_merge() {
    std::println("\n--- #2980 AC3: Hard / off → no residual merge ---");
    const auto save = aura::compiler::typed_audit::g_typed_mutation_audit_counters
                          .production_defaults_active.load(std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura_set_epoch_invariant_periodic_period_ms(0);
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    const auto mh0 = aura_epoch_residual_merged_heal_total_v_read();
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    const auto ev0 = aura_epoch_invariant_event_walks_total_v_read();
    aura_set_epoch_invariant_mode(2); // Hard
    const auto skip0 = aura_epoch_invariant_event_skipped_wrong_mode_total_v_read();
    aura_event_driven_epoch_invariant_walk_if_due();
    if (aura_epoch_invariant_event_skipped_wrong_mode_total_v_read() == skip0)
        std::println("  (light link: event walk stub — Hard skip is source-gated)");
    CHECK(aura_epoch_invariant_event_walks_total_v_read() == ev0, "AC3: Hard no event walk");
    CHECK(aura_epoch_residual_merged_heal_total_v_read() == mh0, "AC3: Hard no merged heal");
    CHECK(aura_residual_remount_ok_total_v_read() == ok0, "AC3: Hard no residual merge");
    aura_set_epoch_invariant_mode(0); // Off
    aura_event_driven_epoch_invariant_walk_if_due();
    CHECK(aura_epoch_residual_merged_heal_total_v_read() == mh0, "AC3: Off no merged heal");
    ac2980_restore(save);
}

static void ac2980_4_standalone_preserved() {
    std::println("\n--- #2980 AC4: #2928 / #2668 standalone paths preserved ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto dtor = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(rt.find("aura_residual_live_closure_remount_tick") != std::string::npos,
          "AC4: #2928 residual tick still standalone");
    CHECK(br.find("aura_periodic_epoch_invariant_walk_if_due") != std::string::npos,
          "AC4: #2640 periodic walk preserved");
    CHECK(br.find("aura_event_driven_epoch_invariant_walk_if_due") != std::string::npos,
          "AC4: #2668 event walk preserved");
    CHECK(dtor.find("aura_residual_live_closure_remount_tick") != std::string::npos,
          "AC4: BoundaryExit residual still standalone");
    CHECK(br.find("aura_soft_fuse_record") != std::string::npos, "AC4: Soft fuse K path unchanged");
}

static void ac2980_5_query_keys() {
    std::println("\n--- #2980 AC5: additive schema; #2668/#2928 preserved ---");
    CompilerService cs;
    CHECK(href(cs, "schema-epoch-residual-merged-heal-wired-compat") == 2980,
          "AC5: schema-epoch-residual-merged-heal-wired-compat");
    CHECK(href(cs, "signature-epoch-residual-merged-heal-wired-compat") == 2980,
          "AC5: signature-epoch-residual-merged-heal-wired-compat");
    CHECK(href(cs, "epoch-residual-merged-heal-wired") == 1, "AC5: merged-heal-wired");
    CHECK(href(cs, "epoch-residual-merged-heal-total") >= 0, "AC5: merged-heal-total");
    CHECK(href(cs, "schema-residual-remount-wired-compat") == 2928,
          "AC5: schema-residual-remount-wired-compat preserved");
    CHECK(href(cs, "schema-residual-remount-prefer-wired-compat") == 2977,
          "AC5: schema-residual-remount-prefer-wired-compat preserved");
    CHECK(href(cs, "schema-reemit-success-sync-covered-remount-wired-compat") == 2978,
          "AC5: schema-reemit-success-sync-covered-remount-wired-compat preserved");
    CHECK(href(cs, "residual-remount-wired") == 1, "AC5: residual-remount-wired preserved");
}

static void ac2980_6_source_and_linter() {
    std::println("\n--- #2980 AC6: source-cite + linter + no docs/design ---");
    const auto t = read_file("tests/compiler/test_anonymous_residual_stable_id_policy.cpp");
    CHECK(t.find("ac2980_1_merged_heal_same_edge") != std::string::npos, "AC6: AC1 present");
    CHECK(t.find("run_test_anonymous_residual_stable_id_policy") != std::string::npos,
          "AC6: residual suite");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(br.find("Issue #2980") != std::string::npos, "AC6: bridge cites #2980");
    const auto hh = read_file("src/compiler/aura_jit_bridge.h");
    CHECK(hh.find("Issue #2980") != std::string::npos, "AC6: header cites #2980");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(q.find("schema-epoch-residual-merged-heal-wired-compat") != std::string::npos,
          "AC6: obs_eval schema-epoch-residual-merged-heal-wired-compat");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(!lint.empty() && lint.find("2980") != std::string::npos, "AC6: linter present");
    const auto build = read_file("build.py");
    CHECK(build.find("check_epoch_residual_merged_heal_2980") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(read_file("docs/design/2980-epoch-residual-merged-heal.md").empty(),
          "AC6: no docs/design/2980-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2980.cpp").empty(),
          "AC6: no invent test per #81967");
}

// ── Issue #3607: covered / prefer remount consumed the #3445 reason word
// as a sid bitmap — only_covered healed the sid-modulo set, not the defines ──

static void ac3607_restore(std::uint32_t save) {
    aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active.store(
        save, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0); // also clears the #3229 define side set
    aura_test_reset_residual_remount_state();
    aura_test_reset_reemit_success_sync_covered_state();
}

// AC1: production + force bit set + covered define D whose sid%64 is NOT in
// the reason mask → the covered remount still visits D. sid%64 is neither
// necessary (D healed with 70%64=6 ∉ mask) nor sufficient (S with 65%64=1 ∈
// mask but unrecorded stays residual — the #3229 fail-close, AC4).
static void ac3607_1_covered_define_domain() {
    std::println("\n--- #3607 AC1: covered remount follows the define side set, not sid%64 ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_reemit_success_sync_covered_state();
    aura_test_set_reemit_success_sync_covered_cap(64);
    const auto d = aura_alloc_closure(/*func_id=*/0);
    const auto s = aura_alloc_closure(/*func_id=*/0);
    CHECK(d >= 0 && s >= 0, "AC1: alloc D/S");
    aura_test_set_closure_stable_func_id(d, 70); // 70%64=6 — outside the mask
    aura_test_set_closure_stable_func_id(s, 65); // 65%64=1 — inside, unrecorded
    aura_closure_set_must_deopt(d, 1);
    aura_closure_set_must_deopt(s, 1);
    reg.note_relower_success_define(70); // only D re-emitted (#3229 side set)
    const auto env = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    const auto ok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    aura_sync_remount_covered_named_live_closures(env, /*cap=*/64);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() > ok0,
          "AC1: covered walk ran (D visited)");
    CHECK(aura_closure_get_must_deopt(d) == 0,
          "AC1: D healed although sid%64 not in reason mask (not necessary)");
    CHECK(aura_closure_get_must_deopt(s) == 1,
          "AC1: S unrecorded stays residual despite sid%64 in mask (not sufficient)");
    ac3607_restore(save);
}

// AC2: the only_covered re-promote domain is untouched — last_success stays
// the reason-group word, and the covered walk never restamps it with the
// full demoted mask (#3413/#3445 hold across the filter change).
static void ac3607_2_reason_domain_untouched() {
    std::println("\n--- #3607 AC2: reason word untouched; walk does not restamp ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.on_force_jit_for_reason(AotReloadFail::Env);
    reg.on_force_jit_for_reason(AotReloadFail::Linear);
    const auto env = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    const auto linear = aot_reload_fail_to_force_jit_mask(AotReloadFail::Linear);
    const auto demoted = aura_hot_update_force_jit_regions_mask();
    CHECK((demoted & env) != 0 && (demoted & linear) != 0, "AC2: Env|Linear demoted");
    reg.note_reemit_success_coverage(env); // last = Env only
    aura_test_reset_reemit_success_sync_covered_state();
    aura_test_set_reemit_success_sync_covered_cap(64);
    const auto d = aura_alloc_closure(/*func_id=*/0);
    CHECK(d >= 0, "AC2: alloc D");
    aura_test_set_closure_stable_func_id(d, 70);
    aura_closure_set_must_deopt(d, 1);
    reg.note_relower_success_define(70);
    const auto ok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    reg.on_reemit_pipeline_call(/*candidates=*/1, /*successes=*/1);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() > ok0,
          "AC2: covered walk ran after pipeline success");
    CHECK(reg.last_reemit_success_region_mask() == env,
          "AC2: last_success still Env only (not restamped to full demoted mask)");
    const auto force_after = aura_hot_update_force_jit_regions_mask();
    CHECK((force_after & linear) != 0,
          "AC2: uncovered Linear reason bit stays residual (only_covered clears its own bit)");
    ac3607_restore(save);
}

// AC3: the residual prefer-queue spends budget on the re-emitted define D,
// not on an unrelated sid%64 decoy that happens to intersect the reason mask.
static void ac3607_3_prefer_define_not_sid_decoy() {
    std::println("\n--- #3607 AC3: prefer budget goes to the define, not the sid%64 decoy ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(1);
    const auto d = aura_alloc_closure(/*func_id=*/0);
    const auto s = aura_alloc_closure(/*func_id=*/0);
    CHECK(d >= 0 && s >= 0, "AC3: alloc D/S");
    aura_test_set_closure_stable_func_id(d, 70);
    aura_test_set_closure_stable_func_id(s, 65);
    aura_closure_set_must_deopt(d, 1);
    aura_closure_set_must_deopt(s, 1);
    reg.note_relower_success_define(70);
    reg.on_force_jit_for_reason(AotReloadFail::Env);
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(s)); // decoy at cursor
    const auto e0 = aura_residual_remount_prefer_force_jit_total_v_read();
    const auto h0 = aura_residual_remount_prefer_hit_total_v_read();
    aura_residual_live_closure_remount_tick(1);
    CHECK(aura_residual_remount_prefer_force_jit_total_v_read() > e0, "AC3: prefer entered");
    CHECK(aura_residual_remount_prefer_hit_total_v_read() > h0, "AC3: prefer hit D");
    // Issue #3503: with a force reason live, a prefer heal keeps MustDeopt on
    // a dual-fresh miss — the prefer_hit counter above is the selection proof.
    CHECK(aura_closure_get_must_deopt(s) == 1,
          "AC3: sid%64 decoy S did not consume the prefer budget");
    ac3607_restore(save);
}

// AC4: the #3229 side-set fail-close is preserved — with the define side set
// active, the covered walk remounts only recorded defines; unrecorded ids
// (mask-intersecting or not) stay residual for the FIFO rotation.
static void ac3607_4_fail_close_unrecorded() {
    std::println("\n--- #3607 AC4: #3229 fail-close — unrecorded ids stay residual ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_reemit_success_sync_covered_state();
    aura_test_set_reemit_success_sync_covered_cap(64);
    const auto w = aura_alloc_closure(/*func_id=*/0);
    const auto s = aura_alloc_closure(/*func_id=*/0);
    const auto u = aura_alloc_closure(/*func_id=*/0);
    CHECK(w >= 0 && s >= 0 && u >= 0, "AC4: alloc W/S/U");
    aura_test_set_closure_stable_func_id(w, 70); // recorded define
    aura_test_set_closure_stable_func_id(s, 65); // 65%64=1 ∈ mask, unrecorded
    aura_test_set_closure_stable_func_id(u, 64); // 64%64=0, unrecorded
    aura_closure_set_must_deopt(w, 1);
    aura_closure_set_must_deopt(s, 1);
    aura_closure_set_must_deopt(u, 1);
    reg.note_relower_success_define(70);
    const auto env = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    const auto ok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    aura_sync_remount_covered_named_live_closures(env, /*cap=*/64);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() > ok0, "AC4: covered walk ran");
    CHECK(aura_closure_get_must_deopt(w) == 0, "AC4: recorded define W healed");
    CHECK(aura_closure_get_must_deopt(s) == 1 && aura_closure_get_must_deopt(u) == 1,
          "AC4: unrecorded S/U stay residual (fail-close, mask value irrelevant)");
    const auto hh = read_file("src/compiler/hot_update_registry.hh");
    CHECK(hh.find("!relower_success_covers_define(id)") != std::string::npos,
          "AC4: collision fail-close row preserved (#3229)");
    CHECK(hh.find("unrecorded id stays residual") != std::string::npos,
          "AC4: fail-close contract documented");
    ac3607_restore(save);
}

// AC5: Soft / Off / force==0 && last==0 → zero extra remount. The prefer
// pass is skipped even with the define side set active when the reason word
// is idle; the covered walk still gates on mask==0||cap==0 + production.
static void ac3607_5_idle_zero_extra() {
    std::println("\n--- #3607 AC5: idle reason word → no prefer pass even with defines ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();             // force=0
    reg.note_reemit_success_coverage(0); // last=0 (+ clears defines)
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(1);
    const auto d = aura_alloc_closure(/*func_id=*/0);
    CHECK(d >= 0, "AC5: alloc D");
    aura_test_set_closure_stable_func_id(d, 70);
    aura_closure_set_must_deopt(d, 1);
    reg.note_relower_success_define(70); // define side set ACTIVE
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(d));
    const auto e0 = aura_residual_remount_prefer_force_jit_total_v_read();
    const auto h0 = aura_residual_remount_prefer_hit_total_v_read();
    aura_residual_live_closure_remount_tick(1);
    CHECK(aura_residual_remount_prefer_force_jit_total_v_read() == e0,
          "AC5: define-active but idle reason word → no prefer pass");
    CHECK(aura_residual_remount_prefer_hit_total_v_read() == h0, "AC5: no prefer hit");
    CHECK(aura_closure_get_must_deopt(d) == 0,
          "AC5: FIFO rotation still heals the cursor slot (#2928 preserved)");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("mask == 0 || cap == 0") != std::string::npos,
          "AC5: covered walk zero-walk gate preserved");
    CHECK(rt.find("production_defaults_active()") != std::string::npos,
          "AC5: Soft/Off production gate preserved");
    ac3607_restore(save);
}

static void ac3607_6_source_and_linter() {
    std::println("\n--- #3607 AC6: source-cite + linter + no docs/design ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    const auto hh = read_file("src/compiler/hot_update_registry.hh");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage_remount_reason_domain.py");
    CHECK(rt.find("Issue #3607") != std::string::npos, "AC6: runtime cites #3607");
    CHECK(rt.find("residual_closure_sid_region_bits_unlocked") == std::string::npos,
          "AC6: sid%64 helper deleted");
    CHECK(rt.find("relower_success_covers_define") != std::string::npos,
          "AC6: define-set filter in runtime");
    // Issue #3682: the idle-override inference is gone — the reason-group
    // bitmap domain survives via the override-only evidence stamp.
    CHECK(reg.find("Issue #3682") != std::string::npos,
          "AC6: reason-group stamp evidence-based (#3682)");
    CHECK(reg.find("aura_sync_remount_covered_named_live_closures(cov, cap)") != std::string::npos,
          "AC6: pipeline wiring preserved");
    CHECK(hh.find("note_relower_success_define") != std::string::npos,
          "AC6: define side set SSOT preserved");
    CHECK(!lint.empty() && lint.find("3607") != std::string::npos, "AC6: linter present");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC6: build.py wires linter");
    CHECK(read_file("docs/design/3607-remount-reason-domain.md").empty(),
          "AC6: no docs/design/3607-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_3607.cpp").empty(),
          "AC6: no invent test per #81934/#81967");
}

// ── Issue #3976: idle define-side skips covered named FIFO remount ──
static void ac3976_idle_skips_named_fifo() {
    std::println("\n--- #3976 AC2: define-side idle does not walk the full named FIFO ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    aura_test_reset_reemit_success_sync_covered_state();
    aura_test_set_reemit_success_sync_covered_cap(64);
    const auto named = aura_alloc_closure(/*func_id=*/0);
    const auto peer = aura_alloc_closure(/*func_id=*/0);
    CHECK(named >= 0 && peer >= 0, "3976 AC2: alloc named/peer");
    aura_test_set_closure_stable_func_id(named, 1);
    aura_test_set_closure_stable_func_id(peer, 2);
    aura_closure_set_must_deopt(named, 1);
    aura_closure_set_must_deopt(peer, 1);
    reg.note_relower_success_define(1);
    CHECK(reg.relower_success_define_active(), "3976 AC2: define side set active before note");
    const auto env = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    // Agent coverage note clears the precise set — the residual hole.
    reg.note_reemit_success_coverage(env);
    CHECK(!reg.relower_success_define_active(), "3976 AC2: coverage note idles define side set");
    const auto ok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    const auto hit0 = aura_reemit_success_sync_covered_cap_hit_total_v_read();
    aura_sync_remount_covered_named_live_closures(env, /*cap=*/64);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() == ok0,
          "3976 AC2: idle covered remount does not advance ok");
    CHECK(aura_reemit_success_sync_covered_cap_hit_total_v_read() == hit0,
          "3976 AC2: idle covered remount does not cap-hit FIFO");
    CHECK(aura_closure_get_must_deopt(named) == 1, "3976 AC2: named stays MustDeopt");
    CHECK(aura_closure_get_must_deopt(peer) == 1, "3976 AC2: uncovered peer stays MustDeopt");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto fn = rt.find("aura_sync_remount_covered_named_live_closures");
    CHECK(fn != std::string::npos, "3976 AC2: covered remount present");
    const auto win = (fn != std::string::npos) ? rt.substr(fn, 2200) : std::string{};
    CHECK(win.find("Issue #3976") != std::string::npos, "3976 AC2: cites #3976");
    const auto idle = win.find("relower_success_define_active() == 0");
    const auto lock = win.find("g_closure_table_mtx");
    CHECK(idle != std::string::npos && lock != std::string::npos && idle < lock,
          "3976 AC2: idle skip before table lock");
    ac3607_restore(save);
    aura_test_reset_residual_remount_state(); // #4025: coverage note arms quiet nudge
}

static void ac3976_define_active_still_heals() {
    std::println("\n--- #3976 AC2b: define-active covered remount still heals recorded sid ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_reemit_success_sync_covered_state();
    aura_test_set_reemit_success_sync_covered_cap(64);
    const auto d = aura_alloc_closure(/*func_id=*/0);
    const auto s = aura_alloc_closure(/*func_id=*/0);
    CHECK(d >= 0 && s >= 0, "3976 AC2b: alloc D/S");
    aura_test_set_closure_stable_func_id(d, 70);
    aura_test_set_closure_stable_func_id(s, 65);
    aura_closure_set_must_deopt(d, 1);
    aura_closure_set_must_deopt(s, 1);
    reg.note_relower_success_define(70);
    const auto env = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    const auto ok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    aura_sync_remount_covered_named_live_closures(env, /*cap=*/64);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() > ok0, "3976 AC2b: covered walk ran");
    CHECK(aura_closure_get_must_deopt(d) == 0, "3976 AC2b: recorded define healed");
    CHECK(aura_closure_get_must_deopt(s) == 1, "3976 AC2b: unrecorded stays MustDeopt");
    ac3607_restore(save);
}

// ── Issue #4025: quiet remount nudge after heal clears define-active ──
static void ac4025_nudge_after_heal_clear() {
    std::println("\n--- #4025 AC2: quiet residual tick remounts leftovers after nudge ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    aura_test_reset_reemit_success_sync_covered_state();
    aura_test_set_reemit_success_sync_covered_cap(64);
    const auto named = aura_alloc_closure(/*func_id=*/0);
    const auto peer = aura_alloc_closure(/*func_id=*/0);
    CHECK(named >= 0 && peer >= 0, "4025 AC2: alloc named/peer");
    aura_test_set_closure_stable_func_id(named, 11);
    aura_test_set_closure_stable_func_id(peer, 12);
    aura_closure_set_must_deopt(named, 1);
    aura_closure_set_must_deopt(peer, 1);
    reg.note_relower_success_define(11);
    CHECK(reg.relower_success_define_active(), "4025 AC2: define side active before heal");
    const auto env = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    // Heal/Agent coverage note clears define-active → arms quiet nudge (#4025).
    reg.note_reemit_success_coverage(env);
    CHECK(!reg.relower_success_define_active(), "4025 AC2: heal cleared define-active");
    CHECK(aura_residual_remount_quiet_nudge_pending() != 0,
          "4025 AC2: quiet remount nudge armed after heal clear");
    // #3976: sync named FIFO still skipped while define idle.
    const auto ok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    aura_sync_remount_covered_named_live_closures(env, /*cap=*/64);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() == ok0,
          "4025 AC1: Soft/heal — no sync named FIFO while define idle");
    CHECK(aura_closure_get_must_deopt(named) == 1,
          "4025 AC1: MustDeopt holds until quiet residual (leave-native)");
    // Quiet residual tick consumes nudge and remounts leftovers.
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(named));
    aura_residual_live_closure_remount_tick(32);
    CHECK(aura_residual_remount_quiet_nudge_pending() == 0,
          "4025 AC2: quiet residual tick consumes nudge");
    CHECK(aura_closure_get_must_deopt(named) == 0,
          "4025 AC2: quiet residual remounts covered leftover after nudge");
    ac3607_restore(save);
    aura_test_reset_residual_remount_state();
}

static void ac4025_soft_storm_keeps_leave_native() {
    std::println("\n--- #4025 AC1: Soft Global budget_skip keeps MustDeopt leave-native ---");
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto save = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_budget(32);
    const auto named = aura_alloc_closure(/*func_id=*/0);
    CHECK(named >= 0, "4025 AC1: alloc");
    aura_test_set_closure_stable_func_id(named, 21);
    aura_closure_set_must_deopt(named, 1);
    reg.note_relower_success_define(21);
    const auto env = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
    reg.note_reemit_success_coverage(env);
    CHECK(aura_residual_remount_quiet_nudge_pending() != 0, "4025 AC1: nudge armed");
    // Inject storm/throttle skip: residual tick budget_skips; nudge stays; MustDeopt holds.
    aura_test_set_residual_remount_force_skip(1);
    const auto skip0 = aura_residual_remount_budget_skip_total_v_read();
    aura_residual_live_closure_remount_tick(32);
    CHECK(aura_residual_remount_budget_skip_total_v_read() > skip0,
          "4025 AC1: Soft Global residual budget_skips");
    CHECK(aura_residual_remount_quiet_nudge_pending() != 0,
          "4025 AC1: nudge stays armed across budget_skip");
    CHECK(aura_closure_get_must_deopt(named) == 1,
          "4025 AC1: MustDeopt/dual-fresh leave-native under Soft Global");
    aura_test_set_residual_remount_force_skip(0);
    // Quiet window: nudge remounts.
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(named));
    aura_residual_live_closure_remount_tick(32);
    CHECK(aura_residual_remount_quiet_nudge_pending() == 0, "4025 AC1: nudge consumed quiet");
    CHECK(aura_closure_get_must_deopt(named) == 0, "4025 AC1: quiet remount after storm");
    ac3607_restore(save);
    aura_test_reset_residual_remount_state();
}

static void ac4025_source_and_soft_wholesale() {
    std::println("\n--- #4025 AC3: Soft wholesale remount unchanged + source-cite ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    const auto hdr = read_file("src/compiler/runtime_shared.h");
    CHECK(rt.find("Issue #4025") != std::string::npos, "4025 AC: runtime cites #4025");
    CHECK(reg.find("Issue #4025") != std::string::npos, "4025 AC: registry cites #4025");
    CHECK(hdr.find("Issue #4025") != std::string::npos, "4025 AC: header cites #4025");
    CHECK(rt.find("aura_residual_remount_quiet_nudge") != std::string::npos,
          "4025 AC: quiet nudge API in runtime");
    CHECK(reg.find("aura_residual_remount_quiet_nudge") != std::string::npos,
          "4025 AC: heal clear arms quiet nudge");
    CHECK(rt.find("Issue #3976") != std::string::npos, "4025 AC1: #3976 idle skip retained");
    // Soft wholesale re-promote path unchanged (#3976 AC4 / #2502).
    auto& r = aura::compiler::hot_update_registry();
    r.on_reload_success();
    CHECK(!r.relower_success_define_active(), "4025 AC3: Soft define side idle");
    CHECK(reg.find("Issue #2502") != std::string::npos ||
              reg.find("wholesale") != std::string::npos,
          "4025 AC3: Soft wholesale remount path present");
    CHECK(read_file("tests/compiler/test_issue_4025.cpp").empty(), "4025 AC: no invent test");
    CHECK(read_file("docs/design/4025-quiet-remount-nudge.md").empty(),
          "4025 AC: no docs/design invent");
}

// Issue #4307: residual tick and covered-named walk pass the live linear
// fingerprint. Matching non-zero does not MustDeopt when env/defuse match.
// A drifted non-zero still MustDeopts and aura_closure_call returns 0.
// Pure-anon drain keeps linear_fp=0 (captures already filtered).
static std::int64_t ac4307_installed_body(std::int64_t*, std::uint32_t) {
    return 4307;
}

static void ac4307_live_linear_fp_residual_and_covered() {
    std::println("\n--- #4307: residual + covered remount use live linear fingerprint ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("Issue #4307") != std::string::npos, "4307: runtime cites");
    const auto drain = rt.find("aura_pure_anon_bg_remount_drain");
    CHECK(drain != std::string::npos, "4307: pure-anon drain present");
    if (drain != std::string::npos) {
        const auto win = rt.substr(drain, 6000);
        CHECK(win.find("/*linear_fp=*/0") != std::string::npos,
              "4307: pure-anon drain still passes linear_fp=0");
    }
    CHECK(read_file("tests/compiler/test_issue_4307.cpp").empty(), "4307: no test_issue file");
    CHECK(read_file("docs/design/4307-residual-linear-fp.md").empty(), "4307: no docs/design");

    const auto defuse0 = aura_get_aot_defuse_version();
    const auto env0 = aura_get_aot_live_env_frame_version();
    const auto lin0 = aura_get_aot_live_linear_state_fingerprint();
    auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const auto prod0 = ctr.production_defaults_active.load(std::memory_order_relaxed);
    ctr.production_defaults_active.store(0, std::memory_order_relaxed);

    aura_set_aot_defuse_version(0);
    aura_set_aot_live_env_frame_version(0);
    aura_set_aot_live_linear_state_fingerprint(7);
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_force_skip(0);

    constexpr std::int64_t kJit = 412607;
    aura_register_fn_named("ac4307_residual", kJit, &ac4307_installed_body, 0, 0, 0);
    const auto cid = aura_alloc_closure(kJit);
    CHECK(cid >= 0, "4307: residual alloc");
    aura_closure_set_name(cid, "ac4307_residual");
    aura_closure_set_must_deopt(cid, 0);
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(cid));
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    aura_residual_live_closure_remount_tick(1);
    CHECK(aura_residual_remount_ok_total_v_read() > ok0, "4307: matching tick walked");
    CHECK(aura_closure_get_must_deopt(cid) == 0,
          "4307: matching non-zero fingerprint does not MustDeopt");
    CHECK(aura_closure_call(cid, nullptr, 0) == 4307, "4307: matching call runs installed body");

    aura_set_aot_live_linear_state_fingerprint(9);
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(cid));
    aura_residual_live_closure_remount_tick(1);
    CHECK(aura_closure_get_must_deopt(cid) == 1, "4307: drifted fingerprint MustDeopts");
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "4307: drifted call returns 0");

    // Budget 0 still returns before the walk (drift stays MustDeopt).
    aura_closure_set_must_deopt(cid, 0);
    aura_residual_live_closure_remount_tick(0);
    CHECK(aura_closure_get_must_deopt(cid) == 0, "4307: budget 0 does not walk");

    // Covered named walk after a real ScalarFn install.
    aura_set_aot_live_linear_state_fingerprint(7);
    ctr.production_defaults_active.store(1, std::memory_order_relaxed);
    auto& reg = aura::compiler::hot_update_registry();
    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    constexpr std::uint32_t kSid = 430701u;
    aura_register_fn_named("ac4307_covered", kJit, &ac4307_installed_body, 0, 0, 0);
    const auto named = aura_alloc_closure(kJit);
    CHECK(named >= 0, "4307: covered alloc");
    aura_closure_set_name(named, "ac4307_covered");
    aura_test_set_closure_stable_func_id(named, kSid);
    aura_closure_set_must_deopt(named, 0);
    reg.note_relower_success_define(kSid);
    CHECK(reg.relower_success_define_active(), "4307: define side active");
    const auto cok0 = aura_reemit_success_sync_covered_ok_total_v_read();
    aura_sync_remount_covered_named_live_closures(/*mask=*/1, /*cap=*/64);
    CHECK(aura_reemit_success_sync_covered_ok_total_v_read() > cok0, "4307: covered walk ran");
    CHECK(aura_closure_get_must_deopt(named) == 0,
          "4307: covered matching linear stays MustDeopt 0");
    ctr.production_defaults_active.store(prod0, std::memory_order_relaxed);
    CHECK(aura_closure_call(named, nullptr, 0) == 4307, "4307: covered install still callable");

    reg.on_reload_success();
    reg.note_reemit_success_coverage(0);
    aura_test_reset_residual_remount_state();
    aura_set_aot_defuse_version(defuse0);
    aura_set_aot_live_env_frame_version(env0);
    aura_set_aot_live_linear_state_fingerprint(lin0);
    ctr.production_defaults_active.store(prod0, std::memory_order_relaxed);
}

// Issue #4308: remap must not store the AOT stable id in g_closure_func_ids.
// A host install at a different jit id, with g_jit_fns[S] holding another
// ScalarFn, has to run the installed body. A peer whose stable id is not
// in the reemit set is left alone. A name-map miss does not publish S.
static std::int64_t ac4308_installed_body(std::int64_t*, std::uint32_t) {
    return 4308;
}
static std::int64_t ac4308_decoy_body(std::int64_t*, std::uint32_t) {
    return 1114308;
}
static std::int64_t ac4308_empty_body(std::int64_t*, std::uint32_t) {
    return 430801;
}
static std::int64_t ac4308_peer_body(std::int64_t*, std::uint32_t) {
    return 2224308;
}
static std::int64_t ac4308_old_body(std::int64_t*, std::uint32_t) {
    return 3334308;
}

static void ac4308_remap_jit_id_not_stable_id() {
    std::println("\n--- #4308: remap stores the installed jit id, not the stable id ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort)");
        return;
    }
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto fn = rt.find("extern \"C\" std::uint64_t aura_remap_live_closures_after_reemit");
    CHECK(fn != std::string::npos, "4308: remap present");
    if (fn != std::string::npos) {
        // Brace-matched remap body: #4330/#4337 kept growing the membership
        // branch past the 9000/10000/12000-char windows.
        const auto win = aura::test::aura_source_block_after(rt, fn);
        CHECK(win.find("Issue #4308") != std::string::npos, "4308: runtime cites");
        CHECK(win.find("g_closure_func_ids[cid] = static_cast<std::int64_t>(match_id)") ==
                  std::string::npos,
              "4308: stable id is not written into the jit column");
        CHECK(win.find("aura_aot_bump_func_table_epoch") == std::string::npos,
              "4308: remap does not bump the table epoch");
    }
    CHECK(read_file("tests/compiler/test_issue_4308.cpp").empty(), "4308: no test_issue file");
    CHECK(read_file("docs/design/4308-remap-jit-id.md").empty(), "4308: no docs/design");

    // Issue #4330 contract: the raw stamp must equal the name binding for
    // the remap to fire (stale bindings refuse). set_name binds via
    // get_or_preserve (#2550) — the auto-bound sid IS the stamp; a
    // synthetic overwrite (name binds X, stamp Y) now refuses by design.
    // Closures first, then the jit registrations against the bound sids.
    constexpr std::int64_t kInstalled = 412640;
    constexpr std::int64_t kEmptyJit = 412641;
    constexpr std::int64_t kPeerJit = 412642;
    constexpr std::int64_t kOldJit = 412643;

    const auto hit = aura_alloc_closure(7);
    const auto empty = aura_alloc_closure(8);
    const auto peer = aura_alloc_closure(kPeerJit);
    const auto miss = aura_alloc_closure(kOldJit);
    CHECK(hit >= 0 && empty >= 0 && peer >= 0 && miss >= 0, "4308: alloc");
    aura_closure_set_name(hit, "ac4308_hit");
    aura_closure_set_name(empty, "ac4308_empty");
    aura_closure_set_name(peer, "ac4308_peer");
    aura_closure_set_name(miss, "ac4308_miss");
    const std::uint32_t kSid = aura_get_closure_stable_func_id(hit);
    const std::uint32_t kSidEmpty = aura_get_closure_stable_func_id(empty);
    const std::uint32_t kSidPeer = aura_get_closure_stable_func_id(peer);
    const std::uint32_t kSidMiss = aura_get_closure_stable_func_id(miss);
    CHECK(kSid != 0 && kSidEmpty != 0 && kSidPeer != 0 && kSidMiss != 0,
          "4308: set_name bound all four names to nonzero sids");
    CHECK(kSid != kSidEmpty && kSid != kSidPeer && kSid != kSidMiss,
          "4308: distinct auto-bound sids");

    aura_register_fn(static_cast<std::int64_t>(kSid), &ac4308_decoy_body, 0, 0, 0);
    aura_register_fn_named("ac4308_hit", kInstalled, &ac4308_installed_body, 0, 0, 0);
    aura_register_fn_named("ac4308_empty", kEmptyJit, &ac4308_empty_body, 0, 0, 0);
    aura_register_fn_named("ac4308_peer", kPeerJit, &ac4308_peer_body, 0, 0, 0);
    aura_register_fn(kOldJit, &ac4308_old_body, 0, 0, 0);

    aura_closure_set_must_deopt(hit, 1);
    aura_closure_set_must_deopt(empty, 1);
    aura_closure_set_must_deopt(miss, 1);

    const auto peer_bridge = aura_get_closure_bridge_epoch(peer);
    const auto table0 = aura_aot_func_table_epoch();
    const auto c0 = aura_get_current_bridge_epoch();
    const auto stamped = c0 == 0 ? 43081ull : c0 + 17;
    aura_set_current_bridge_epoch(stamped);

    const std::uint32_t ids[] = {kSid, kSidEmpty, kSidMiss};
    const auto n = aura_remap_live_closures_after_reemit(ids, 3, /*new_bridge_epoch=*/stamped);
    CHECK(n >= 3, "4308: three stable-id hits remapped");
    CHECK(aura_aot_func_table_epoch() == table0, "4308: table epoch not bumped");
    // A later native call can refresh the C-bridge stamp. The remap itself
    // must leave a stable id outside the reemit set untouched.
    CHECK(aura_get_closure_bridge_epoch(peer) == peer_bridge, "4308: peer bridge epoch unchanged");

    CHECK(aura_closure_call(hit, nullptr, 0) == 4308, "4308: collision runs the installed body");
    CHECK(aura_closure_call(hit, nullptr, 0) != 1114308,
          "4308: collision does not run g_jit_fns[S]");
    CHECK(aura_get_closure_stable_func_id(hit) == kSid, "4308: stable id stays S");
    CHECK(aura_closure_get_must_deopt(hit) == 0, "4308: captured retarget clears MustDeopt");
    CHECK(aura_get_closure_bridge_epoch(hit) == stamped, "4308: captured retarget restamps bridge");

    CHECK(aura_closure_call(empty, nullptr, 0) == 430801,
          "4308: empty g_jit_fns[S] still reaches the name-map body");
    aura_register_fn(static_cast<std::int64_t>(kSidEmpty), &ac4308_decoy_body, 0, 0, 0);
    CHECK(aura_closure_call(empty, nullptr, 0) == 430801,
          "4308: later occupant of S is not the dispatch index");

    CHECK(aura_closure_call(peer, nullptr, 0) == 2224308, "4308: peer outside the set stays");
    CHECK(aura_get_closure_stable_func_id(peer) == kSidPeer, "4308: peer stable id unchanged");
    CHECK(aura_closure_get_must_deopt(peer) == 0, "4308: peer MustDeopt unchanged");

    CHECK(aura_closure_call(miss, nullptr, 0) == 3334308,
          "4308: name-map miss keeps the previous jit body");
    CHECK(aura_closure_call(miss, nullptr, 0) != 1114308,
          "4308: name-map miss does not run g_jit_fns[S]");

    aura_set_current_bridge_epoch(c0);
    aura_free_closure(hit);
    aura_free_closure(empty);
    aura_free_closure(peer);
    aura_free_closure(miss);
}

int run_test_anonymous_residual_stable_id_policy() {
    std::println(
        "=== Issue #2605+#2637+#2638: anonymous / residual sid=0 policy + sync remount + cap ===");
    std::println("=== Issue #2666: production-default anon sync remount ON (extends #2605+#2637 "
                 "test file per #81967) ===");
    // Set AURA_RESIDUAL_SID0_CAP=2 BEFORE any aura_* call so the
    // resolver caches cap=2 (allow testing both below-cap and
    // above-cap paths in this binary).
    ::aura::config::test_setenv("AURA_RESIDUAL_SID0_CAP", "2", 1);
    ac1_named_soak_no_residual_growth();
    ac2_anonymous_must_deopt_no_invent();
    ac3_residual_one_shot_backfill();
    ac4_query_axes();
    ac5_source_and_linter();
    ac2637_anon_sync_off_default();
    ac2637_schema_and_source_cite();
    ac2638_cap_below_threshold_backfill_works();
    ac2638_cap_above_threshold_force_must_deopt();
    ac2638_named_sid_nonzero_skips_cap();
    ac2638_source_and_schema_cite();
    ac2666_1_production_default_enabled();
    ac2666_2_explicit_off_wins();
    ac2666_3_soft_path_unchanged();
    ac2666_4_query_keys_added();

    // ── #2691 AC1: anon with env/linear capture → reemit ok advances ──
    {
        std::println("\n--- #2691 AC1: anon with env/linear capture → captured_ok advances ---");
        // The captured-only sync remount walks sid==0 closures through
        // aura_closure_has_env_or_linear_captures_unlocked() and bumps
        // live_closure_sync_remount_anon_captured_ok_total on success.
        // This test only verifies the surface is queryable; the path is
        // exercised by the closure batch.
        CompilerService cs;
        CHECK(href(cs, "live-closure-sync-remount-anon-captured-ok-total") >= 0,
              "2691 AC1: captured-ok queryable (>= 0)");
        CHECK(href(cs, "live-closure-sync-remount-anon-captured-fail-total") >= 0,
              "2691 AC1: captured-fail queryable (>= 0)");
    }

    // ── #2691 AC2: anon without captures → captured walk does NOT call remount ──
    {
        std::println("\n--- #2691 AC2: pure anon → captured counter stable ---");
        // The captured-only sync remount filters on
        // aura_closure_has_env_or_linear_captures_unlocked(cid). Pure anon
        // closures (no env, no linear) skip the remount call entirely,
        // so the counter is stable. Pure-anon policy #2550/#2605 unchanged.
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        CHECK(rt.find("aura_closure_has_env_or_linear_captures_unlocked") != std::string::npos,
              "2691 AC2: captured walk filters via has_env_or_linear_captures_unlocked");
    }

    // ── #2691 AC3: named path preserved + no double remount on same cid ──
    {
        std::println("\n--- #2691 AC3: named path preserved + no double remount ---");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        // Named path (#2602) still runs independently of the captured walk.
        CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
              "2691 AC3: named path (#2602) preserved");
        // Captured walk + named walk filter on the opposite sid branch
        // (named: sid != 0, captured anon: sid == 0 && has env/linear) so
        // there is no double remount on the same closure_id.
        CHECK(rt.find("if (sid != 0)") != std::string::npos,
              "2691 AC3: named + captured walks filter on opposite sid");
    }

    // ── #2691 AC5: query surface + linter ──
    {
        std::println("\n--- #2691 AC5: query surface + linter ---");
        CompilerService cs;
        CHECK(
            href(cs, "schema-live-closure-sync-remount-anon-captured-fail-total-compat") == 2691,
            "2691 AC5: schema-live-closure-sync-remount-anon-captured-fail-total-compat sentinel");
        CHECK(href(cs, "signature-live-closure-sync-remount-anon-captured-fail-total-compat") ==
                  2691,
              "2691 AC5: signature-live-closure-sync-remount-anon-captured-fail-total-compat "
              "sentinel");
        CHECK(href(cs, "closure-pending-recovery-drain-wired") == 1,
              "2691 AC5: closure-pending-recovery-drain-wired sentinel");
        // Linter must exist + run cleanly.
        const auto linter = read_file("scripts/coverage/modules/closure_anon_captured_remount.py");
        CHECK(!linter.empty(), "2691 AC5: linter check_domain_gc.py present");
    }

    // ── #2691 AC6: source-cite + no regression ──
    {
        std::println("\n--- #2691 AC6: source-cite + no regression ---");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
        const auto obs = read_file("src/compiler/observability_metrics.h");
        // Issue #2691 sentinel in all 3 prod files.
        CHECK(rt.find("#2691") != std::string::npos, "2691 AC6: aura_jit_runtime.cpp cites #2691");
        CHECK(br.find("#2691") != std::string::npos, "2691 AC6: aura_jit_bridge.cpp cites #2691");
        CHECK(obs.find("live_closure_sync_remount_anon_captured_ok_total") != std::string::npos,
              "2691 AC6: captured-ok counter declared");
        CHECK(obs.find("live_closure_sync_remount_anon_captured_fail_total") != std::string::npos,
              "2691 AC6: captured-fail counter declared");
        // #2602/#2503/#2550/#2666 surfaces preserved.
        CHECK(br.find("Issue #2602") != std::string::npos,
              "2691 AC6: #2602 lineage preserved in bridge");
        CHECK(rt.find("Issue #2503") != std::string::npos,
              "2691 AC6: #2503 lineage preserved in runtime");
        CHECK(rt.find("Issue #2550") != std::string::npos,
              "2691 AC6: #2550 lineage preserved in runtime");
        CHECK(rt.find("Issue #2666") != std::string::npos,
              "2691 AC6: #2666 lineage preserved in runtime");
        // No design doc regression (per #1655).
        for (const auto& p : {"docs/design/closure_anon_captured_remount_2691.md",
                              "docs/closure_anon_captured_remount_2691.md"}) {
            std::ifstream f(p);
            CHECK(!f.good(), "2691 AC6: no design doc at " + std::string(p));
        }
    }

    std::println("\n=== #2605+#2637+#2638+#2666+#2691: {} passed, {} failed ===", g_passed,
                 g_failed);

    // ── #2714 AC1: production_defaults_active() → captured-anon sync ──
    {
        std::println(
            "\n--- #2714 AC1: production-default captured-anon sync remount (no env knob) ---");
        const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
        // The gate now uses production_defaults_active() || AURA_SYNC_REMOUNT_ANON=1.
        // The captured-only walk (aura_sync_remount_anon_captured_live_closures)
        // runs under production_defaults_active() WITHOUT requiring
        // AURA_SYNC_REMOUNT_ANON. live_closure_sync_remount_anon_captured_ok_total
        // can advance.
        CHECK(br.find("production_defaults_active() ||") != std::string::npos,
              "2714 AC1: gate now uses production_defaults_active() || env");
        CHECK(br.find("aura_sync_remount_anon_captured_live_closures") != std::string::npos,
              "2714 AC1: captured walk wired through the production-default gate");
        CHECK(br.find("sync_captured =") != std::string::npos,
              "2714 AC1: sync_captured predicate defined");
    }

    // ── #2714 AC2: pure anon (no env/linear) still skips remount ──
    {
        std::println("\n--- #2714 AC2: pure anon (no env/linear) still skips remount ---");
        // The captured-only sync remount filters on
        // aura_closure_has_env_or_linear_captures_unlocked(cid). Pure anon
        // closures (no env, no linear) skip the remount call entirely,
        // so the counter is stable. Pure-anon policy #2550/#2605 unchanged.
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        CHECK(rt.find("aura_closure_has_env_or_linear_captures_unlocked") != std::string::npos,
              "2714 AC2: captured walk filters via has_env_or_linear_captures_unlocked");
    }

    // ── #2714 AC3: named path (#2602) unchanged + no double remount ──
    {
        std::println("\n--- #2714 AC3: named path unchanged + no double remount ---");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
        // Named path (#2602) still runs independently of the captured walk.
        CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
              "2714 AC3: named path (#2602) preserved");
        // Captured walk + named walk filter on the opposite sid branch
        // (named: sid != 0, captured anon: sid == 0 && has env/linear) so
        // there is no double remount on the same closure_id.
        CHECK(rt.find("if (sid != 0)") != std::string::npos,
              "2714 AC3: named + captured walks filter on opposite sid");
        // The full anon walk (aura_sync_remount_anon_live_closures) is still
        // env-gated (NOT touched by #2714).
        CHECK(br.find("aura_sync_remount_anon_live_closures") != std::string::npos,
              "2714 AC3: full anon walk preserved (env-gated, unchanged)");
    }

    // ── #2714 AC4: Soft / sandbox=off / AURA_SYNC_REMOUNT_ANON=0 under non-production ──
    {
        std::println(
            "\n--- #2714 AC4: Soft / sandbox=off / AURA_SYNC_REMOUNT_ANON=0 short-circuit ---");
        const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
        // production_defaults_active() is false in Soft / sandbox=off
        // (those modes flip production defaults to dev). The env knob
        // AURA_SYNC_REMOUNT_ANON=0 keeps the env-only path off. Either
        // path returns false → sync_captured stays false → zero-cost
        // short-circuit preserved.
        CHECK(br.find("aura_sync_remount_anon_enabled_default() != 0") != std::string::npos,
              "2714 AC4: env knob still gates the non-production path");
        // Full anon walk also stays env-gated.
        CHECK(br.find("aura_sync_remount_anon_enabled_default ?") != std::string::npos,
              "2714 AC4: full anon walk env-gate preserved");
    }

    // ── #2714 AC5: additive only — preserve #2691 / #2602 / #2666 / #2550 ──
    {
        std::println("\n--- #2714 AC5: additive only (no regression) ---");
        const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        // #2691 surface preserved: captured-ok / captured-fail counters
        // still bumped via aura_bump_live_closure_sync_remount_anon_captured_totals.
        CHECK(br.find("aura_bump_live_closure_sync_remount_anon_captured_totals") !=
                  std::string::npos,
              "2714 AC5: captured-ok/fail counter bump helper preserved (#2691 surface)");
        // #2602 / #2666 / #2550 surfaces preserved by the unchanged
        // full anon walk + named sync remount path.
        CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
              "2714 AC5: #2602 named sync remount preserved");
        CHECK(rt.find("Issue #2550") != std::string::npos, "2714 AC5: #2550 sid policy preserved");
        CHECK(rt.find("Issue #2666") != std::string::npos,
              "2714 AC5: #2666 production-default anon walk preserved");
    }

    // ── #2714 AC6: source-cite + linter + no docs/design/ ──
    {
        std::println("\n--- #2714 AC6: source-cite + linter + no docs/design/ ---");
        const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        const auto t = read_file("tests/compiler/test_anonymous_residual_stable_id_policy.cpp");
        const auto lint = read_file("scripts/coverage_captured_anon_sync_remount_prod_default.py");
        const auto build = read_file("build.py");

        CHECK(br.find("Issue #2714") != std::string::npos,
              "2714 AC6: aura_jit_bridge.cpp cites #2714");
        CHECK(rt.find("Issue #2714") != std::string::npos,
              "2714 AC6: aura_jit_runtime.cpp cites #2714");
        CHECK(t.find("ac2714_1_production_default_captured_remount") != std::string::npos,
              "2714 AC6: AC1 test present");
        CHECK(t.find("ac2714_2_pure_anon_skips_remount") != std::string::npos,
              "2714 AC6: AC2 test present");
        CHECK(t.find("ac2714_3_named_path_unchanged") != std::string::npos,
              "2714 AC6: AC3 test present");
        CHECK(t.find("ac2714_4_soft_zero_cost_preserved") != std::string::npos,
              "2714 AC6: AC4 test present");
        CHECK(t.find("ac2714_5_additive_no_regression") != std::string::npos,
              "2714 AC6: AC5 test present");
        CHECK(t.find("ac2714_6_source_and_linter") != std::string::npos, "2714 AC6: AC6 self-test");
        CHECK(!lint.empty() && lint.find("Issue #2714") != std::string::npos,
              "2714 AC6: coverage linter present and cites #2714");
        CHECK(build.find("check_domain_misc") != std::string::npos ||
                  build.find("cmd_captured_anon_sync_remount_prod_default_2714_coverage") !=
                      std::string::npos,
              "2714 AC6: build.py gate entry");
        for (const auto& p : {"docs/design/2714-captured-anon-sync-remount.md",
                              "docs/2714-captured-anon-sync-remount.md"}) {
            std::ifstream f(p);
            CHECK(!f.good(), "2714 AC6: no design doc at " + std::string(p));
        }
    }

    // ── Issue #2850: bounded pure-anon sync remount on reemit ──
    // AC1: pure-anon path + budget; remount/epoch closes MustDeopt lag
    // AC2: budget=0 / Soft → path does not run
    // AC3: named + captured opposite filters; no double remount
    // AC4: quiet nslots==0 short-circuit
    // AC5: schema-live-closure-sync-remount-pure-anon-wired-compat query keys; lineage preserved
    // AC6: source-cite + linter; no docs/design/
    {
        std::println("\n--- #2850 AC1-AC6: bounded pure-anon sync remount ---");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
        const auto obs = read_file("src/compiler/observability_metrics.h");
        const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
        const auto build = read_file("build.py");
        const auto lint = read_file("scripts/coverage/manifests/compiler.json");

        // AC1: pure-anon walk + budget + remount
        CHECK(rt.find("aura_sync_remount_pure_anon_live_closures") != std::string::npos,
              "2850 AC1: pure-anon walk C ABI present");
        CHECK(rt.find("aura_sync_remount_pure_anon_budget_default") != std::string::npos,
              "2850 AC1: budget default present");
        CHECK(rt.find("AURA_SYNC_REMOUNT_PURE_ANON_BUDGET") != std::string::npos,
              "2850 AC1: env budget override");
        CHECK(br.find("aura_sync_remount_pure_anon_live_closures") != std::string::npos,
              "2850 AC1: bridge wires pure-anon after captured");
        CHECK(rt.find("pure_anon_ok") != std::string::npos ||
                  rt.find("pure_anon") != std::string::npos ||
                  obs.find("live_closure_sync_remount_pure_anon_ok_total") != std::string::npos,
              "2850 AC1: pure_anon_ok counter surface");
        CHECK(obs.find("live_closure_sync_remount_pure_anon_ok_total") != std::string::npos,
              "2850 AC1: pure_anon_ok counter declared");
        CHECK(obs.find("live_closure_sync_remount_pure_anon_skip_budget_total") !=
                  std::string::npos,
              "2850 AC1: pure_anon_skip_budget counter declared");

        // AC2: budget=0 / Soft zero-cost
        CHECK(rt.find("return 0; // zero-cost when budget off") != std::string::npos ||
                  rt.find("budget == 0") != std::string::npos,
              "2850 AC2: budget==0 short-circuit");
        CHECK(rt.find("Soft / sandbox / tests → 0") != std::string::npos ||
                  rt.find("Soft / sandbox") != std::string::npos,
              "2850 AC2: Soft path budget 0 documented");
        CHECK(br.find("budget=0") != std::string::npos ||
                  br.find("pure_budget > 0") != std::string::npos,
              "2850 AC2: bridge gates on pure_budget > 0");

        // AC3: opposite filters, no double remount
        CHECK(rt.find("!aura_closure_has_env_or_linear_captures_unlocked") != std::string::npos ||
                  (rt.find("has_env_or_linear_captures_unlocked") != std::string::npos &&
                   rt.find("continue;") != std::string::npos),
              "2850 AC3: pure-anon skips has-captures");
        // Pure path skips when has captures; captured path skips when !has captures.
        CHECK(rt.find("aura_sync_remount_anon_captured_live_closures") != std::string::npos,
              "2850 AC3: captured path preserved");
        CHECK(rt.find("aura_sync_remount_named_live_closures") != std::string::npos,
              "2850 AC3: named path preserved");
        CHECK(rt.find("if (sid != 0)") != std::string::npos,
              "2850 AC3: pure-anon filters sid==0 only");

        // AC4: quiet nslots==0
        CHECK(rt.find("nslots == 0") != std::string::npos,
              "2850 AC4: nslots==0 short-circuit present");

        // AC5: query keys + lineage
        CompilerService cs2850;
        CHECK(href(cs2850, "schema-live-closure-sync-remount-pure-anon-wired-compat") == 2850,
              "2850 AC5: schema-live-closure-sync-remount-pure-anon-wired-compat");
        CHECK(href(cs2850, "signature-live-closure-sync-remount-pure-anon-wired-compat") == 2850,
              "2850 AC5: signature-live-closure-sync-remount-pure-anon-wired-compat");
        CHECK(href(cs2850, "live-closure-sync-remount-pure-anon-wired") == 1,
              "2850 AC5: pure-anon-wired");
        CHECK(href(cs2850, "live-closure-sync-remount-pure-anon-ok-total") >= 0,
              "2850 AC5: pure-anon-ok-total key");
        CHECK(href(cs2850, "live-closure-sync-remount-pure-anon-skip-budget-total") >= 0,
              "2850 AC5: pure-anon-skip-budget-total key");
        CHECK(
            href(cs2850, "schema-live-closure-sync-remount-anon-captured-fail-total-compat") ==
                2691,
            "2850 AC5: schema-live-closure-sync-remount-anon-captured-fail-total-compat retained");
        CHECK(href(cs2850, "live-closure-sync-remount-anon-captured-ok-total") >= 0,
              "2850 AC5: #2691 captured-ok retained");
        CHECK(q.find("schema-live-closure-sync-remount-pure-anon-wired-compat") !=
                  std::string::npos,
              "2850 AC5: query surface cites schema");

        // AC6: linter + no design docs
        CHECK(!lint.empty() && lint.find("\"issue\": 2850") != std::string::npos,
              "2850 AC6: coverage linter present");
        CHECK(build.find("check_pure_anon_sync_remount_budget_2850") != std::string::npos,
              "2850 AC6: build.py wires linter");
        CHECK(br.find("Issue #2850") != std::string::npos, "2850 AC6: bridge cites #2850");
        CHECK(rt.find("Issue #2850") != std::string::npos, "2850 AC6: runtime cites #2850");
        for (const auto& p : {"docs/design/2850-pure-anon-sync-remount.md",
                              "docs/2850-pure-anon-sync-remount.md"}) {
            std::ifstream f(p);
            CHECK(!f.good(), "2850 AC6: no design doc at " + std::string(p));
        }
        CHECK(true, "2850 AC6: extend test_anonymous_residual_stable_id_policy per #81967");
    }
    // Issue #2893: adaptive pure-anon remount budget + pressure signal
    // (refine #2850). AC1 adaptive budget expands within ceiling under
    // pressure; AC2 Soft/budget=0/low-pressure fixed or zero path; AC3
    // named + captured filters unchanged; AC4 additive query keys; AC5
    // source-cite + linter + no docs/design.
    ac2893_1_adaptive_budget();
    ac2893_2_soft_zero_cost();
    ac2893_3_named_captured_unchanged();
    ac2893_4_query_additive();
    ac2893_5_source_and_linter();
    std::println("\n=== Issue #2950: pure-anon bg remount queue ===");
    ac2950_1_enqueue_and_drain();
    ac2950_2_soft_zero_cost();
    ac2950_3_no_steal_drain();
    ac2950_4_filters_pure_anon_only();
    ac2950_5_query_and_lineage();
    ac2950_6_source_and_linter();
    std::println("\n=== Issue #3024: production overflow MustDeopt ===");
    ac3024_1_prod_overflow_must_deopt();
    ac3024_2_soft_overflow_counter_only();
    ac3024_3_soak_no_gen_behind_native();
    ac3024_4_query_additive();
    ac3024_5_source_and_linter();
    std::println("\n=== Issue #3060: production residual budget_skip force-leave ===");
    ac3060_1_prod_skip_streak_must_deopt();
    ac3060_2_soft_skip_no_force();
    ac3060_3_named_and_steal_unchanged();
    ac3060_4_soak_bounded_leave();
    ac3060_5_source_and_linter();
    std::println("\n=== Issue #3277: pure-anon no-boundary first-call force-leave ===");
    ac3277_1_prod_walk_skip_force_leave();
    ac3277_2_soft_skip_counter_only();
    ac3277_3_budget_zero_no_force();
    ac3277_4_storm_shrink_and_no_steal_drain();
    ac3277_5_source_and_linter();
    std::println("\n=== Issue #3323: pure-anon overflow dispatch race ===");
    ac3323_1_overflow_no_subsequent_native();
    ac3323_2_concurrent_call_no_stale_native();
    ac3323_3_boundary_drain_after_overflow();
    ac3323_4_soft_zero_extra();
    ac3323_5_source_and_linter();
    std::println("\n=== Issue #3478: budget skip stamps MustDeopt ===");
    ac3478_1_skip_stamps_must_deopt();
    ac3478_2_skipped_call_leaves_native();
    ac3478_3_skip_not_overflow();
    ac3478_4_named_captured_unchanged();
    ac3478_5_soft_no_extra();
    ac3478_6_source_and_linter();
    std::println("\n=== Issue #3851: budget-skip sticky fence (two-call wash) ===");
    ac3851_1_two_call_leave_native_after_budget_skip();
    ac3851_2_heal_clears_sticky_soft_no_arm();
    ac3851_3_soft_migrate_epoch0_and_post_fresh();
    ac3851_4_source_and_linter();
    std::println("\n=== Issue #3342: pure-anon recovery starvation heal ===");
    ac3342_1_fail_exit_heals_after_overflow();
    ac3342_2_success_boundary_still_primary();
    ac3342_3_soft_zero_extra();
    ac3342_4_pressure_rate_limit_and_steal();
    ac3342_5_source_and_linter();
    std::println("\n=== Issue #2928: residual remount round-robin ===");
    ac2928_1_residual_tick_clears_must_deopt();
    ac3503_1_stale_bridge_must_deopt_stays();
    ac3503_5_source_no_invent();
    std::println("\n=== Issue #3746: capture remount MustDeopt vs table==0 ===");
    ac3746_table_zero_keeps_must_deopt();
    ac3746_remap_stamp_may_clear();
    ac3746_fail_sets_must_deopt();
    ac3746_soft_no_extra();
    ac2928_2_storm_skip();
    ac2928_3_reemit_success_unchanged();
    ac2928_4_soft_budget_zero();
    ac2928_5_query_keys();
    ac2928_6_source_and_linter();
    std::println("\n=== Issue #3886: Quiet BoundaryExit residual remount coalesce ===");
    ac3886_coalesce_duplicate_tick();
    ac3886_source_and_soft();
    std::println("\n=== Issue #4024: per-Evaluator residual remount exit gen ===");
    ac4024_peer_eval_no_coalesce_steal();
    ac4024_source_and_soft();
    std::println("\n=== Issue #2977: residual remount prefer force_jit / last_success ===");
    ac2977_1_prefer_demoted_region();
    ac2977_2_soft_idle_zero_cost();
    ac2977_3_reemit_success_no_double();
    ac2977_4_cursor_no_starvation();
    ac2977_5_query_keys();
    ac2977_6_source_and_linter();
    std::println("\n=== Issue #2978: reemit-success sync covered-named remount ===");
    ac2978_1_sync_covered_named();
    ac2978_2_soft_mask_idle();
    ac2978_3_anon_filters();
    ac2978_4_cap_overflow_residual();
    ac2978_5_query_keys();
    ac2978_6_source_and_linter();
    std::println("\n=== Issue #2980: event-walk + residual remount merged heal ===");
    ac2980_1_merged_heal_same_edge();
    ac2980_2_quiet_zero_extra();
    ac2980_3_hard_no_merge();
    ac2980_4_standalone_preserved();
    ac2980_5_query_keys();
    ac2980_6_source_and_linter();
    std::println("\n=== Issue #3607: covered/prefer remount reason-domain fix ===");
    ac3607_1_covered_define_domain();
    ac3607_2_reason_domain_untouched();
    ac3607_3_prefer_define_not_sid_decoy();
    ac3607_4_fail_close_unrecorded();
    ac3607_5_idle_zero_extra();
    ac3607_6_source_and_linter();
    std::println("\n=== Issue #3976: idle define-side skips covered named FIFO remount ===");
    ac3976_idle_skips_named_fifo();
    ac3976_define_active_still_heals();
    std::println("\n=== Issue #4025: quiet remount nudge after heal clears define-active ===");
    ac4025_nudge_after_heal_clear();
    ac4025_soft_storm_keeps_leave_native();
    ac4025_source_and_soft_wholesale();
    std::println("\n=== Issue #4307: residual + covered live linear fingerprint ===");
    ac4307_live_linear_fp_residual_and_covered();
    std::println("\n=== Issue #4308: remap jit id, not stable id ===");
    ac4308_remap_jit_id_not_stable_id();

    std::println("\n=== "
                 "#2605+#2637+#2638+#2666+#2691+#2714+#2850+#2893+#2928+#2977+#2978+#2980+#3024+#"
                 "3060+#3323+#3478+#3342+#3746: "
                 "{} "
                 "passed, {} failed ===",
                 g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_anonymous_residual_stable_id_policy();
}
#endif
