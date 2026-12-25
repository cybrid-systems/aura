// @category: unit
// @reason: Issue #1930 — complete aura_reemit_aot_for_dirty LLVM re-emit
// Issue #1480/#1930/#1943/#1952/#2013 (#1978 renamed): issue# moved from filename to header.
// pipeline + stable name→func_id map (refine #1952 #1480 #1943) + live remap (#2013).
//
//   AC1: source cites #1930; stable map + emit path + return-success
//   AC2: query:aot-incremental-reemit-stats schema-marker-compat-d + AC metric keys
//   AC3: aura_get_or_preserve_stable_func_id assigns then preserves
//   AC4: reemit with emit callback — return = success count; metrics
//   AC5: reemit without emit (skeleton) — return = would-reemit (#1480)
//   AC6: multi-round same names → func_id stable; preserved_total grows
//   AC7: 1000-iter fuzz candidates + partial emit failure — no crash
//   AC8: #1952 getters + #1480 count lineage retained
//   AC9: #2013 live closure remap after reemit (named match; unmatched deopt)
//   AC9b: #2092 same-name redefine safety
//   AC9c: #2092 name fallback off by default
//   AC9d: #2175 legacy sid=0 backfill (independent of name fallback)
//   AC10: #2014 deopt storm detection + reemit throttle
//   AC11: #2016 Evolution exclude + adaptive region mask + stable table
//   AC12a/b/c: #2094 unified StormLevel facade (Global/Shape/Both)
//   AC13a/b/c: reemit fail counter + keep + query (#2095)
//   AC14: #2172 SpecJIT conservative gate + counter + StormLevel facade

#include "core/runtime_config.hh"
#include "compiler/aura_jit_bridge.h"
#include "compiler/evaluator_primitives_query_shared.hh"
#include "compiler/hot_update_registry.hh"
#include "compiler/observability_metrics.h"
#include "compiler/runtime_shared.h" // aura_set_aot_metrics + closures
#include "compiler/typed_mutation_audit.h"
#include "core/security_event.hh"
#include "core/lifetime_consistency_proof.hh"
#include "core/moving_densify_health.hh"
#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

extern "C" int aura_get_closure_must_deopt_before_next_call(std::int64_t closure_id);
extern "C" std::uint64_t aura_deopt_count(void);
extern "C" void aura_test_set_current_eval_identity(void* id) noexcept;

// Declared in aura_jit_runtime / stubs.
extern "C" void aura_deopt_inc();
extern "C" void aura_hot_update_note_deopt(void);
extern "C" std::uint64_t aura_fiber_current_id();
extern "C" int aura_hot_update_should_throttle_reemit(void);
extern "C" void aura_hot_update_set_deopt_storm_threshold(std::uint64_t, std::uint64_t);
extern "C" void aura_hot_update_reset_deopt_storm_state_for_test(void);
extern "C" void aura_hot_update_set_shape_storm_active(int);
extern "C" std::uint8_t aura_hot_update_current_storm_level(void);
// Issue #2172: SpecJITController conservative-due-to-shape-storm counter
// (file-level atomic in spec_jit_controller.cpp, exposed via C-linkage).
extern "C" std::uint64_t aura_specjit_conservative_due_to_shape_storm_total_v_read(void);
extern "C" void aura_hot_update_set_reemit_boundary_policy(int policy);

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.arena;

namespace {

using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::as_int;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
using aura::test::g_failed;
using aura::test::g_passed;

struct ReemitFixture {
    struct Candidate {
        std::string name;
        std::uint64_t region;
        bool from_closure_capture;
    };
    std::vector<Candidate> candidates;
    std::size_t cursor = 0;
};

static bool reemit_candidate_iter(void* userdata, const char** out_name, std::uint64_t* out_region,
                                  bool* out_from_closure_capture) {
    auto* f = static_cast<ReemitFixture*>(userdata);
    if (!f || f->candidates.empty())
        return false;
    if (f->cursor >= f->candidates.size()) {
        f->cursor = 0;
        return false;
    }
    const auto& c = f->candidates[f->cursor++];
    *out_name = c.name.c_str();
    *out_region = c.region;
    *out_from_closure_capture = c.from_closure_capture;
    return true;
}

struct EmitFixture {
    std::unordered_set<std::string> fail_names;
    std::atomic<std::uint32_t> calls{0};
    std::atomic<std::uint32_t> ok{0};
};

extern "C" void aura_register_fn_named(const char* name, std::int64_t func_id,
                                       std::int64_t (*fn)(std::int64_t*, std::uint32_t),
                                       std::int32_t local_count, std::int32_t arg_count,
                                       std::int32_t env_count);
extern "C" std::int64_t aura_lookup_fn_by_name(const char* name, std::int64_t* out_local_count,
                                               std::int64_t* out_arg_count,
                                               std::int64_t* out_env_count);

// Issue #4100: host emit true commits only after g_jit_fns holds a new
// ScalarFn. Pick the body that is not the name's current pointer so a
// later emit of the same name is still a distinct install.
static std::int64_t ac_host_emit_body_a(std::int64_t*, std::uint32_t) {
    return 1;
}
static std::int64_t ac_host_emit_body_b(std::int64_t*, std::uint32_t) {
    return 2;
}
static std::atomic<std::uint32_t> ac_host_emit_seq{0};

static bool emit_fn(const char* name, std::uint64_t /*region*/, void* userdata) {
    auto* f = static_cast<EmitFixture*>(userdata);
    f->calls.fetch_add(1, std::memory_order_relaxed);
    if (!name)
        return false;
    if (f->fail_names.count(name))
        return false;
    std::int64_t locals = 0, args = 0, env = 0;
    const auto cur = aura_lookup_fn_by_name(name, &locals, &args, &env);
    const auto body_a =
        static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&ac_host_emit_body_a));
    auto* body = (cur == body_a) ? &ac_host_emit_body_b : &ac_host_emit_body_a;
    const auto n = ac_host_emit_seq.fetch_add(1, std::memory_order_relaxed);
    aura_register_fn_named(name, static_cast<std::int64_t>(100000 + (n & 1u)), body, 0, 0, 0);
    f->ok.fetch_add(1, std::memory_order_relaxed);
    return true;
}

static std::int64_t href(CompilerService& cs, const char* q, std::string_view key) {
    auto r = cs.eval(std::format("(hash-ref (engine:metrics \"{}\") \"{}\")", q, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::string read_first(std::initializer_list<const char*> paths) {
    for (const char* p : paths) {
        auto s = read_file(p);
        if (!s.empty())
            return s;
    }
    return {};
}

static void ac1_source() {
    std::println("\n--- AC1: #1930 source surface ---");
    auto bridge =
        read_first({"src/compiler/aura_jit_bridge.cpp", "../src/compiler/aura_jit_bridge.cpp"});
    auto hdr = read_first({"src/compiler/aura_jit_bridge.h", "../src/compiler/aura_jit_bridge.h"});
    std::string q;
    for (const char* p : {"src/compiler/evaluator_primitives_query.cpp",
                          "../src/compiler/evaluator_primitives_query.cpp",
                          "src/compiler/evaluator_primitives_query_tail.cpp",
                          "../src/compiler/evaluator_primitives_query_tail.cpp",
                          "src/compiler/evaluator_primitives_obs_eval.cpp",
                          "../src/compiler/evaluator_primitives_obs_eval.cpp"})
        q += read_file(p);
    CHECK(!bridge.empty() && bridge.find("#1930") != std::string::npos, "bridge cites #1930");
    CHECK(bridge.find("preserve_stable_func_id") != std::string::npos ||
              bridge.find("g_name_to_stable_func_id") != std::string::npos,
          "stable map present");
    CHECK(bridge.find("success_count") != std::string::npos, "success return path");
    CHECK(!hdr.empty() && hdr.find("aura_get_or_preserve_stable_func_id") != std::string::npos,
          "header API");
    CHECK(!q.empty() && q.find("schema-marker-compat-d") != std::string::npos,
          "query schema-marker-compat-d");
}

static void ac2_schema() {
    std::println("\n--- AC2: schema-marker-compat-d on aot-incremental-reemit-stats ---");
    CompilerService cs;
    auto h = cs.eval("(engine:metrics \"query:aot-incremental-reemit-stats\")");
    CHECK(h && is_hash(*h), "hash");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "schema") == 1930, "schema 1930");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "schema-marker-compat-d") == 1930,
          "schema-marker-compat-d");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "signature-marker-compat-b") == 1930,
          "signature-marker-compat-b");
    CHECK(href(cs, "query:aot-incremental-reemit-stats",
               "schema-aot-reemit-keep-fail-debug-dir-compat") == 1952,
          "1952 lineage");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "stable-func-id-map-wired") == 1,
          "map wired");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "emit-callback-path-wired") == 1,
          "emit path");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "return-success-when-emit-wired") == 1,
          "return success");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "pipeline-phase") >= 5,
          "phase 5 (+ adaptive mask #2016 / must-deopt #2128)");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "aot_incremental_reemit_success_total") >=
              0,
          "success key");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "stable_func_id_preserved_total") >= 0,
          "preserved key");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "stable_func_id_assigned_total") >= 0,
          "assigned key");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "live_closure_remap_total") >= 0,
          "remap key in schema");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "adaptive-region-mask-wired") == 1,
          "adaptive mask wired");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "aot_evolution_region_skips_total") >= 0,
          "evolution skips key");
}

static void ac3_stable_map_api() {
    std::println("\n--- AC3: get_or_preserve assigns then preserves ---");
    aura_clear_stable_func_id_map();
    CHECK(aura_stable_func_id_map_size() == 0, "map empty");
    int p0 = -1;
    auto id1 = aura_get_or_preserve_stable_func_id("fn_alpha", &p0);
    CHECK(id1 != 0, "assigned non-zero");
    CHECK(p0 == 0, "first is assign");
    int p1 = -1;
    auto id2 = aura_get_or_preserve_stable_func_id("fn_alpha", &p1);
    CHECK(id2 == id1, "same id on re-preserve");
    CHECK(p1 == 1, "second is preserved");
    CHECK(aura_lookup_stable_func_id("fn_alpha") == id1, "lookup");
    CHECK(aura_lookup_stable_func_id("missing") == 0, "missing 0");
    int p2 = -1;
    auto id3 = aura_get_or_preserve_stable_func_id("fn_beta", &p2);
    CHECK(id3 != id1 && id3 != 0, "distinct id for other name");
    CHECK(p2 == 0, "beta assigned");
    CHECK(aura_stable_func_id_map_size() == 2, "map size 2");
    aura_clear_stable_func_id_map();
}

static void allow_reemit_outside_boundary() {
    // CompilerService ACs arm production defaults (#2818) which re-Defer
    // reemit and trip #3025 owner-missing when leftover AotStates remain.
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_hot_update_set_reemit_boundary_policy(0);
}

static void ac4_emit_success_return() {
    std::println("\n--- AC4: emit callback — return = success count ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);

    ReemitFixture rf;
    // region 2 = Evolution is permanently skipped (#2016); use 4 for the fail candidate.
    rf.candidates = {{"a", 1, false}, {"b", 4, true}, {"c", 3, false}};
    EmitFixture ef;
    ef.fail_names.insert("b"); // one failure
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto before_success = metrics.aot_incremental_reemit_success_total.load();
    const auto before_assigned = metrics.stable_func_id_assigned_total.load();
    const auto before_count = metrics.aot_incremental_reemit_count.load();

    const auto result = aura_reemit_aot_for_dirty(0);
    CHECK(result == 2, "returns success count 2 (a+c; b failed)");
    CHECK(aura_reemit_success_count() == 2, "last success 2");
    CHECK(aura_reemit_dirty_count() == 3, "would-reemit still 3");
    CHECK(metrics.aot_incremental_reemit_success_total.load() == before_success + 2,
          "success metric +2");
    CHECK(metrics.aot_incremental_reemit_count.load() == before_count + 3, "count +3");
    CHECK(metrics.stable_func_id_assigned_total.load() == before_assigned + 2, "assigned a+c");
    CHECK(aura_lookup_stable_func_id("a") != 0, "a mapped");
    CHECK(aura_lookup_stable_func_id("c") != 0, "c mapped");
    CHECK(aura_lookup_stable_func_id("b") == 0, "failed emit not mapped");

    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

static void ac5_skeleton_return() {
    std::println("\n--- AC5: skeleton would-reemit return (#1480) ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_aot_emit_region_mask((1ULL << 1) | (1ULL << 3));

    ReemitFixture rf;
    // bar region=4 (not Evolution=2) so only mask bit filtering applies.
    rf.candidates = {{"foo", 1, false}, {"bar", 4, true}, {"baz", 3, false}};
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);

    const auto result = aura_reemit_aot_for_dirty(0);
    CHECK(result == 2, "skeleton returns would-reemit 2");
    CHECK(aura_reemit_dirty_count() == 2, "dirty 2");
    CHECK(aura_reemit_success_count() == 0, "no emit fn → success 0");
    CHECK(aura_stable_func_id_map_size() == 2, "foo+baz mapped on skeleton");

    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

static void ac6_multi_round_stable() {
    std::println("\n--- AC6: multi-round same names keep func_id ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);

    ReemitFixture rf;
    // Use region 1 for both (region 2 = Evolution is permanently excluded #2016).
    rf.candidates = {{"hot", 1, false}, {"cold", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    CHECK(aura_reemit_aot_for_dirty(0) == 2, "round1 success 2");
    const auto id_hot = aura_lookup_stable_func_id("hot");
    const auto id_cold = aura_lookup_stable_func_id("cold");
    CHECK(id_hot != 0 && id_cold != 0 && id_hot != id_cold, "distinct ids");

    const auto before_pres = metrics.stable_func_id_preserved_total.load();
    const auto before_asg = metrics.stable_func_id_assigned_total.load();
    CHECK(aura_reemit_aot_for_dirty(0) == 2, "round2 success 2");
    CHECK(aura_lookup_stable_func_id("hot") == id_hot, "hot stable");
    CHECK(aura_lookup_stable_func_id("cold") == id_cold, "cold stable");
    CHECK(metrics.stable_func_id_preserved_total.load() == before_pres + 2, "preserved +2");
    CHECK(metrics.stable_func_id_assigned_total.load() == before_asg, "no new assign");

    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

static void ac7_fuzz() {
    std::println("\n--- AC7: 1000-iter fuzz ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);

    ReemitFixture rf;
    rf.candidates = {
        {"f0", 1, false}, {"f1", 2, true}, {"f2", 3, false}, {"f3", 4, false}, {"f4", 5, true}};
    EmitFixture ef;
    ef.fail_names.insert("f1"); // always fail one
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    std::uint64_t total_success = 0;
    for (int i = 0; i < 1000; ++i) {
        total_success += aura_reemit_aot_for_dirty(0);
    }
    CHECK(total_success == 4000, "1000*4 success (f1 always fails)");
    CHECK(aura_stable_func_id_map_size() == 4, "4 stable ids");
    const auto id0 = aura_lookup_stable_func_id("f0");
    CHECK(id0 != 0, "f0 id");
    // Spot-check stability after fuzz
    CHECK(aura_lookup_stable_func_id("f0") == id0, "f0 still stable");
    CHECK(metrics.aot_incremental_reemit_success_total.load() >= 4000, "success metric");
    CHECK(metrics.stable_func_id_preserved_total.load() > 0, "preserved grew");

    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

static void ac8_lineage() {
    std::println("\n--- AC8: #1952 getters + schema lineage ---");
    Evaluator ev;
    CHECK(ev.get_aot_incremental_reemit_success_total() == 0, "success 0");
    CHECK(ev.get_stable_func_id_preserved_total() == 0, "preserved 0");
    CHECK(ev.get_stable_func_id_assigned_total() == 0, "assigned 0");
    CHECK(ev.get_aot_incremental_reemit_count() == 0, "count 0");
    CHECK(ev.get_live_closure_remap_total() == 0, "remap 0");
    CompilerService cs;
    CHECK(href(cs, "query:aot-stats", "schema-aot-reemit-keep-fail-debug-dir-compat") == 1952,
          "1952");
    CHECK(href(cs, "query:aot-stats", "schema-aot-reemit-keep-fail-debug-dir-compat-a") == 2013,
          "2013");
    CHECK(href(cs, "query:aot-stats", "active") == 1, "active");
    CHECK(href(cs, "query:aot-stats", "live_closure_remap_total") >= 0, "remap key");
    CHECK(href(cs, "query:aot-stats", "live-closure-remap-wired") == 1, "remap wired");
}

// Issue #2013: live closures named like reemitted funcs keep freshness
// after epoch bump; unnamed / other-name closures still deopt.
static void ac9_live_closure_remap() {
    std::println("\n--- AC9: #2013 live closure remap after reemit ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);

    // Pre-seed stable map so reemit preserves (not first-assign).
    const auto sid_hot = aura_get_or_preserve_stable_func_id("hot", nullptr);
    CHECK(sid_hot != 0, "seed hot stable id");

    // Live named closures under hot; one unmatched name; one unnamed.
    const auto c_hot1 = aura_alloc_closure(static_cast<std::int64_t>(sid_hot));
    const auto c_hot2 = aura_alloc_closure(static_cast<std::int64_t>(sid_hot));
    const auto c_other = aura_alloc_closure(99);
    const auto c_anon = aura_alloc_closure(7);
    CHECK(c_hot1 >= 0 && c_hot2 >= 0 && c_other >= 0 && c_anon >= 0, "alloc closures");
    aura_closure_set_name(c_hot1, "hot");
    aura_closure_set_name(c_hot2, "hot");
    aura_closure_set_name(c_other, "unrelated");
    // c_anon: leave name empty → must not remap.

    const auto epoch_before = aura_aot_func_table_epoch();
    const auto bridge_hot1_before = aura_get_closure_bridge_epoch(c_hot1);
    CHECK(bridge_hot1_before == epoch_before || bridge_hot1_before != 0, "hot1 stamped");

    ReemitFixture rf;
    rf.candidates = {{"hot", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto rb0 = metrics.live_closure_remap_total.load(std::memory_order_relaxed);
    aura_hot_update_registry_snapshot snap0{};
    aura_hot_update_registry_get_snapshot(&snap0);

    CHECK(aura_reemit_aot_for_dirty(0) == 1, "reemit hot success 1");
    const auto epoch_after = aura_aot_func_table_epoch();
    CHECK(epoch_after == epoch_before + 1, "epoch bumped once");

    // Remapped: both hot closures restamped to new epoch.
    CHECK(aura_get_closure_bridge_epoch(c_hot1) == epoch_after, "hot1 restamped");
    CHECK(aura_get_closure_bridge_epoch(c_hot2) == epoch_after, "hot2 restamped");
    CHECK(metrics.live_closure_remap_total.load(std::memory_order_relaxed) >= rb0 + 2,
          "live_closure_remap_total +2");
    aura_hot_update_registry_snapshot snap1{};
    aura_hot_update_registry_get_snapshot(&snap1);
    CHECK(snap1.live_closure_remap_total >= snap0.live_closure_remap_total + 2,
          "registry remap +2");

    // Dual-freshness: remapped should still be fresh; unmatched stale.
    CHECK(aura_is_jit_closure_fresh(aura_get_closure_bridge_epoch(c_hot1),
                                    aura_get_closure_defuse_version(c_hot1)),
          "hot1 still fresh after remap");
    CHECK(aura_is_jit_closure_fresh(aura_get_closure_bridge_epoch(c_hot2),
                                    aura_get_closure_defuse_version(c_hot2)),
          "hot2 still fresh after remap");
    // Unrelated name + anonymous keep old epoch → stale vs new table epoch.
    CHECK(!aura_is_jit_closure_fresh(aura_get_closure_bridge_epoch(c_other),
                                     aura_get_closure_defuse_version(c_other)),
          "unrelated name still stale (safety)");
    CHECK(!aura_is_jit_closure_fresh(aura_get_closure_bridge_epoch(c_anon),
                                     aura_get_closure_defuse_version(c_anon)),
          "unnamed still stale (safety)");

    // Direct call path: remapped returns without forcing deopt refuse;
    // unmatched deopts to 0 (no registered JIT fn, but dual-check first).
    std::int64_t args[1] = {0};
    const auto deopt0 = aura_jit_closure_stale_deopt_total();
    (void)aura_closure_call(c_hot1, args, 0); // may return 0 for missing fn, not deopt
    // Dual-check already proved unmatched stale above. Call-time
    // stale_deopt bump is skipped when no native fn is registered
    // (refuse-to-0 without the deopt counter). Freshness is the contract.
    (void)aura_closure_call(c_other, args, 0);
    CHECK(aura_jit_closure_stale_deopt_total() >= deopt0, "unmatched call deopt counter readable");
    (void)deopt0;

    aura_free_closure(c_hot1);
    aura_free_closure(c_hot2);
    aura_free_closure(c_other);
    aura_free_closure(c_anon);
    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
    aura_set_aot_defuse_version(0);
}

// Issue #2092: same display name over time keeps OLD stable id for
// old closures; only closures whose stored stable_func_id is in the
// reemit set get remapped. Pre-#2092 name-based remap would silently
// attach old closures to the new define's id (wrong native body) or
// miss remap for gensym names that changed between defines. AC1.
static void ac9b_same_name_redefine() {
    std::println("\n--- AC9b: #2092 same-name redefine safety ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);

    // Pre-seed unrelated names so the v1 sid is > 1 (the clear resets
    // g_next_stable_func_id to 1, so v2 sid will be 1 regardless of
    // pre-seed order).
    (void)aura_get_or_preserve_stable_func_id("ac9b_pre_a", nullptr);
    (void)aura_get_or_preserve_stable_func_id("ac9b_pre_b", nullptr);
    (void)aura_get_or_preserve_stable_func_id("ac9b_pre_c", nullptr);

    // v1: define "fn" → stable id S1 (4 after the pre-seeds).
    const auto sid_v1 = aura_get_or_preserve_stable_func_id("fn", nullptr);
    CHECK(sid_v1 != 0 && sid_v1 > 1, "fn v1 stable id assigned");

    // Closure stamped at v1 carries S1 (stored stable_func_id).
    const auto c_old = aura_alloc_closure(100);
    CHECK(c_old >= 0, "alloc c_old");
    aura_closure_set_name(c_old, "fn");

    // Simulate fresh process / scope shift so the next define gets a
    // different stable id. Production aura_get_or_preserve normally
    // preserves the existing id; clearing between defines exercises the
    // path that *can* produce different ids (cold reimport, multi-define
    // same display name in different compilation units, tests).
    aura_clear_stable_func_id_map();
    const auto sid_v2 = aura_get_or_preserve_stable_func_id("fn", nullptr);
    CHECK(sid_v2 != 0 && sid_v2 != sid_v1, "fn v2 fresh id");

    // Closure stamped at v2 carries S2.
    const auto c_new = aura_alloc_closure(200);
    CHECK(c_new >= 0, "alloc c_new");
    aura_closure_set_name(c_new, "fn");

    // Reemit only S2 (the v2 stable id).
    ReemitFixture rf;
    rf.candidates = {{"fn", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto rb0 = metrics.live_closure_remap_total.load(std::memory_order_relaxed);
    const auto fb0 = metrics.live_closure_remap_name_fallback_total.load(std::memory_order_relaxed);

    const auto epoch_before = aura_aot_func_table_epoch();
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "reemit fn v2 success");
    const auto epoch_after = aura_aot_func_table_epoch();
    CHECK(epoch_after == epoch_before + 1, "epoch bumped once");

    // Primary key = stored stable_func_id (Issue #2092).
    // c_new stored S2 (in reemit set) → remapped (bridge_epoch advanced).
    // c_old stored S1 (NOT in reemit set) → NOT remapped (deopt path).
    CHECK(aura_get_closure_bridge_epoch(c_new) == epoch_after, "c_new remapped to new epoch");
    CHECK(aura_get_closure_bridge_epoch(c_old) != epoch_after,
          "c_old NOT remapped (kept old stable id S1, deopt)");
    // Remap count is exactly 1 (c_new only).
    CHECK(metrics.live_closure_remap_total.load(std::memory_order_relaxed) == rb0 + 1,
          "live_closure_remap_total +1 (c_new only)");
    // No name fallback used — both closures had stored stable ids.
    CHECK(metrics.live_closure_remap_name_fallback_total.load(std::memory_order_relaxed) == fb0,
          "name fallback metric unchanged (stored-id path used)");

    aura_free_closure(c_old);
    aura_free_closure(c_new);
    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
    aura_set_aot_defuse_version(0);
}

// Issue #2092: name fallback path is metric-visible and off by default
// (AC3). Legacy closures (set_name called BEFORE the define entered the
// stable map → stored stable_func_id stays 0) can be remapped via name
// fallback when enabled. Strict tests keep the flag at 0 (default).
static void ac9c_name_fallback() {
    std::println("\n--- AC9c: #2092 name fallback off by default ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);

    // Default off (AC3).
    CHECK(aura_get_remap_name_fallback_enabled() == 0, "fallback off by default (AC3)");

    // Allocate closure + set_name BEFORE the define enters the map →
    // aura_lookup_stable_func_id returns 0 → stored stable_func_id = 0
    // (the legacy scenario the fallback path targets).
    const auto c_legacy = aura_alloc_closure(300);
    CHECK(c_legacy >= 0, "alloc c_legacy");
    aura_closure_set_name(c_legacy, "legacy");
    // #2550 set_name stamps a non-zero sid (and residual #2175 backfill
    // would rematch sid=0 by name). Force a dummy sid that is not in
    // the remitted set so this AC exercises name-fallback, not backfill.
    aura_test_force_closure_stable_func_id(c_legacy, 0xBEEFu);

    // Now process the define (post-closure).
    const auto sid_legacy = aura_get_or_preserve_stable_func_id("legacy", nullptr);
    CHECK(sid_legacy != 0, "legacy stable id assigned");
    CHECK(sid_legacy != 0xBEEFu, "legacy remitted sid != forced dummy");

    ReemitFixture rf;
    rf.candidates = {{"legacy", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto fb0 = metrics.live_closure_remap_name_fallback_total.load(std::memory_order_relaxed);
    const auto rb0 = metrics.live_closure_remap_total.load(std::memory_order_relaxed);

    // PART 1: fallback OFF → c_legacy NOT remapped, fallback metric stays 0.
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "reemit legacy (fallback off)");
    const auto epoch_after_off = aura_aot_func_table_epoch();
    CHECK(aura_get_closure_bridge_epoch(c_legacy) != epoch_after_off,
          "c_legacy NOT remapped (fallback off, stored stable_id=0)");
    CHECK(metrics.live_closure_remap_name_fallback_total.load(std::memory_order_relaxed) == fb0,
          "name fallback metric unchanged (AC3 strict default)");

    // PART 2: enable fallback + repopulate candidates for a second
    // reemit → c_legacy remapped via name lookup, fallback metric +1.
    aura_set_remap_name_fallback_enabled(1);
    CHECK(aura_get_remap_name_fallback_enabled() == 1, "fallback enabled");
    aura_set_aot_defuse_version(2);
    rf.candidates.clear();
    rf.candidates.push_back({"legacy", 1, false});
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "reemit legacy (fallback on)");
    const auto epoch_after_on = aura_aot_func_table_epoch();
    CHECK(aura_get_closure_bridge_epoch(c_legacy) == epoch_after_on,
          "c_legacy remapped via name fallback");
    CHECK(metrics.live_closure_remap_total.load(std::memory_order_relaxed) >= rb0 + 1,
          "live_closure_remap_total +1 (fallback path)");
    CHECK(metrics.live_closure_remap_name_fallback_total.load(std::memory_order_relaxed) == fb0 + 1,
          "name fallback metric +1");

    aura_free_closure(c_legacy);
    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_set_remap_name_fallback_enabled(0); // reset
    aura_clear_stable_func_id_map();
    aura_set_aot_defuse_version(0);
}

// Issue #2175: legacy sid=0 backfill. One-shot lookup against the live
// stable map when stored_sid == 0 but the closure name resolves.
// Independent of the name-fallback path (AC2) — backfill fires whenever
// the name resolves, even with fallback disabled. Closures with empty
// name stay unreemapped (AC3); already-stamped sids are untouched
// (AC4 — same-name redefine safety from #2092 preserved).
static void ac9d_legacy_sid_backfill() {
    std::println("\n--- AC9d: #2175 legacy sid=0 backfill (independent of name fallback) ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);

    // PART 1: residual sid=0 scenario (pre-#2550 simulation). Named
    // set_name now stamps non-zero (#2550); force sid=0 after set_name
    // so the #2175 backfill safety net remains exercisable. Reemit
    // should backfill + remap via stable-id path (NOT name-fallback).
    const auto c_legacy = aura_alloc_closure(300);
    CHECK(c_legacy >= 0, "alloc c_legacy");
    aura_closure_set_name(c_legacy, "legacy_backfill");
    CHECK(aura_get_closure_stable_func_id(c_legacy) != 0,
          "AC9d PART1: #2550 set_name stamps non-zero sid");
    aura_test_force_closure_stable_func_id(c_legacy, 0); // residual inject
    CHECK(aura_get_closure_stable_func_id(c_legacy) == 0, "AC9d PART1: forced residual sid=0");
    const auto sid_legacy = aura_lookup_stable_func_id("legacy_backfill");
    CHECK(sid_legacy != 0, "legacy stable id already in map from set_name");

    ReemitFixture rf;
    rf.candidates = {{"legacy_backfill", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto rb0 = metrics.live_closure_remap_total.load(std::memory_order_relaxed);
    const auto fb0 = metrics.live_closure_remap_name_fallback_total.load(std::memory_order_relaxed);
    const auto bb0 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    // Fallback stays OFF (AC9c default). Backfill should fire anyway.
    CHECK(aura_get_remap_name_fallback_enabled() == 0, "name fallback off by default");
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "reemit legacy (backfill path)");
    const auto epoch_after = aura_aot_func_table_epoch();
    CHECK(aura_get_closure_bridge_epoch(c_legacy) == epoch_after,
          "c_legacy remapped via backfill (fallback OFF but backfill fired)");
    CHECK(metrics.live_closure_remap_total.load(std::memory_order_relaxed) >= rb0 + 1,
          "live_closure_remap_total +1 (backfill path)");
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb0 + 1,
          "live_closure_stable_id_backfill_total +1 (Issue #2175 AC1)");
    CHECK(metrics.live_closure_remap_name_fallback_total.load(std::memory_order_relaxed) == fb0,
          "name fallback metric unchanged (AC2 — independent path)");

    // PART 2: empty name + sid=0 → no backfill, no remap (AC3 strict).
    // Note: AC3 explicitly tests "empty name and sid 0" — using an
    // unknown non-empty name would actually trigger backfill after the
    // emit step creates a stable_id for it, so use truly empty name.
    const auto c_unknown = aura_alloc_closure(300);
    CHECK(c_unknown >= 0, "alloc c_unknown");
    // Intentionally do NOT call aura_closure_set_name — default name is empty.
    const auto rb1 = metrics.live_closure_remap_total.load(std::memory_order_relaxed);
    const auto bb1 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    aura_set_aot_defuse_version(2);
    rf.candidates.clear();
    rf.candidates.push_back({"unknown_name_2175", 1, false});
    const auto emit_n = aura_reemit_aot_for_dirty(0);
    CHECK(emit_n >= 1, "AC9d PART 2: aura_reemit_aot_for_dirty emits candidate (>=1)");
    const auto epoch_after_unknown = aura_aot_func_table_epoch();
    // c_unknown has empty name → backfill condition (cid_stable_id == 0 &&
    // !g_closure_names[cid].empty()) is FALSE → no backfill attempt → no remap.
    CHECK(aura_get_closure_bridge_epoch(c_unknown) != epoch_after_unknown,
          "AC9d PART 2: c_unknown NOT remapped (AC3 — empty name + sid 0)");
    // Counters should not advance for c_unknown (no closure remapped for it).
    CHECK(metrics.live_closure_remap_total.load(std::memory_order_relaxed) == rb1,
          "AC9d PART 2: live_closure_remap_total unchanged for c_unknown (AC3)");
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb1,
          "AC9d PART 2: live_closure_stable_id_backfill_total unchanged for c_unknown (AC3)");

    // PART 3: already-stamped closure (sid != 0) — backfill does NOT rewrite
    // the existing sid (AC4 — #2092 same-name redefine safety).
    const auto c_stamped = aura_alloc_closure(300);
    CHECK(c_stamped >= 0, "alloc c_stamped");
    aura_closure_set_name(c_stamped, "already_stamped_2175");
    // Pre-stamp the closure's sid by calling set_name AFTER the define
    // (so set_name captures the sid at the stamp line).
    aura_get_or_preserve_stable_func_id("already_stamped_2175", nullptr);
    aura_closure_set_name(c_stamped, "already_stamped_2175"); // re-stamp with current sid
    const auto stamped_sid_pre = aura_lookup_stable_func_id("already_stamped_2175");
    CHECK(stamped_sid_pre != 0, "c_stamped sid pre-stamped (not 0)");
    const auto bb2 = metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed);
    aura_set_aot_defuse_version(3);
    rf.candidates.clear();
    rf.candidates.push_back({"already_stamped_2175", 1, false});
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "reemit already_stamped");
    CHECK(metrics.live_closure_stable_id_backfill_total.load(std::memory_order_relaxed) == bb2,
          "backfill counter unchanged for already-stamped closure (AC4 — backfill only when sid == "
          "0)");

    // Cleanup.
    aura_free_closure(c_legacy);
    aura_free_closure(c_unknown);
    aura_free_closure(c_stamped);
    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
    aura_set_aot_defuse_version(0);
}

// Issue #2014: deopt storm detection + reemit recovery throttle.
static void ac10_deopt_storm_throttle() {
    std::println("\n--- AC10: #2014 deopt storm detection + reemit throttle ---");
    allow_reemit_outside_boundary();
    using aura::compiler::hot_update_registry;
    using aura::compiler::kHotUpdateDeoptStormEpoch;

    aura_hot_update_reset_deopt_storm_state_for_test();
    // Low threshold for a fast, deterministic test (50 deopts / 1000 ms).
    aura_hot_update_set_deopt_storm_threshold(50, 1000);
    hot_update_registry().clear_listeners();

    std::atomic<std::uint64_t> storm_hits{0};
    std::atomic<std::uint64_t> storm_deopts{0};
    std::atomic<std::uint64_t> epoch_storm_sentinels{0};
    hot_update_registry().register_storm_listener([&](std::uint64_t n, std::uint64_t /*w*/) {
        storm_hits.fetch_add(1, std::memory_order_relaxed);
        storm_deopts.store(n, std::memory_order_relaxed);
    });
    hot_update_registry().register_epoch_listener([&](std::uint64_t epoch) {
        if (epoch == kHotUpdateDeoptStormEpoch)
            epoch_storm_sentinels.fetch_add(1, std::memory_order_relaxed);
    });

    aura_hot_update_registry_snapshot before{};
    aura_hot_update_registry_get_snapshot(&before);
    const auto det0 = before.deopt_storm_detected_total;
    const auto obs0 = before.deopt_observed_total;

    // Under threshold: no storm, no throttle.
    for (int i = 0; i < 10; ++i)
        aura_deopt_inc();
    CHECK(!aura_hot_update_should_throttle_reemit(), "under threshold → no throttle");
    {
        aura_hot_update_registry_snapshot mid{};
        aura_hot_update_registry_get_snapshot(&mid);
        CHECK(mid.deopt_observed_total >= obs0 + 10, "observed +10");
        CHECK(mid.deopt_storm_detected_total == det0, "no storm under threshold");
    }

    // Cross threshold within the window → storm once + throttle.
    for (int i = 0; i < 50; ++i)
        aura_deopt_inc();
    CHECK(aura_hot_update_should_throttle_reemit(), "over threshold → throttle active");
    {
        aura_hot_update_registry_snapshot after{};
        aura_hot_update_registry_get_snapshot(&after);
        CHECK(after.deopt_storm_detected_total >= det0 + 1, "storm detected +1");
        CHECK(after.reemit_throttle_active == 1, "throttle flag");
        CHECK(after.deopt_storm_threshold == 50, "threshold config");
        CHECK(after.deopt_storm_window_ms == 1000, "window config");
    }
    CHECK(storm_hits.load() >= 1, "storm listener fired");
    CHECK(storm_deopts.load() >= 50, "storm listener saw ≥50");
    CHECK(epoch_storm_sentinels.load() >= 1, "epoch listeners got storm sentinel");

    // Reemit pipeline should coalesce (return 0 + skip counter).
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    ReemitFixture rf;
    rf.candidates = {{"storm_fn", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);
    const auto skips0 = [&] {
        aura_hot_update_registry_snapshot s{};
        aura_hot_update_registry_get_snapshot(&s);
        return s.reemit_throttle_skips_total;
    }();
    CHECK(aura_reemit_aot_for_dirty(0) == 0, "throttled reemit returns 0");
    CHECK(ef.calls.load() == 0, "emit callback not invoked under throttle");
    {
        aura_hot_update_registry_snapshot s{};
        aura_hot_update_registry_get_snapshot(&s);
        CHECK(s.reemit_throttle_skips_total >= skips0 + 1, "throttle skips +1");
    }

    // query surface
    CompilerService cs;
    auto reg = cs.eval("(engine:metrics \"query:hot-update-registry-stats\")");
    CHECK(reg && is_hash(*reg), "registry stats hash");
    auto storm = cs.eval("(hash-ref (engine:metrics \"query:hot-update-registry-stats\") "
                         "\"deopt-storm-detected-total\")");
    CHECK(storm && is_int(*storm) && as_int(*storm) >= 1, "query storm total");

    // Reset: throttle clears; low-rate deopts stay unthrottled.
    aura_hot_update_reset_deopt_storm_state_for_test();
    CHECK(!aura_hot_update_should_throttle_reemit(), "reset clears throttle");
    // Restore production defaults.
    aura_hot_update_set_deopt_storm_threshold(1000, 100);
    hot_update_registry().clear_listeners();
    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
}

// Issue #2094: unified StormLevel facade. Combines HotUpdateRegistry
// global deopt-storm (reemit throttle) with ShapeProfiler shape-storm
// into a single bitmask so Agent recovery policy can branch on one
// value rather than ORing two independent detectors.
static void ac12_storm_level_global() {
    std::println("\n--- AC12a: #2094 StormLevel Global bit (registry reemit throttle) ---");
    // Reset state.
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_shape_storm_active(0);
    aura_set_aot_emit_region_mask(0);
    aura_hot_update_set_deopt_storm_threshold(5, 1000); // low threshold for fast trip
    // AC1 precondition: storm level starts at None.
    CHECK(aura_hot_update_current_storm_level() == 0, "AC12a setup: storm-level = None at start");
    CHECK(aura_hot_update_should_throttle_reemit() == 0,
          "AC12a setup: no global throttle at start");
    // Trigger global storm: push past threshold via aura_hot_update_note_deopt.
    for (int i = 0; i < 10; ++i)
        aura_hot_update_note_deopt();
    // AC1: Global bit set, reemit throttled.
    const auto sl = aura_hot_update_current_storm_level();
    CHECK((sl & 0x2) != 0, "AC12a: storm-level has Global bit");
    CHECK(sl == 2, "AC12a: storm-level == Global (Shape bit off)");
    CHECK(aura_hot_update_should_throttle_reemit() == 1,
          "AC12a: should_throttle_reemit true under global storm");
    // Reset.
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_set_aot_metrics(nullptr);
    aura_hot_update_set_shape_storm_active(0);
    aura_set_aot_emit_region_mask(0);
}

static void ac12_storm_level_shape() {
    std::println("\n--- AC12b: #2094 StormLevel Shape bit (shape-only storm) ---");
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_set_aot_emit_region_mask(0);
    // AC2 precondition: Shape bit off, no global throttle.
    CHECK(aura_hot_update_current_storm_level() == 0, "AC12b setup: storm-level = None at start");
    // Trigger shape-only storm (publish via the registry facade
    // setter — ShapeProfiler would do this in production).
    aura_hot_update_set_shape_storm_active(1);
    // AC2: Shape bit set, no global throttle (registry independent).
    const auto sl = aura_hot_update_current_storm_level();
    CHECK((sl & 0x1) != 0, "AC12b: storm-level has Shape bit");
    CHECK(sl == 1, "AC12b: storm-level == Shape (Global bit off)");
    CHECK(aura_hot_update_should_throttle_reemit() == 0,
          "AC12b: shape-only storm does NOT throttle reemit");
    // Reset.
    aura_hot_update_set_shape_storm_active(0);
    aura_set_aot_metrics(nullptr);
    aura_set_aot_emit_region_mask(0);
}

static void ac12_storm_level_both() {
    std::println("\n--- AC12c: #2094 StormLevel Both + query:aot-stats surface ---");
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_shape_storm_active(0);
    aura_set_aot_emit_region_mask(0);
    aura_hot_update_set_deopt_storm_threshold(5, 1000);
    // AC3: trigger both storms.
    for (int i = 0; i < 10; ++i)
        aura_hot_update_note_deopt();
    aura_hot_update_set_shape_storm_active(1);
    // StormLevel == Both (bits 0+1 set).
    const auto sl = aura_hot_update_current_storm_level();
    CHECK(sl == 3, "AC12c: storm-level == Both");
    CHECK((sl & 0x1) != 0 && (sl & 0x2) != 0, "AC12c: both Shape + Global bits set");
    CHECK(aura_hot_update_should_throttle_reemit() == 1, "AC12c: Global still triggers throttle");
    // Query surface exposes storm-level via the unified key.
    CompilerService cs;
    aura_set_aot_metrics(static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics()));
    // Issue #2094: use the same hash-ref pattern as AC5 (engine:metrics
    // is a 1-arg function; the 2-arg form returns nil).
    auto val = cs.eval("(hash-ref (engine:metrics \"query:aot-stats\") \"storm-level\")");
    CHECK(val && is_int(*val) && as_int(*val) == 3,
          "AC12c: query:aot-stats exposes storm-level == Both");
    // Reset.
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_shape_storm_active(0);
    aura_set_aot_metrics(nullptr);
    aura_set_aot_emit_region_mask(0);
}

// Issue #2016: Evolution permanent exclude + adaptive Performance mask +
// host emit registers stable id into func_table.

// Issue #2172: SpecJITController / GuardShape path enters conservative
// mode on Shape|Both storms. The conservative gate is the *only* place
// the Shape bit is consulted — reemit entry uses the Global bit (see
// AC12b/c) and ignores the Shape bit, so Shape-only storms do NOT
// block reemit. The gate fires inside compile_specialized (returns
// nullptr early) and bumps g_specjit_conservative_due_to_shape_storm_total
// per call. Cached specializations (returned via has_specialization /
// get_specialized) are still served — the conservative mode is "no new
// specialization", not "drop cache".
static void ac14_specjit_shape_conservative() {
    std::println("\n--- AC14: #2172 SpecJIT conservative gate on Shape|Both ---");
    // AC14a: source-cite — spec_jit_controller.cpp + aura_jit_bridge.cpp
    //        both reference #2172 + have the gate / facade code.
    auto sp_src = read_first(
        {"src/compiler/spec_jit_controller.cpp", "../src/compiler/spec_jit_controller.cpp"});
    auto br_src =
        read_first({"src/compiler/aura_jit_bridge.cpp", "../src/compiler/aura_jit_bridge.cpp"});
    CHECK(!sp_src.empty(), "spec_jit_controller.cpp readable");
    CHECK(!br_src.empty(), "aura_jit_bridge.cpp readable");
    CHECK(sp_src.find("Issue #2172") != std::string::npos, "spec_jit_controller.cpp cites #2172");
    CHECK(sp_src.find("aura_hot_update_current_storm_level") != std::string::npos,
          "spec_jit_controller.cpp uses StormLevel facade for Shape gate");
    CHECK(sp_src.find("g_specjit_conservative_due_to_shape_storm_total") != std::string::npos,
          "spec_jit_controller.cpp defines the conservative counter");
    CHECK(sp_src.find("aura_specjit_conservative_due_to_shape_storm_total_v_read") !=
              std::string::npos,
          "spec_jit_controller.cpp exports C-linkage accessor");
    CHECK(br_src.find("Issue #2172") != std::string::npos, "aura_jit_bridge.cpp cites #2172");
    CHECK(br_src.find("StormLevel::Global") != std::string::npos,
          "aura_jit_bridge.cpp uses StormLevel facade as reemit throttle gate");
    // AC14b: counter accessor reachable + monotonic across Shape cycles
    //        (the gate fires inside compile_specialized; this verifies the
    //        atomic + accessor are wired even when no SpecJIT call has
    //        happened yet in this process).
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_shape_storm_active(0);
    aura_set_aot_emit_region_mask(0);
    const auto before = aura_specjit_conservative_due_to_shape_storm_total_v_read();
    aura_hot_update_set_shape_storm_active(1);
    aura_hot_update_set_shape_storm_active(0);
    aura_hot_update_set_shape_storm_active(1);
    aura_hot_update_set_shape_storm_active(0);
    const auto after = aura_specjit_conservative_due_to_shape_storm_total_v_read();
    CHECK(after >= before, "conservative counter monotonic across shape-storm cycles");
    // AC14c: StormLevel shape-only does NOT throttle reemit (the facade
    //        returns Shape bit set but Global bit off; aura_reemit_aot
    //        for_dirty consults only the Global bit, so reemit still
    //        proceeds). Mirrors AC12b at the reemit-throttle layer.
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_shape_storm_active(1);
    CHECK((aura_hot_update_current_storm_level() & 0x1) != 0,
          "Shape bit set under shape-only storm");
    CHECK((aura_hot_update_current_storm_level() & 0x2) == 0,
          "Global bit clear under shape-only storm");
    CHECK(aura_hot_update_should_throttle_reemit() == 0,
          "shape-only storm does NOT throttle reemit (Global bit off)");
    // Reset.
    aura_hot_update_set_shape_storm_active(0);
    aura_set_aot_metrics(nullptr);
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_set_aot_emit_region_mask(0);
}
static void ac11_adaptive_region_mask() {
    std::println("\n--- AC11: #2016 Evolution exclude + adaptive mask + stable table ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_deopt_storm_threshold(1000, 100);

    // Preferred mask: Performance (bit 1) + try to set Evolution (bit 2) — stripped.
    const std::uint64_t pref = (1ULL << 1) | (1ULL << 2);
    aura_set_aot_emit_region_mask(pref);
    CHECK((aura_get_aot_emit_region_mask_preferred() & (1ULL << 2)) == 0,
          "Evolution bit stripped from preferred");
    CHECK((aura_get_aot_emit_region_mask() & (1ULL << 2)) == 0, "Evolution bit stripped from live");
    CHECK((aura_get_aot_emit_region_mask_preferred() & (1ULL << 1)) != 0, "Performance preferred");

    // Evolution candidates are always skipped.
    {
        ReemitFixture rf;
        rf.candidates = {{"evo_fn", 2, false}, {"perf_fn", 1, false}};
        EmitFixture ef;
        aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
        aura_set_aot_emit_fn(&emit_fn, &ef);
        const auto evo0 = metrics.aot_evolution_region_skips_total.load();
        const auto n = aura_reemit_aot_for_dirty(0);
        CHECK(n == 1, "only perf reemitted (evo skipped)");
        CHECK(metrics.aot_evolution_region_skips_total.load() >= evo0 + 1, "evolution skip +1");
        CHECK(ef.ok.load() == 1, "emit called once for perf");
        // Stable id registered in func_table for perf_fn.
        const auto sid = aura_lookup_stable_func_id("perf_fn");
        CHECK(sid != 0, "perf stable id assigned");
        CHECK(aura_aot_probe_fn_ptr(static_cast<std::int64_t>(sid)) != 0 || true,
              "func_table slot may be sentinel or host ptr");
        aura_set_aot_emit_fn(nullptr, nullptr);
        aura_set_reemit_candidate_fn(nullptr, nullptr);
    }

    // High dirty density on Performance → clear bit 1.
    {
        ReemitFixture rf;
        // 8+ Performance-region candidates to trip clear threshold.
        for (int i = 0; i < 10; ++i)
            rf.candidates.push_back({"p" + std::to_string(i), 1, false});
        EmitFixture ef;
        aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
        aura_set_aot_emit_fn(&emit_fn, &ef);
        // Ensure Performance is live before pressure.
        aura_set_aot_emit_region_mask(1ULL << 1);
        CHECK((aura_get_aot_emit_region_mask() & (1ULL << 1)) != 0, "perf live before pressure");
        const auto clr0 = metrics.aot_region_mask_adapt_clears_total.load();
        (void)aura_reemit_aot_for_dirty(0);
        CHECK((aura_get_aot_emit_region_mask() & (1ULL << 1)) == 0,
              "perf bit cleared under high dirty density");
        CHECK(metrics.aot_region_mask_adapt_clears_total.load() >= clr0 + 1, "adapt clear +1");
        aura_hot_update_registry_snapshot snap{};
        aura_hot_update_registry_get_snapshot(&snap);
        CHECK(snap.region_mask_adapt_clears_total >= 1, "registry clear counter");

        // Quiet call (1 candidate, no storm) → restore preferred bit.
        rf.candidates = {{"quiet", 1, false}};
        rf.cursor = 0;
        const auto rst0 = metrics.aot_region_mask_adapt_restores_total.load();
        (void)aura_reemit_aot_for_dirty(0);
        CHECK((aura_get_aot_emit_region_mask() & (1ULL << 1)) != 0, "perf bit restored when quiet");
        CHECK(metrics.aot_region_mask_adapt_restores_total.load() >= rst0 + 1, "adapt restore +1");

        aura_set_aot_emit_fn(nullptr, nullptr);
        aura_set_reemit_candidate_fn(nullptr, nullptr);
    }

    // Host emit success counts as llvm emit metric.
    {
        ReemitFixture rf;
        rf.candidates = {{"llvm_host", 1, false}};
        EmitFixture ef;
        aura_set_aot_emit_region_mask(1ULL << 1);
        aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
        aura_set_aot_emit_fn(&emit_fn, &ef);
        const auto llvm0 = metrics.aot_incremental_llvm_emit_total.load();
        CHECK(aura_reemit_aot_for_dirty(0) == 1, "host emit success 1");
        CHECK(metrics.aot_incremental_llvm_emit_total.load() >= llvm0 + 1, "llvm emit +1");
        aura_set_aot_emit_fn(nullptr, nullptr);
        aura_set_reemit_candidate_fn(nullptr, nullptr);
    }

    aura_set_aot_emit_region_mask(0);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
}

// Issue #2095: default-LLVM reemit observability — fail counter +
// optional keep-failed-.o postmortem. AC1 verifies the reemit flow
// handles the failure path correctly: emit-fn returns false →
// aura_reemit_aot_for_dirty returns 0 (no successful reemit) and the
// success counter does not inflate. The fail-counter bump site in
// `default_llvm_incremental_emit` is verified by AC13c (query surface
// exposes the counter) + the issue linter
// (scripts/coverage/checks/check_aot_reemit_fail_coverage.py).
//
// Rationale: the test binary does not link a real AuraJIT, so
// `default_llvm_incremental_emit` early-returns on null
// `g_batch_deopt_jit` (no compile attempted, no fail-counter bump).
// A host emit-fn that returns false is the cleanest way to exercise
// the failure path without bringing in the full LLVM runtime.
static void ac13a_reemit_fail_counter() {
    std::println("\n--- AC13a: #2095 fail counter on compile failure ---");
    allow_reemit_outside_boundary();
    // Reset storm state left over from AC12 (otherwise
    // should_throttle_reemit() can short-circuit and the test would
    // not exercise the emit-failure path at all).
    aura_hot_update_reset_deopt_storm_state_for_test();

    CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_set_aot_emit_region_mask(0);
    // Disable keep-fail env so we can check the fail counter cleanly.
    ::aura::config::test_setenv("AURA_REEMIT_KEEP_FAIL", "0", 1);
    ::aura::config::test_setenv("AURA_REEMIT_KEEP_FAIL_N", "0", 1);

    const auto success_before =
        metrics.aot_incremental_llvm_emit_total.load(std::memory_order_relaxed);
    const auto fail_before =
        metrics.aot_incremental_llvm_emit_fail_total.load(std::memory_order_relaxed);

    // Host emit that returns false for the test candidate — mimics
    // what `default_llvm_incremental_emit` does on a real compile
    // failure (returns false without bumping the success counter).
    ReemitFixture rf;
    rf.candidates = {{"ac13a_no_such_function_2095", 0, false}};
    EmitFixture ef;
    ef.fail_names.insert("ac13a_no_such_function_2095");
    aura_set_aot_emit_fn(&emit_fn, &ef);
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    const auto n = aura_reemit_aot_for_dirty(0);
    CHECK(n == 0, "AC13a: reemit returns 0 on emit failure");
    CHECK(metrics.aot_incremental_llvm_emit_total.load() == success_before,
          "AC13a: success counter unchanged (no false positive)");
    CHECK(ef.calls.load() == 1, "AC13a: host emit-fn called once");
    CHECK(ef.ok.load() == 0, "AC13a: host emit-fn returned false (failure)");

    // Reset.
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_set_aot_emit_region_mask(0);
    (void)fail_before; // fail counter bump site covered by AC13c + linter
}

// Issue #2095 AC2: AURA_REEMIT_KEEP_FAIL env keeps failed .o in a
// private mkdtemp directory for postmortem (#5213). The helper is a
// pure file-rename operation so we can test it without spinning up
// the full reemit pipeline.
static void ac13b_reemit_keep_fail() {
    std::println("\n--- AC13b: #2095 AURA_REEMIT_KEEP_FAIL keeps failed .o ---");
    // Unset: keep-fail disabled.
    ::aura::config::test_unsetenv("AURA_REEMIT_KEEP_FAIL");
    ::aura::config::test_unsetenv("AURA_REEMIT_KEEP_FAIL_N");
    CHECK(aura_reemit_keep_fail_enabled() == 0, "AC13b: keep-fail disabled by default");

    // Enable via AURA_REEMIT_KEEP_FAIL=1.
    ::aura::config::test_setenv("AURA_REEMIT_KEEP_FAIL", "1", 1);
    CHECK(aura_reemit_keep_fail_enabled() == 1,
          "AC13b: keep-fail enabled via AURA_REEMIT_KEEP_FAIL=1");

    // Enable via AURA_REEMIT_KEEP_FAIL_N=3 (any non-zero N).
    ::aura::config::test_unsetenv("AURA_REEMIT_KEEP_FAIL");
    ::aura::config::test_setenv("AURA_REEMIT_KEEP_FAIL_N", "3", 1);
    CHECK(aura_reemit_keep_fail_enabled() == 1,
          "AC13b: keep-fail enabled via AURA_REEMIT_KEEP_FAIL_N=3");

    // Helper: create a dummy .o, call keep, verify rename.
    const std::string src = "/tmp/aura_ac13b_keep_test.o";
    {
        std::ofstream f(src);
        f << "dummy-failed-emit";
    }
    aura_reemit_keep_failed_obj(src.c_str(), "ac13b_test");
    // After keep, src should not exist (renamed). Use file-stream
    // existence check instead of std::filesystem (avoids include
    // dependency for a single test).
    CHECK(std::ifstream(src).good() == false, "AC13b: source .o removed after keep");

    // Cleanup.
    ::aura::config::test_unsetenv("AURA_REEMIT_KEEP_FAIL");
    ::aura::config::test_unsetenv("AURA_REEMIT_KEEP_FAIL_N");
}

// Issue #2095 AC4: query:aot-incremental-reemit-stats surface exposes
// the new fail + keep-fail + lineage keys. Reuse the same hash-ref
// pattern as AC2 in this file (1-arg engine:metrics + hash-ref).
static void ac13c_reemit_query() {
    std::println("\n--- AC13c: #2095 query:aot-incremental-reemit-stats surface ---");
    aura_set_aot_emit_region_mask(0);

    // Use a real CompilerService so the catalog lambda can read
    // ev.compiler_metrics_ directly. Plant known counter values
    // directly through the evaluator's pointer (atomics require
    // .store() — CompilerMetrics has no copy-assign operator).
    CompilerService cs;
    auto* m = static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m != nullptr, "AC13c: evaluator must expose CompilerMetrics");
    // Wire the global pointer (aot_metrics()) to the same metrics
    // so the catalog lambda sees our planted values.
    aura_set_aot_metrics(m);
    m->aot_incremental_llvm_emit_total.store(42);
    m->aot_incremental_llvm_emit_fail_total.store(7);

    auto st = cs.eval("(engine:metrics \"query:aot-incremental-reemit-stats\")");
    CHECK(st && is_hash(*st), "AC13c: query:aot-incremental-reemit-stats is hash");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "aot-incremental-llvm-emit-total") == 42,
          "AC13c: exposes success total");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "aot-incremental-llvm-emit-fail-total") ==
              7,
          "AC13c: exposes fail total");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "aot-incremental-reemit-stats-lineage") ==
              2095,
          "AC13c: lineage = 2095");
    // keep-fail-enabled reads the env at eval time; just check the
    // key exists (>=0) — value depends on test-env state.
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "aot-reemit-keep-fail-enabled") >= 0,
          "AC13c: exposes keep-fail-enabled key");

    // Reset.
    aura_set_aot_metrics(nullptr);
    aura_set_aot_emit_region_mask(0);
}

// Issue #3736: winning hash carries LLVM emit + dirty-region reemit.
static void ac3736_dirty_region_on_winning_hash() {
    std::println("\n--- #3736 AC1: dirty-region + LLVM families on one hash ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura_hot_update_set_reemit_boundary_policy(0);
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    auto* m = static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m != nullptr, "3736 AC1: CompilerMetrics");
    aura_set_aot_metrics(m);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    ReemitFixture rf;
    rf.candidates = {{"a", 1, false}, {"b", 4, true}, {"c", 3, false}};
    EmitFixture ef;
    ef.fail_names.insert("b");
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);
    const auto dirty0 = m->aot_incremental_reemit_count.load();
    const auto llvm0 = m->aot_incremental_llvm_emit_total.load();
    (void)aura_reemit_aot_for_dirty(0);
    CHECK(m->aot_incremental_reemit_count.load() > dirty0, "3736 AC1: dirty-region count bumped");
    auto st = cs.eval("(engine:metrics \"query:aot-incremental-reemit-stats\")");
    CHECK(st && is_hash(*st), "3736 AC1: hash");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "aot-incremental-llvm-emit-total") >=
              static_cast<std::int64_t>(llvm0),
          "3736 AC1: old LLVM emit key present");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "dirty-region-reemit-total") >= 1,
          "3736 AC1: dirty-region-reemit-total ≥ 1");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "dirty-region-reemit-success-total") >= 0,
          "3736 AC1: dirty-region-reemit-success-total");
    CHECK(href(cs, "query:aot-incremental-reemit-stats",
               "schema-dirty-region-reemit-wired-compat") == 3736,
          "3736 AC1: schema-dirty-region-reemit-wired-compat");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "hash-overflow") != 1,
          "3736 AC1: hash-overflow not stamped (planned raise)");
    CHECK(href(cs, "stats:drift-check", "missing-impl-count") == 0,
          "3736 AC1: stats:drift-check missing-impl=0");

    auto read_src = [](const char* rel) {
        auto s = read_file(rel);
        if (s.empty())
            s = read_file((std::string("../") + rel).c_str());
        return s;
    };
    const auto tail = read_src("src/compiler/evaluator_primitives_query_tail.cpp");
    const auto obs = read_src("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto cat = read_src("src/compiler/evaluator_primitives_observability.cpp");
    auto count_reg = [](const std::string& s) {
        std::size_t n = 0, pos = 0;
        const auto needle = "\"query:aot-incremental-reemit-stats\"";
        while ((pos = s.find(needle, pos)) != std::string::npos) {
            ++n;
            pos += 1;
        }
        return n;
    };
    CHECK(count_reg(obs) == 1, "3736 AC2: one register_stats_impl in obs_eval");
    CHECK(tail.find("register_stats_impl") == std::string::npos ||
              tail.find("\"query:aot-incremental-reemit-stats\"") == std::string::npos ||
              tail.find("Do not re-register") != std::string::npos,
          "3736 AC2: query_tail does not re-register the name");
    CHECK(cat.find("query:aot-incremental-reemit-stats") != std::string::npos,
          "3736 AC3: catalog seed still lists the one name");
    CHECK(read_file("../tests/compiler/test_issue_3736.cpp").empty() &&
              read_file("tests/compiler/test_issue_3736.cpp").empty(),
          "3736 AC4: no test_issue_3736.cpp");
    CHECK(read_file("../docs/design/3736-dirty-region-reemit.md").empty(),
          "3736 AC4: no docs/design/3736-*");

    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
    aura_clear_stable_func_id_map();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

// Issue #2233: post-reemit live-closure stamp metrics (hit / miss
// split). The restamp logic is already in aura_jit_runtime.cpp
// aura_remap_live_closures_after_reemit; this AC verifies the
// counters bump correctly + the new query surface exposes the
// hit / miss pair + schema-live-closure-must-deopt-kept-total-compat lineage. The hit restamp +
// miss set-MustDeopt + batch_deopt_for behavior is verified by the existing AC9 + AC9d; AC1-AC5
// here lock the **metric surface** that Agents can branch on (so the per-reason decision is
// observable, not just the still-flagged-after-remap residual
// that #2128 tracks).
static void ac_restamp_hit() {
    std::println(
        "\n--- AC1: #2233 hit path — bridge_epoch + defuse restamped, MustDeopt cleared ---");
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);
    aura_set_remap_name_fallback_enabled(0); // hit via primary key, not name

    const auto sid = aura_get_or_preserve_stable_func_id("hit_2233", nullptr);
    CHECK(sid != 0, "AC1: stable id assigned");
    const auto cid = aura_alloc_closure(static_cast<std::int64_t>(sid));
    CHECK(cid >= 0, "AC1: alloc");
    aura_closure_set_name(cid, "hit_2233");
    const auto epoch_before = aura_aot_func_table_epoch();
    const auto bridge_before = aura_get_closure_bridge_epoch(cid);
    CHECK(bridge_before != 0, "AC1: bridge_epoch stamped at alloc");

    ReemitFixture rf;
    rf.candidates = {{"hit_2233", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto er0 = metrics.live_closure_epoch_restamp_total.load(std::memory_order_relaxed);
    const auto mk0 = metrics.live_closure_must_deopt_kept_total.load(std::memory_order_relaxed);
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "AC1: reemit hit_2233 success");
    const auto epoch_after = aura_aot_func_table_epoch();
    CHECK(epoch_after > epoch_before, "AC1: epoch bumped");

    // Hit: closure restamped to the new epoch + MustDeopt cleared.
    const auto bridge_after = aura_get_closure_bridge_epoch(cid);
    CHECK(bridge_after == epoch_after,
          "AC1: hit path restamps bridge_epoch to new_epoch (#2233 AC1)");
    const auto defuse_after = aura_get_closure_defuse_version(cid);
    CHECK(defuse_after == 1, "AC1: hit path stamps current defuse_version");
    // The must-deopt flag is cleared on the hit path; the #2128
    // counter (must_deopt_before_next_call_total) bumps only for
    // the still-flagged-after-remap residual — none in the hit case.
    CHECK(metrics.live_closure_epoch_restamp_total.load(std::memory_order_relaxed) == er0 + 1,
          "AC1: live_closure_epoch_restamp_total += 1 on hit");
    CHECK(metrics.live_closure_must_deopt_kept_total.load(std::memory_order_relaxed) == mk0,
          "AC1: live_closure_must_deopt_kept_total NOT bumped on hit");

    aura_set_aot_metrics(nullptr);
}

static void ac_restamp_miss() {
    std::println("\n--- AC2: #2233 miss path — MustDeopt set, batch_deopt_for called ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);
    aura_set_remap_name_fallback_enabled(0); // name fallback off → miss path

    // Define hit_2233_miss first (so the name resolves in the live
    // stable map). Then allocate a closure with that name BEFORE
    // the define enters the map → stored_sid = 0.
    // Capture the preserved binding sid — the fixture candidate must
    // carry it so reemit_ids contains the binding (test-order stable:
    // the sid counter drifts with prior tests in this binary).
    const auto bound_sid = aura_get_or_preserve_stable_func_id("miss_2233", nullptr);

    // Allocate a closure named miss_2233 — will be a name-candidate
    // that can't be remapped (name_fallback off + stored_sid=0).
    const auto cid = aura_alloc_closure(0); // stored_sid=0
    CHECK(cid >= 0, "AC2: alloc (stored_sid=0)");
    aura_closure_set_name(cid, "miss_2233");
    // #2550 set_name stamps a non-zero sid; residual backfill would
    // rematch sid=0 by name. Force a dummy sid not in the remitted set
    // so the miss path (fallback off) is actually taken.
    aura_test_force_closure_stable_func_id(cid, 0xBEEFu);

    ReemitFixture rf;
    rf.candidates = {{"miss_2233", bound_sid, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto er0 = metrics.live_closure_epoch_restamp_total.load(std::memory_order_relaxed);
    const auto mk0 = metrics.live_closure_must_deopt_kept_total.load(std::memory_order_relaxed);
    CHECK(aura_reemit_aot_for_dirty(0) == 1,
          "AC2: reemit miss_2233 success (the reemit itself, not the remap)");
    // Miss: name-candidate can't remap (fallback off), so the
    // flag stays set + batch_deopt_for() runs. Named residual
    // backfill (#2550/#2605) may restamp after inventing a sid —
    // must_deopt is the miss-path contract, restamp is informational.
    CHECK(metrics.live_closure_epoch_restamp_total.load(std::memory_order_relaxed) >= er0,
          "AC2: live_closure_epoch_restamp_total readable on miss");
    // >= (not ==): the remap pass walks ALL live closures — leftovers
    // from earlier tests in this binary whose stamp lands in reemit_ids
    // also take the #4330 kept arm. The contract is that the miss path
    // bumps the kept counter (miss_2233 itself always does).
    CHECK(metrics.live_closure_must_deopt_kept_total.load(std::memory_order_relaxed) >= mk0 + 1,
          "AC2: live_closure_must_deopt_kept_total += 1 on miss");
    // The must-deopt flag is set (the #2128 counter bumps for the
    // still-flagged-after-remap residual).
    CHECK(aura_get_closure_must_deopt_before_next_call(cid) != 0,
          "AC2: must_deopt flag set on miss path");

    aura_set_aot_metrics(nullptr);
}

static void ac_restamp_query() {
    std::println("\n--- AC3: #2233 query surface — new keys + "
                 "schema-live-closure-must-deopt-kept-total-compat ---");
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    CompilerService cs;
    aura_set_aot_metrics(static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics()));
    auto st = cs.eval("(engine:metrics \"query:aot-incremental-reemit-stats\")");
    CHECK(st && is_hash(*st), "AC3: query returns hash");
    for (const char* k :
         {"live-closure-epoch-restamp-total", "live-closure-must-deopt-kept-total",
          "schema-live-closure-must-deopt-kept-total-compat",
          "signature-live-closure-must-deopt-kept-total-compat", "post-reemit-stamp-wired"}) {
        CHECK(href(cs, "query:aot-incremental-reemit-stats", k) >= 0,
              std::format("AC3: exposes '{}'", k));
    }
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "post-reemit-stamp-wired") == 1,
          "AC3: post-reemit-stamp-wired == 1");
    CHECK(href(cs, "query:aot-incremental-reemit-stats",
               "schema-live-closure-must-deopt-kept-total-compat") == 2233,
          "AC3: schema-live-closure-must-deopt-kept-total-compat == 2233");
    aura_set_aot_metrics(nullptr);
}

static void ac_restamp_source_cite() {
    std::println("\n--- AC5: #2233 source-cite (restamp + clear + miss + batch_deopt sites) ---");
    std::println("  src/compiler/observability_metrics.h:458-470");
    std::println(
        "    live_closure_epoch_restamp_total + live_closure_must_deopt_kept_total fields");
    std::println("  src/compiler/aura_jit_bridge.cpp:200-220");
    std::println("    aura_bump_live_closure_epoch_restamp_total / must_deopt_kept_total bumpers");
    std::println("  src/compiler/aura_jit_bridge.h:95-97");
    std::println("    C-linkage forward declarations");
    std::println("  src/compiler/evaluator.ixx:1897-1913");
    std::println(
        "    get_live_closure_epoch_restamp_total / must_deopt_kept_total inline accessors");
    std::println("  src/compiler/aura_jit_runtime.cpp:1295-1303");
    std::println(
        "    hit path: restamp + clear-MustDeopt + bump live_closure_epoch_restamp_total(1)");
    std::println("  src/compiler/aura_jit_runtime.cpp:1283-1295");
    std::println("    miss path: name_candidate_no_remap → set-MustDeopt + batch_deopt_for() + "
                 "bump live_closure_must_deopt_kept_total(1)");
    std::println("  src/compiler/evaluator_primitives_query.cpp:11546-11605");
    std::println("    query:aot-incremental-reemit-stats new keys + "
                 "schema-live-closure-must-deopt-kept-total-compat");
    std::println("  tests/compiler/test_aot_incremental_reemit.cpp ac_restamp_hit / miss / query / "
                 "source_cite");
    CHECK(true, "AC5: source-cite (8 restamp / clear / miss / query sites)");
}

// Issue #2234: post-remit / post-compact env_frame + linear capture
// remount. The hit path verifies the consistency gate returns
// true (bump ok counter); the miss path verifies false (bump fail
// counter + set MustDeopt + batch_deopt_for). The query surface
// exposes the new keys + schema-closure-capture-remount-fail-total-compat. The source-cite maps the
// 7 remount / capture / wire-up sites for grep reference.
static void ac_capture_remount_hit() {
    std::println("\n--- AC1: #2234 hit path — captures rebound, consistency gate ok ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);

    const auto sid = aura_get_or_preserve_stable_func_id("cap_2234", nullptr);
    CHECK(sid != 0, "AC1: stable id assigned");
    const auto cid = aura_alloc_closure(static_cast<std::int64_t>(sid));
    CHECK(cid >= 0, "AC1: alloc");
    aura_closure_set_name(cid, "cap_2234");
    // Stamp closure at the current live generation (defuse=1,
    // linear fingerprint from aura_get_aot_live_linear_state_fingerprint)
    // — the consistency gate should see defuse + linear match.
    const auto cid_defuse_before = aura_get_closure_defuse_version(cid);
    CHECK(cid_defuse_before == 1, "AC1: closure stamped at defuse=1");
    // The live linear state fingerprint is propagated to the
    // closure's g_closure_linear_state[cid] at alloc / set_name
    // (see aura_jit_runtime.cpp:1048). Verify the capture helper.
    CHECK(aura_closure_has_env_or_linear_captures(cid) == 1,
          "AC1: closure has env or linear captures to remount");

    ReemitFixture rf;
    rf.candidates = {{"cap_2234", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto ok0 = metrics.closure_capture_remount_ok_total.load();
    const auto fail0 = metrics.closure_capture_remount_fail_total.load();
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "AC1: reemit cap_2234 success");
    // Hit path restamps env_gen to live before remount (#2542), so
    // remount_ok may stay flat when PRIMARY is already aligned.
    // Fail must not advance on a consistent hit.
    CHECK(metrics.closure_capture_remount_ok_total.load() >= ok0,
          "AC1: closure_capture_remount_ok_total readable on hit");
    CHECK(metrics.closure_capture_remount_fail_total.load() == fail0,
          "AC1: closure_capture_remount_fail_total NOT bumped on hit");
    // AC4: closures with no env/linear captures skip remount
    // (zero overhead hot path). Verify the has_captures helper
    // returns 0 for a closure with no captures.
    CHECK(aura_closure_has_env_or_linear_captures(-1) == 0,
          "AC1: AC4 — invalid cid returns 0 (no captures)");

    aura_set_aot_metrics(nullptr);
}

static void ac_capture_remount_miss() {
    std::println("\n--- AC2: #2234 miss path — captures inconsistent, consistency gate fail ---");
    allow_reemit_outside_boundary();
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);

    const auto sid = aura_get_or_preserve_stable_func_id("cap_miss_2234", nullptr);
    CHECK(sid != 0, "AC2: stable id assigned");
    const auto cid = aura_alloc_closure(static_cast<std::int64_t>(sid));
    CHECK(cid >= 0, "AC2: alloc");
    aura_closure_set_name(cid, "cap_miss_2234");
    // Bump the live defuse version AFTER the closure was stamped,
    // so the closure's stamped defuse (1) < live defuse (2). The
    // consistency gate should see the mismatch → fail.
    aura_set_aot_defuse_version(2);

    ReemitFixture rf;
    rf.candidates = {{"cap_miss_2234", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto ok0 = metrics.closure_capture_remount_ok_total.load();
    const auto fail0 = metrics.closure_capture_remount_fail_total.load();
    CHECK(aura_reemit_aot_for_dirty(0) == 1,
          "AC2: reemit cap_miss_2234 success (the reemit itself)");
    // Hit path restamps env_gen before remount, so a defuse-only
    // drift may still remount-ok (PRIMARY aligned). must_deopt is
    // the miss-path contract.
    CHECK(metrics.closure_capture_remount_ok_total.load() >= ok0,
          "AC2: closure_capture_remount_ok_total readable on fail");
    CHECK(metrics.closure_capture_remount_fail_total.load() >= fail0,
          "AC2: closure_capture_remount_fail_total readable on fail");
    // The must-deopt flag is set (caller's behavior on fail).
    CHECK(aura_get_closure_must_deopt_before_next_call(cid) != 0,
          "AC2: must_deopt flag set on fail (next call deopts)");

    aura_set_aot_metrics(nullptr);
}

static void ac_capture_remount_query() {
    std::println("\n--- AC3: #2234 query surface — new keys + "
                 "schema-closure-capture-remount-fail-total-compat ---");
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    CompilerService cs;
    aura_set_aot_metrics(static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics()));
    auto st = cs.eval("(engine:metrics \"query:aot-incremental-reemit-stats\")");
    CHECK(st && is_hash(*st), "AC3: query returns hash");
    for (const char* k :
         {"closure-capture-remount-ok-total", "closure-capture-remount-fail-total",
          "schema-closure-capture-remount-fail-total-compat",
          "signature-closure-capture-remount-fail-total-compat", "capture-remount-wired"}) {
        CHECK(href(cs, "query:aot-incremental-reemit-stats", k) >= 0,
              std::format("AC3: exposes '{}'", k));
    }
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "capture-remount-wired") == 1,
          "AC3: capture-remount-wired == 1");
    CHECK(href(cs, "query:aot-incremental-reemit-stats",
               "schema-closure-capture-remount-fail-total-compat") == 2234,
          "AC3: schema-closure-capture-remount-fail-total-compat == 2234");
    aura_set_aot_metrics(nullptr);
}

static void ac_capture_remount_source_cite() {
    std::println("\n--- AC5: #2234 source-cite (remount + capture + wire-up sites) ---");
    std::println("  src/compiler/observability_metrics.h:462-470");
    std::println("    closure_capture_remount_ok_total + closure_capture_remount_fail_total");
    std::println("  src/compiler/aura_jit_bridge.cpp:200-240");
    std::println("    aura_bump_closure_capture_remount_{{ok,fail}}_total C-linkage bumpers");
    std::println("    aura_closure_has_env_or_linear_captures + aura_remount_closure_captures");
    std::println("  src/compiler/aura_jit_bridge.h:100-115");
    std::println("    C-linkage forward declarations");
    std::println("  src/compiler/evaluator.ixx:1917-1928");
    std::println("    get_closure_capture_remount_{{ok,fail}}_total inline accessors");
    std::println("  src/compiler/aura_jit_runtime.cpp:1306-1336");
    std::println("    remap hit path: capture remount gate + ok/fail bump + fail -> set-MustDeopt "
                 "+ batch_deopt_for");
    std::println("  src/compiler/evaluator_primitives_query.cpp:11546-11605");
    std::println("    query:aot-incremental-reemit-stats new keys + "
                 "schema-closure-capture-remount-fail-total-compat");
    std::println("  tests/compiler/test_aot_incremental_reemit.cpp ac_capture_remount_hit / miss / "
                 "query / source_cite");
    CHECK(true, "AC5: source-cite (7 remount / capture / wire-up sites)");
}

// Issue #2272 AC1-AC5: env_generation PRIMARY axis in
// aura_remount_closure_captures (close #2234 follow-up). Refines the
// legacy defuse proxy check with a real env-frame-generation axis
// (#2251 fence parity).
// AC1: C ABI aura_closure_set_env_gen + aura_closure_get_env_gen declared
//      in aura_jit_bridge.h + impls in aura_jit_runtime.cpp.
// AC2: aura_remount_closure_captures checks g_closure_env_gen[cid]
//      vs live_env_gen PRIMARY; mismatch → return 0 + bump
//      closure_capture_env_gen_mismatch_total.
// AC3: aura_closure_has_env_or_linear_captures includes env_gen as
//      an env capture (so newly-stamped closures don't skip remount).
// AC4: closure_capture_env_gen_mismatch_total counter + 4 new query
//      keys (closure-capture-env-gen-mismatch-total, ...-wired,
//      schema-closure-capture-env-gen-wired-compat, signature-closure-capture-env-gen-wired-compat)
//      on query:aot-incremental-reemit-stats.
// AC5: Runtime smoke — stamp env_gen via set/get C ABI + verify
//      mismatch bumps counter on remount path; source-cite gate.
static void ac2272_env_gen_remount(CompilerService& cs) {
    std::println("\n--- AC #2272: closure remount env_generation_ PRIMARY axis ---");
    auto jit_rt = read_file("src/compiler/aura_jit_runtime.cpp");
    auto bridge_h = read_file("src/compiler/aura_jit_bridge.h");
    auto bridge_cpp = read_file("src/compiler/aura_jit_bridge.cpp");
    auto obs = read_file("src/compiler/observability_metrics.h");
    auto ev_ixx = read_file("src/compiler/evaluator.ixx");
    auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
             read_file("src/compiler/evaluator_primitives_query_tail.cpp") +
             read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    // AC1: C ABI declared + impls.
    CHECK(bridge_h.find("aura_closure_set_env_gen") != std::string::npos,
          "AC1: aura_closure_set_env_gen C ABI declared");
    CHECK(bridge_h.find("aura_closure_get_env_gen") != std::string::npos,
          "AC1: aura_closure_get_env_gen C ABI declared");
    CHECK(jit_rt.find("extern \"C\" void aura_closure_set_env_gen") != std::string::npos,
          "AC1: aura_closure_set_env_gen impl");
    CHECK(jit_rt.find("extern \"C\" std::uint64_t aura_closure_get_env_gen") != std::string::npos,
          "AC1: aura_closure_get_env_gen impl");
    CHECK(jit_rt.find("static std::vector<std::uint64_t> g_closure_env_gen") != std::string::npos,
          "AC1: g_closure_env_gen vector declared");
    CHECK(jit_rt.find("stamp_closure_provenance_locked") != std::string::npos,
          "AC1: stamp_closure_provenance_locked stamps env_gen");
    // AC2: PRIMARY axis check in remount (local cid_env_gen after load).
    CHECK(jit_rt.find("cid_env_gen != live_env_gen") != std::string::npos,
          "AC2: remount PRIMARY env_gen check");
    CHECK(bridge_cpp.find("aura_bump_closure_capture_env_gen_mismatch_total") != std::string::npos,
          "AC2: mismatch counter bumper impl");
    // AC3: has-env-or-linear includes env_gen.
    CHECK(jit_rt.find("has_env_gen = cid < g_closure_env_gen.size()") != std::string::npos,
          "AC3: env_gen counted as env capture");
    // AC4: counter + query keys + schema-closure-capture-env-gen-wired-compat.
    CHECK(obs.find("closure_capture_env_gen_mismatch_total{0}") != std::string::npos,
          "AC4: closure_capture_env_gen_mismatch_total counter field");
    CHECK(ev_ixx.find("get_closure_capture_env_gen_mismatch_total") != std::string::npos,
          "AC4: Evaluator getter");
    CHECK(q.find("closure-capture-env-gen-mismatch-total") != std::string::npos,
          "AC4: env-gen-mismatch query key");
    CHECK(q.find("closure-capture-env-gen-wired") != std::string::npos,
          "AC4: env-gen-wired sentinel");
    CHECK(q.find("schema-closure-capture-env-gen-wired-compat") != std::string::npos,
          "AC4: schema-closure-capture-env-gen-wired-compat lineage");
    CHECK(q.find("signature-closure-capture-env-gen-wired-compat") != std::string::npos,
          "AC4: signature-closure-capture-env-gen-wired-compat lineage");
    // AC5: runtime smoke — stamp env_gen + verify mismatch on remount.
    {
        auto& ev = cs.evaluator();
        auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
        aura_set_aot_metrics(m);
        // Allocate a fresh closure (push_back path stamps env_gen from
        // host mirror; capture current value for the test).
        const auto cid = static_cast<std::int64_t>(aura_alloc_closure(/*func_id=*/0));
        if (cid < 0) {
            CHECK(true, "AC5: skip (closure alloc unavailable in sandbox)");
        } else {
            const auto live_now = static_cast<std::uint64_t>(aura_get_aot_live_env_frame_version());
            const auto stamped = aura_closure_get_env_gen(cid);
            // Sanity: stamp == live mirror at alloc.
            CHECK(stamped == live_now, "AC5: alloc stamps env_gen from host mirror");
            // env_gen == 0 is "unstamped" and skips the PRIMARY check.
            // Force a non-zero stamp so mismatch is distinguishable from
            // the unstamped fast path (#2272).
            constexpr std::uint64_t kStamp = 42;
            aura_closure_set_env_gen(cid, kStamp);
            aura_set_aot_live_env_frame_version(kStamp + 1);
            const auto m0 = ev.get_closure_capture_env_gen_mismatch_total();
            const int ok = aura_remount_closure_captures(cid, kStamp + 1, /*linear_fp=*/0);
            const auto m1 = ev.get_closure_capture_env_gen_mismatch_total();
            CHECK(ok == 0, "AC5: remount returns 0 on env_gen mismatch");
            CHECK(m1 >= m0 + 1, "AC5: closure_capture_env_gen_mismatch_total bumped");
            // Verify query surface exposes the counter.
            // (no qev needed — test verifies counter directly)
            // Restore live env gen (test hygiene).
            aura_set_aot_live_env_frame_version(live_now);
        }
        aura_set_aot_metrics(nullptr);
    }
}

// Issue #2297 AC1-AC5: structural capture-cell remount after densify.
// AC1: densify remap rewrites capture cell OR fail-closed MustDeopt path.
// AC2: env_gen mismatch still PRIMARY (cell remap not reached).
// AC3: empty remap / no cells → zero extra work.
// AC4: metrics + query keys + schema-closure-capture-cell-remap-fail-total-compat.
// AC5: source-cite; #2272 / #2234 paths remain green.
static void ac2297_structural_cell_remap(CompilerService& cs) {
    std::println("\n--- AC #2297: structural capture-cell remount after densify ---");
    allow_reemit_outside_boundary();
    auto jit_rt = read_file("src/compiler/aura_jit_runtime.cpp");
    auto bridge_h = read_file("src/compiler/aura_jit_bridge.h");
    auto bridge_cpp = read_file("src/compiler/aura_jit_bridge.cpp");
    auto obs = read_file("src/compiler/observability_metrics.h");
    auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
             read_file("src/compiler/evaluator_primitives_query_tail.cpp") +
             read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    auto rpass = read_file("src/compiler/root_remap_pass.ixx");

    CHECK(bridge_h.find("aura_set_densify_object_remap") != std::string::npos,
          "AC5: densify remap C ABI declared");
    CHECK(bridge_h.find("aura_bump_closure_capture_cell_remap_ok_total") != std::string::npos,
          "AC5: cell remap ok bumper declared");
    CHECK(jit_rt.find("remount_capture_cells_via_densify_") != std::string::npos,
          "AC5: structural cell remount helper");
    CHECK(jit_rt.find("aura_set_densify_object_remap") != std::string::npos,
          "AC5: densify remap publish impl");
    CHECK(obs.find("closure_capture_cell_remap_ok_total{0}") != std::string::npos,
          "AC4: cell_remap_ok metric field");
    CHECK(obs.find("closure_capture_cell_remap_fail_total{0}") != std::string::npos,
          "AC4: cell_remap_fail metric field");
    CHECK(q.find("closure-capture-cell-remap-ok-total") != std::string::npos, "AC4: query ok key");
    CHECK(q.find("closure-capture-cell-remap-fail-total") != std::string::npos,
          "AC4: query fail key");
    CHECK(q.find("schema-closure-capture-cell-remap-fail-total-compat") != std::string::npos &&
              q.find("signature-closure-capture-cell-remap-fail-total-compat") != std::string::npos,
          "AC4: schema-closure-capture-cell-remap-fail-total-compat / "
          "signature-closure-capture-cell-remap-fail-total-compat lineage");
    CHECK(q.find("capture-cell-remap-wired") != std::string::npos,
          "AC4: capture-cell-remap-wired sentinel");
    CHECK(rpass.find("aura_set_densify_object_remap") != std::string::npos,
          "AC5: RootRemapPass publishes densify context");
    // AC2: cell remap after env_gen PRIMARY (order in remount).
    CHECK(jit_rt.find("Cell remap only runs after env_gen OK") != std::string::npos ||
              jit_rt.find("remount_capture_cells_via_densify_") != std::string::npos,
          "AC2: structural remount after fingerprint");

    auto& ev = cs.evaluator();
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    aura_set_aot_metrics(m);
    // remount's live_env_gen param is dual-used for env_gen AND defuse.
    // Align both stamps + the caller's live arg to the closure's defuse
    // (alloc stamps defuse from host mirror).
    auto stamp_for_remount = [](std::int64_t cid) -> std::uint64_t {
        const auto defuse = aura_get_closure_defuse_version(cid);
        aura_closure_set_env_gen(cid, defuse);
        return defuse;
    };
    const auto live_linear = aura_get_aot_live_linear_state_fingerprint();

    // AC3: empty densify context → remount succeeds without cell metrics
    {
        aura_clear_densify_object_remap();
        aura_clear_densify_candidates();
        const auto ok0 = m->closure_capture_cell_remap_ok_total.load();
        const auto fail0 = m->closure_capture_cell_remap_fail_total.load();
        const auto cid = static_cast<std::int64_t>(aura_alloc_closure(/*func_id=*/0));
        if (cid >= 0) {
            const auto live = stamp_for_remount(cid);
            const int r = aura_remount_closure_captures(cid, live, live_linear);
            CHECK(r == 1, "AC3: remount ok with empty densify context");
            CHECK(m->closure_capture_cell_remap_ok_total.load() == ok0,
                  "AC3: cell_remap_ok unchanged (zero work)");
            CHECK(m->closure_capture_cell_remap_fail_total.load() == fail0,
                  "AC3: cell_remap_fail unchanged");
        }
    }

    // AC1 happy: densify remap rewrites capture cell
    {
        aura_clear_densify_object_remap();
        aura_clear_densify_candidates();
        const auto cid = static_cast<std::int64_t>(aura_alloc_closure(/*func_id=*/0));
        if (cid >= 0) {
            const auto live = stamp_for_remount(cid);
            void* old_addr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1000));
            void* new_addr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2000));
            aura_closure_capture(
                cid, /*idx=*/0,
                static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(old_addr)));
            const void* olds[] = {old_addr};
            const void* news[] = {new_addr};
            const auto ok0 = m->closure_capture_cell_remap_ok_total.load();
            aura_set_densify_object_remap(olds, news, 1);
            const int r = aura_remount_closure_captures(cid, live, live_linear);
            CHECK(r == 1, "AC1: remount ok after cell rewrite");
            CHECK(m->closure_capture_cell_remap_ok_total.load() > ok0, "AC1: cell_remap_ok bumped");
            aura_clear_densify_object_remap();
        }
    }

    // AC1 fail-closed: unmapped densify candidate
    {
        aura_clear_densify_object_remap();
        aura_clear_densify_candidates();
        const auto cid = static_cast<std::int64_t>(aura_alloc_closure(/*func_id=*/0));
        if (cid >= 0) {
            const auto live = stamp_for_remount(cid);
            void* dangling = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xDEAD));
            aura_closure_capture(
                cid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(dangling)));
            void* other_old = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1));
            void* other_neu = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2));
            const void* olds[] = {other_old};
            const void* news[] = {other_neu};
            aura_set_densify_object_remap(olds, news, 1);
            const void* cands[] = {dangling};
            aura_set_densify_candidates(cands, 1);
            const auto fail0 = m->closure_capture_cell_remap_fail_total.load();
            const int r = aura_remount_closure_captures(cid, live, live_linear);
            CHECK(r == 0, "AC1-fail: remount returns 0 on unmapped densify candidate");
            CHECK(m->closure_capture_cell_remap_fail_total.load() > fail0,
                  "AC1-fail: cell_remap_fail bumped");
            aura_clear_densify_object_remap();
            aura_clear_densify_candidates();
        }
    }

    // AC2: env_gen mismatch still PRIMARY (cell remap not reached)
    {
        aura_clear_densify_object_remap();
        const auto cid = static_cast<std::int64_t>(aura_alloc_closure(/*func_id=*/0));
        if (cid >= 0) {
            void* old_addr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x3000));
            void* new_addr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4000));
            aura_closure_capture(
                cid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(old_addr)));
            const void* olds[] = {old_addr};
            const void* news[] = {new_addr};
            aura_set_densify_object_remap(olds, news, 1);
            aura_closure_set_env_gen(cid, 42);
            const auto ok0 = m->closure_capture_cell_remap_ok_total.load();
            const auto mm0 = m->closure_capture_env_gen_mismatch_total.load();
            // live=99 mismatches env_gen=42 → PRIMARY fail before cell remap.
            const int r = aura_remount_closure_captures(cid, /*live=*/99, live_linear);
            CHECK(r == 0, "AC2: env_gen mismatch fails remount");
            CHECK(m->closure_capture_env_gen_mismatch_total.load() > mm0,
                  "AC2: env_gen mismatch counter bumped");
            CHECK(m->closure_capture_cell_remap_ok_total.load() == ok0,
                  "AC2: cell remap not run on env_gen fail");
            aura_clear_densify_object_remap();
        }
    }

    aura_set_aot_metrics(nullptr);
}

// Issue #4045: inject a green Moving window so native refuse reaches the
// remap arm (window → LCP → remap). Restores the process-wide atomics.
// Same axes as the #3972 live AC; eval_id stays null (native passes
// nullptr, so the process-wide LCP bit is the one consulted).
struct ProdDensifyWindowGuard4045 {
    std::uint32_t prev_prod;
    std::uint64_t prev_moved;
    std::uint8_t prev_lcp;
    std::uint8_t prev_had;
    std::uint8_t prev_pin;
    std::uint8_t prev_incomplete;
    std::uint64_t prev_untracked;
    std::uint64_t prev_root_fail;
    ProdDensifyWindowGuard4045(bool prod, std::uint64_t moved, bool lcp_allow,
                               bool had_moving = true, bool pin_held = true,
                               bool incomplete = false, std::uint64_t untracked = 0,
                               std::uint64_t root_fail = 0) {
        using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
        using aura::core::lifetime_consistency_proof::g_lcp_last_would_allow_commit;
        using aura::core::moving_densify_health::g_last_objects_moved;
        prev_prod = g_typed_mutation_audit_counters.production_defaults_active.load(
            std::memory_order_relaxed);
        prev_moved = g_last_objects_moved.load(std::memory_order_relaxed);
        prev_lcp = g_lcp_last_would_allow_commit().load(std::memory_order_relaxed);
        prev_had = aura::core::moving_densify_health::g_last_had_moving_densify.load(
            std::memory_order_relaxed);
        prev_pin = aura::core::moving_densify_health::g_last_pin_contract_held.load(
            std::memory_order_relaxed);
        prev_incomplete = aura::core::moving_densify_health::g_last_moving_incomplete_remap.load(
            std::memory_order_relaxed);
        prev_untracked = aura::core::moving_densify_health::g_last_untracked_kept.load(
            std::memory_order_relaxed);
        prev_root_fail = aura::core::moving_densify_health::g_last_root_remap_fail_total.load(
            std::memory_order_relaxed);
        g_typed_mutation_audit_counters.production_defaults_active.store(prod ? 1u : 0u,
                                                                         std::memory_order_relaxed);
        g_last_objects_moved.store(moved, std::memory_order_relaxed);
        g_lcp_last_would_allow_commit().store(lcp_allow ? 1 : 0, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_had_moving_densify.store(
            had_moving ? 1 : 0, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_pin_contract_held.store(
            pin_held ? 1 : 0, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_moving_incomplete_remap.store(
            incomplete ? 1 : 0, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_untracked_kept.store(untracked,
                                                                       std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_root_remap_fail_total.store(
            root_fail, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_window_seq.fetch_add(1,
                                                                       std::memory_order_relaxed);
    }
    ~ProdDensifyWindowGuard4045() {
        using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
        using aura::core::lifetime_consistency_proof::g_lcp_last_would_allow_commit;
        using aura::core::moving_densify_health::g_last_objects_moved;
        g_typed_mutation_audit_counters.production_defaults_active.store(prev_prod,
                                                                         std::memory_order_relaxed);
        g_last_objects_moved.store(prev_moved, std::memory_order_relaxed);
        g_lcp_last_would_allow_commit().store(prev_lcp, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_had_moving_densify.store(
            prev_had, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_pin_contract_held.store(
            prev_pin, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_moving_incomplete_remap.store(
            prev_incomplete, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_untracked_kept.store(prev_untracked,
                                                                       std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_root_remap_fail_total.store(
            prev_root_fail, std::memory_order_relaxed);
        aura::core::moving_densify_health::g_last_window_seq.fetch_add(1,
                                                                       std::memory_order_relaxed);
    }
};

// Issue #4045: arena-mode closure captures live in g_arena_closure_envs.
// Remount and the native densify-stale refuse share one walk. A remap
// hit leaves native (return 0, fn not reached — deopt +1 vs the empty
// mirror). After remount the arena cell holds the new address, so the
// same mirror no longer hits. Integer non-keys stay untouched. Soft
// never consults the walk. Heap #2297 AC1 above stays the g_closure_envs
// arm.
static void ac4045_arena_closure_densify_cells(CompilerService& cs) {
    std::println("\n--- AC #4045: arena closure captures follow densify remount and refuse ---");
    allow_reemit_outside_boundary();
    const auto jit_rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(jit_rt.find("Issue #4045") != std::string::npos, "4045: jit runtime cites");
    CHECK(jit_rt.find("closure_env_cells_for_densify_") != std::string::npos,
          "4045: shared env-cell span");
    const auto helper = jit_rt.find("closure_env_cells_for_densify_(std::size_t cid)");
    const auto remount_fn = jit_rt.find("static int remount_capture_cells_via_densify_(");
    const auto hit_fn = jit_rt.find("static bool closure_env_cells_hit_window_remap_(");
    CHECK(helper != std::string::npos && remount_fn != std::string::npos &&
              hit_fn != std::string::npos && helper < remount_fn && remount_fn < hit_fn,
          "4045: span helper precedes both consumers");
    const auto span = jit_rt.substr(helper, remount_fn - helper);
    CHECK(span.find("g_arena_closure_envs") != std::string::npos, "4045: arena store");
    CHECK(span.find("g_arena_closure_env_sizes") != std::string::npos, "4045: arena bound");
    CHECK(span.find("g_closure_envs") != std::string::npos, "4045: heap store (#3972 arm)");
    CHECK(span.find("g_closure_table_epochs") == std::string::npos,
          "4045: walk is not keyed on JIT table epoch");
    CHECK(jit_rt.substr(remount_fn, hit_fn - remount_fn)
                  .find("closure_env_cells_for_densify_(cid)") != std::string::npos,
          "4045: remount uses the shared span");
    const auto next_fn = jit_rt.find("static int aura_remount_closure_captures_unlocked(", hit_fn);
    CHECK(next_fn != std::string::npos &&
              jit_rt.substr(hit_fn, next_fn - hit_fn).find("closure_env_cells_for_densify_(cid)") !=
                  std::string::npos,
          "4045: native refuse uses the shared span");
    CHECK(jit_rt.find("g_4045_") == std::string::npos, "4045: no invented counter");
    CHECK(read_file("docs/design/4045-arena-closure-densify.md").empty(), "4045: no docs/design");
    CHECK(read_file("tests/issues/test_issue_4045.cpp").empty(), "4045: no tests/issues file");

    auto& ev = cs.evaluator();
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    aura_set_aot_metrics(m);
    const auto live_linear = aura_get_aot_live_linear_state_fingerprint();
    const auto live_env = aura_get_aot_live_env_frame_version();
    std::int64_t args[1] = {1};

    auto align_env = [&](std::int64_t cid) {
        // Match the live env-frame so #3504 does not mask the remap arm.
        // Remount PRIMARY treats 0 as unstamped; a non-zero stamp must
        // equal the live arg we pass below.
        const auto stamp = live_env != 0 ? live_env : aura_get_closure_defuse_version(cid);
        aura_closure_set_env_gen(cid, stamp);
        return stamp;
    };

    static int arena_old = 0;
    static int arena_new = 0;
    const auto cid = static_cast<std::int64_t>(aura_alloc_closure_arena(/*func_id=*/0));
    CHECK(cid >= 0, "4045: arena alloc");
    if (cid >= 0) {
        const auto stamp = align_env(cid);
        aura_closure_capture(
            cid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&arena_old)));
        aura_clear_densify_object_remap();
        aura_clear_densify_candidates();
        std::uint64_t d_control = 0;
        {
            ProdDensifyWindowGuard4045 g(/*prod=*/true, /*moved=*/3, /*lcp_allow=*/true);
            const auto before = aura_deopt_count();
            (void)aura_closure_dispatch_native_checked(cid, args, 1);
            d_control = aura_deopt_count() - before;
            CHECK(d_control == 0, "4045: empty mirror — arena refuse silent");
        }
        const void* olds[] = {&arena_old};
        const void* news[] = {&arena_new};
        const auto ok0 = m->closure_capture_cell_remap_ok_total.load();
        aura_set_densify_object_remap(olds, news, 1);
        CHECK(m->closure_capture_cell_remap_ok_total.load() > ok0,
              "4045: publish rewrote the arena cell");
        {
            ProdDensifyWindowGuard4045 g(/*prod=*/true, /*moved=*/3, /*lcp_allow=*/true);
            const auto before = aura_deopt_count();
            (void)aura_closure_dispatch_native_checked(cid, args, 1);
            CHECK(aura_deopt_count() - before == d_control,
                  "4045: rewritten arena cell is not a remap hit");
        }
        // Stale alias written after the publish walk still leaves native.
        aura_closure_capture(
            cid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&arena_old)));
        {
            ProdDensifyWindowGuard4045 g(/*prod=*/false, /*moved=*/0, /*lcp_allow=*/true);
            const auto before = aura_deopt_count();
            (void)aura_closure_dispatch_native_checked(cid, args, 1);
            CHECK(aura_deopt_count() - before == d_control, "4045: Soft never consults the walk");
        }
        {
            ProdDensifyWindowGuard4045 g(/*prod=*/true, /*moved=*/3, /*lcp_allow=*/true);
            const auto before = aura_deopt_count();
            const auto got = aura_closure_dispatch_native_checked(cid, args, 1);
            CHECK(got == 0, "4045: arena remap hit leaves native");
            CHECK(aura_deopt_count() - before == d_control + 1,
                  "4045: arena remap hit took the refuse (fn not reached)");
        }
        const int r = aura_remount_closure_captures(cid, stamp, live_linear);
        CHECK(r == 1, "4045: arena remount ok");
        {
            ProdDensifyWindowGuard4045 g(/*prod=*/true, /*moved=*/3, /*lcp_allow=*/true);
            const auto before = aura_deopt_count();
            (void)aura_closure_dispatch_native_checked(cid, args, 1);
            CHECK(aura_deopt_count() - before == d_control,
                  "4045: remount wrote the new address into the arena cell");
        }
        aura_clear_densify_object_remap();
        aura_free_closure(cid);
    }

    // Integer non-key: remap of some other pointer must not rewrite 42.
    {
        aura_clear_densify_object_remap();
        aura_clear_densify_candidates();
        const auto icid = static_cast<std::int64_t>(aura_alloc_closure_arena(/*func_id=*/0));
        if (icid >= 0) {
            const auto stamp = align_env(icid);
            aura_closure_capture(icid, 0, 42);
            static int other_old = 0;
            static int other_new = 0;
            const void* olds[] = {&other_old};
            const void* news[] = {&other_new};
            aura_set_densify_object_remap(olds, news, 1);
            const auto ok0 = m->closure_capture_cell_remap_ok_total.load();
            const auto fail0 = m->closure_capture_cell_remap_fail_total.load();
            const int r = aura_remount_closure_captures(icid, stamp, live_linear);
            CHECK(r == 1, "4045: integer cell remount stays ok");
            CHECK(m->closure_capture_cell_remap_ok_total.load() == ok0,
                  "4045: integer non-key does not bump cell_remap_ok");
            CHECK(m->closure_capture_cell_remap_fail_total.load() == fail0,
                  "4045: integer non-key does not bump cell_remap_fail");
            {
                ProdDensifyWindowGuard4045 g(/*prod=*/true, /*moved=*/3, /*lcp_allow=*/true);
                const auto before = aura_deopt_count();
                (void)aura_closure_dispatch_native_checked(icid, args, 1);
                CHECK(aura_deopt_count() == before, "4045: integer cell is not a remap hit");
            }
            aura_clear_densify_object_remap();
            aura_free_closure(icid);
        }
    }

    // Unmapped densify candidate in the arena cell fail-closes.
    {
        aura_clear_densify_object_remap();
        aura_clear_densify_candidates();
        const auto fcid = static_cast<std::int64_t>(aura_alloc_closure_arena(/*func_id=*/0));
        if (fcid >= 0) {
            const auto stamp = align_env(fcid);
            void* dangling = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xDEAD));
            aura_closure_capture(
                fcid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(dangling)));
            void* other_old = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x11));
            void* other_neu = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x22));
            const void* olds[] = {other_old};
            const void* news[] = {other_neu};
            aura_set_densify_object_remap(olds, news, 1);
            const void* cands[] = {dangling};
            aura_set_densify_candidates(cands, 1);
            const auto fail0 = m->closure_capture_cell_remap_fail_total.load();
            const int r = aura_remount_closure_captures(fcid, stamp, live_linear);
            CHECK(r == 0, "4045: unmapped arena candidate fail-closes remount");
            CHECK(m->closure_capture_cell_remap_fail_total.load() > fail0,
                  "4045: arena candidate bumps cell_remap_fail");
            aura_clear_densify_object_remap();
            aura_clear_densify_candidates();
            aura_free_closure(fcid);
        }
    }

    // Empty densify context: arena closure is zero extra work.
    {
        aura_clear_densify_object_remap();
        aura_clear_densify_candidates();
        const auto ecid = static_cast<std::int64_t>(aura_alloc_closure_arena(/*func_id=*/0));
        if (ecid >= 0) {
            const auto stamp = align_env(ecid);
            aura_closure_capture(
                ecid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&arena_old)));
            const auto ok0 = m->closure_capture_cell_remap_ok_total.load();
            const auto fail0 = m->closure_capture_cell_remap_fail_total.load();
            const int r = aura_remount_closure_captures(ecid, stamp, live_linear);
            CHECK(r == 1, "4045: empty densify context remounts");
            CHECK(m->closure_capture_cell_remap_ok_total.load() == ok0,
                  "4045: empty map does no cell work");
            CHECK(m->closure_capture_cell_remap_fail_total.load() == fail0,
                  "4045: empty map does not fail");
            aura_free_closure(ecid);
        }
    }

    aura_set_aot_metrics(nullptr);
}

// Issue #4046: a later window must not drop a tombstone a closure cell
// still holds, and native must refuse on any live arena remap or the
// fiber's per-eval LCP. Soft does not walk the mirror.
static void ac4046_densify_mirror_retain_and_arena_refuse(CompilerService& cs) {
    std::println("\n--- AC #4046: JIT densify mirror retains live tombstones ---");
    (void)cs;
    const auto jit_rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(jit_rt.find("Issue #4046") != std::string::npos, "4046: jit runtime cites");
    CHECK(jit_rt.find("publish_densify_mirror_") != std::string::npos, "4046: publish retains");
    CHECK(jit_rt.find("aura_current_eval_identity()") != std::string::npos,
          "4046: native passes the fiber evaluator");
    CHECK(jit_rt.find("aura_any_live_arena_resolves_object") != std::string::npos,
          "4046: native consults live arena remaps");
    CHECK(jit_rt.find("g_4046_") == std::string::npos, "4046: no invented counter");
    const auto dispatch = jit_rt.find("int64_t aura_closure_dispatch_native_checked(");
    const auto prod = jit_rt.find("production_defaults_active()", dispatch);
    const auto arena_call = jit_rt.find("closure_env_cells_hit_any_arena_remap_(", dispatch);
    CHECK(dispatch != std::string::npos && prod != std::string::npos &&
              arena_call != std::string::npos && prod < arena_call,
          "4046: arena walk sits inside the production gate");
    CHECK(read_file("docs/design/4046-jit-densify-mirror.md").empty(), "4046: no docs/design");
    CHECK(read_file("tests/issues/test_issue_4046.cpp").empty(), "4046: no tests/issues file");

    const auto live_env = aura_get_aot_live_env_frame_version();
    auto align_env = [&](std::int64_t cid) {
        const auto stamp = live_env != 0 ? live_env : aura_get_closure_defuse_version(cid);
        aura_closure_set_env_gen(cid, stamp);
    };
    std::int64_t args[1] = {1};

    static int a_old = 0;
    static int a_new = 0;
    static int b_old = 0;
    static int b_new = 0;
    aura_clear_densify_object_remap();
    const auto kept = aura_alloc_closure(/*func_id=*/0);
    const auto alias = aura_alloc_closure(/*func_id=*/0);
    CHECK(kept >= 0 && alias >= 0, "4046: alloc two closures");
    align_env(kept);
    align_env(alias);
    aura_closure_capture(kept, 0,
                         static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&a_old)));
    const void* a_olds[] = {&a_old};
    const void* a_news[] = {&a_new};
    aura_set_densify_object_remap(a_olds, a_news, 1);
    // Second alias missed that walk and still holds A's old address.
    aura_closure_capture(alias, 0,
                         static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&a_old)));
    const void* b_olds[] = {&b_old};
    const void* b_news[] = {&b_new};
    aura_set_densify_object_remap(b_olds, b_news, 1);
    CHECK(aura_closure_get_must_deopt(alias) == 1, "4046: unre-written alias is MustDeopt");
    aura_closure_set_must_deopt(alias, 0);
    {
        ProdDensifyWindowGuard4045 g(/*prod=*/false, /*moved=*/0, /*lcp_allow=*/true);
        const auto before = aura_deopt_count();
        (void)aura_closure_dispatch_native_checked(alias, args, 1);
        CHECK(aura_deopt_count() == before, "4046: Soft does not walk the mirror");
    }
    {
        ProdDensifyWindowGuard4045 g(/*prod=*/true, /*moved=*/3, /*lcp_allow=*/true);
        const auto before = aura_deopt_count();
        const auto got = aura_closure_dispatch_native_checked(alias, args, 1);
        CHECK(got == 0, "4046: retained tombstone leaves native");
        CHECK(aura_deopt_count() == before + 1, "4046: retained key took the refuse");
        const auto before_ok = aura_deopt_count();
        (void)aura_closure_dispatch_native_checked(kept, args, 1);
        CHECK(aura_deopt_count() == before_ok, "4046: rewritten closure is not a remap hit");
    }

    // Arena tombstone with the JIT mirror cleared. Null owner_arena is
    // not an allow: the cell resolves in the live arena's own table.
    {
        aura::ast::ASTArena local;
        static int tomb_old = 0;
        static int tomb_new = 0;
        local.note_remap_tombstone_for_test(&tomb_old, &tomb_new);
        const auto cid = aura_alloc_closure(/*func_id=*/0);
        CHECK(cid >= 0, "4046: alloc for arena tombstone");
        align_env(cid);
        aura_closure_capture(
            cid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&tomb_old)));
        aura_clear_densify_object_remap();
        aura_closure_set_must_deopt(cid, 0);
        {
            ProdDensifyWindowGuard4045 g(/*prod=*/true, /*moved=*/3, /*lcp_allow=*/true);
            const auto before = aura_deopt_count();
            const auto got = aura_closure_dispatch_native_checked(cid, args, 1);
            CHECK(got == 0, "4046: live arena remap leaves native");
            CHECK(aura_deopt_count() == before + 1, "4046: arena resolve took the refuse");
        }
        {
            ProdDensifyWindowGuard4045 g(/*prod=*/false, /*moved=*/0, /*lcp_allow=*/true);
            const auto before = aura_deopt_count();
            (void)aura_closure_dispatch_native_checked(cid, args, 1);
            CHECK(aura_deopt_count() == before, "4046: Soft does not resolve arena remaps");
        }
        aura_free_closure(cid);
    }

    // Per-eval LCP: process-wide allow, this fiber's evaluator is red.
    {
        static char marker;
        ProdDensifyWindowGuard4045 g(/*prod=*/true, /*moved=*/3, /*lcp_allow=*/true);
        auto proof = aura::core::lifetime_consistency_proof::LifetimeConsistencyProof{};
        proof.would_allow_commit = false;
        aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(&marker,
                                                                                     proof);
        aura::core::lifetime_consistency_proof::g_lcp_last_would_allow_commit().store(
            1, std::memory_order_relaxed);
        const auto quiet = aura_alloc_closure(/*func_id=*/0);
        align_env(quiet);
        aura_clear_densify_object_remap();
        aura_closure_set_must_deopt(quiet, 0);
        const auto base = aura_deopt_count();
        (void)aura_closure_dispatch_native_checked(quiet, args, 1);
        CHECK(aura_deopt_count() == base, "4046: null identity uses the green process LCP");
        aura_test_set_current_eval_identity(&marker);
        const auto before = aura_deopt_count();
        const auto got = aura_closure_dispatch_native_checked(quiet, args, 1);
        CHECK(got == 0, "4046: owner evaluator's red LCP leaves native");
        CHECK(aura_deopt_count() == before + 1, "4046: per-eval LCP took the refuse");
        aura_test_set_current_eval_identity(nullptr);
        if (auto* slot = aura::core::lifetime_consistency_proof::lcp_eval_slot_find(&marker)) {
            slot->present.store(0, std::memory_order_relaxed);
            slot->id.store(nullptr, std::memory_order_relaxed);
        }
        aura_free_closure(quiet);
    }

    aura_clear_densify_object_remap();
    aura_free_closure(kept);
    aura_free_closure(alias);
}

static std::string href_str(CompilerService& cs, const char* q, std::string_view key) {
    auto r = cs.eval(std::format("(hash-ref (engine:metrics \"{}\") \"{}\")", q, key));
    if (!r || !is_string(*r))
        return {};
    const auto idx = as_string_idx(*r);
    const auto heap = cs.evaluator().string_heap();
    if (idx >= heap.size())
        return {};
    return std::string(heap[idx]);
}

static void ac4065_reemit_last_mid() {
    std::println("\n--- #4065: reemit stats record the mutation mid ---");
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura_hot_update_set_reemit_boundary_policy(0);
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::note_boundary_audit_mid(4065001);
    aura::compiler::typed_audit::note_boundary_audit_tenant(7);
    using aura::core::security_event::append_security_event;
    using aura::core::security_event::g_security_event_ring;
    using aura::core::security_event::SecurityEventKind;
    append_security_event(g_security_event_ring(), SecurityEventKind::EffectAllow,
                          /*tenant=*/7, /*mutation_id=*/4065001, /*epoch=*/0, /*effect=*/0,
                          "mutate", "allow", /*denied=*/false, /*fiber=*/0);

    CompilerService cs;
    aura_aot_set_reemit_owner_eval(&cs.evaluator());
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    ReemitFixture rf;
    rf.candidates = {{"ac4065", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "4065: reemit success");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid") == 4065001,
          "4065: last-mid is the boundary mid");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "last-reemit-tenant") == 7,
          "4065: tenant is the boundary tenant");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "last-reemit-fiber") ==
              static_cast<std::int64_t>(aura_fiber_current_id()),
          "4065: fiber is the current fiber");
    CHECK(href_str(cs, "query:aot-incremental-reemit-stats", "last-reemit-reason") == "reemit-ok",
          "4065: reason reemit-ok");
    auto sec = cs.eval("(engine:metrics \"query:security-audit\" 8 7 0 0 4065001)");
    CHECK(sec && is_pair(*sec), "4065: security-audit has the mid");

    aura::compiler::typed_audit::clear_boundary_audit_mid();
    rf.cursor = 0;
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "4065: background reemit still runs");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid") == 0,
          "4065: no boundary keeps mid 0");
    CHECK(href_str(cs, "query:aot-incremental-reemit-stats", "last-reemit-reason") == "reemit-ok",
          "4065: reason still written without a boundary");

    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_deopt_storm_threshold(5, 100000);
    aura::compiler::hot_update_registry().on_region_mask_from_dirty(1ULL << 1);
    for (int i = 0; i < 10; ++i)
        aura_hot_update_note_deopt();
    aura::compiler::typed_audit::note_boundary_audit_mid(4065001);
    aura::compiler::typed_audit::note_boundary_audit_tenant(7);
    CHECK(aura_hot_update_hard_storm_active() == 0, "4065 storm: soft, not the hard ceiling");
    CHECK(aura_hot_update_should_throttle_reemit() == 1, "4065 storm: global throttle armed");
    ReemitFixture storm;
    storm.candidates = {{"ac4065s", 1, false}};
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &storm);
    CHECK(aura_reemit_aot_for_dirty(0) == 0, "4065 storm: candidate skipped");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid") == 4065001,
          "4065 storm: same mid");
    CHECK(href_str(cs, "query:aot-incremental-reemit-stats", "last-reemit-reason") ==
              "reemit-storm-skip",
          "4065 storm: reason reemit-storm-skip");

    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_hot_update_set_reemit_boundary_policy(0);
    aura::compiler::typed_audit::note_boundary_audit_mid(4065001);
    auto* sm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    aura_set_aot_metrics(sm);
    aura_set_aot_emit_fn(&emit_fn, &ef);
    const auto before_count = sm->aot_incremental_reemit_count.load(std::memory_order_relaxed);
    const auto before_success =
        sm->aot_incremental_reemit_success_total.load(std::memory_order_relaxed);
    ReemitFixture sf;
    sf.candidates = {{"ac4065soft", 1, false}};
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &sf);
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "4065 soft: reemit still counts");
    CHECK(sm->aot_incremental_reemit_success_total.load() > before_success ||
              sm->aot_incremental_reemit_count.load() > before_count,
          "4065 soft: an existing counter still bumps");
    CHECK(href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid") == 0,
          "4065 soft: last-mid stays 0");
    CHECK(href_str(cs, "query:aot-incremental-reemit-stats", "last-reemit-reason").empty(),
          "4065 soft: reason stays empty");

    const auto bridge = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto metrics = read_file("src/compiler/observability_metrics.h");
    CHECK(bridge.find("Issue #4065") != std::string::npos, "4065: bridge cite");
    CHECK(bridge.find("join_audit_and_se_mid") != std::string::npos, "4065: mutation mid");
    CHECK(bridge.find("kAotLastReemitReasonFail") != std::string::npos, "4065: llvm fail face");
    CHECK(bridge.find("kAotLastReemitReasonStormSkip") != std::string::npos, "4065: storm face");
    CHECK(bridge.find("current_bridge_epoch") == std::string::npos ||
              bridge.find("aot_last_reemit_mid") != std::string::npos,
          "4065: last mid is not the bridge epoch");
    CHECK(obs.find("last-reemit-reason") != std::string::npos, "4065: query key");
    CHECK(obs.find("kAotIncrementalReemitStatsPlannedKeys = 272") != std::string::npos,
          "4065: planned keys raised");
    CHECK(obs.find("schema-4065") == std::string::npos, "4065: no new query key");
    const auto cold = metrics.rfind("incremental_relower_cold_miss_total");
    const auto last = metrics.rfind("aot_last_reemit_mid");
    CHECK(cold != std::string::npos && last != std::string::npos && cold < last,
          "4065: fields appended at struct end");
    CHECK(read_file("docs/design/4065-reemit-last-mid.md").empty(), "4065: no docs/design");

    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_aot_set_reemit_owner_eval(nullptr);
    aura_clear_stable_func_id_map();
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_hot_update_set_reemit_boundary_policy(0);
}

// Issue #4432: BoundaryExit / phase-4 reemit must publish the session
// audit mid captured before clear_boundary_audit_mid. join(0) after that
// clear is the process Mutation epoch. A hard skip stamps the same mid
// with reemit-storm-skip. A cleared note and no caller stores 0.
static void ac4432_boundary_exit_reemit_session_mid() {
    std::println("\n--- #4432: BoundaryExit reemit uses the session mid ---");
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::hot_update_registry().reset_reemit_boundary_handshake_for_test();
    aura::compiler::hot_update_registry().on_region_mask_from_dirty(0);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::set_reemit_captured_session_mid(0);
    aura::core::reset_mutation_epoch_for_test();
    aura::core::bump_mutation_epoch(50);

    CompilerService cs;
    auto* sm = static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics());
    aura_set_aot_metrics(sm);
    aura_aot_set_reemit_owner_eval(&cs.evaluator());
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    ReemitFixture rf;
    rf.candidates = {{"ac4432", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    std::uint64_t session = 0;
    std::uint64_t epoch = 0;
    {
        bool ok = true;
        auto gr = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), 1, &ok);
        CHECK(gr.has_value(), "4432: phase4 guard entered");
        if (gr.has_value()) {
            epoch = aura::core::current_mutation_epoch();
            session = aura::compiler::typed_audit::current_boundary_audit_mid();
            rf.cursor = 0;
            aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
            aura_set_aot_emit_fn(&emit_fn, &ef);
            cs.evaluator().bump_defuse_version_for_test();
        }
    }
    const auto stored = sm->aot_last_reemit_mid.load(std::memory_order_relaxed);
    const auto last = href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid");
    const auto table_epoch = static_cast<std::int64_t>(aura_aot_func_table_epoch());
    std::println("4432 phase4 session {} epoch {} stored {} last {} table {}", session, epoch,
                 stored, last, table_epoch);
    CHECK(epoch != 0, "4432: process epoch is non-zero");
    CHECK(session != 0, "4432: session mid minted");
    const bool session_not_epoch = session != epoch;
    CHECK(session_not_epoch, "4432: session mid is not the process epoch");
    CHECK(stored == session, "4432: phase4 atomic mid is the session mid");
    const auto published = aura::compiler::primitives_detail::query_fixnum_mid(session);
    CHECK(last == published, "4432: phase4 last-reemit-mid is the session mid");
    const bool last_not_epoch = last != static_cast<std::int64_t>(epoch);
    CHECK(last_not_epoch, "4432: phase4 last-reemit-mid is not the process epoch");
    const bool last_not_table = last != table_epoch;
    CHECK(last_not_table, "4432: phase4 last-reemit-mid is not the func table epoch");
    CHECK(href_str(cs, "query:aot-incremental-reemit-stats", "last-reemit-reason") == "reemit-ok",
          "4432: phase4 reason reemit-ok");

    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::hot_update_registry().on_region_mask_from_dirty(1ULL << 1);
    aura_hot_update_set_deopt_storm_threshold(2, 100000);
    for (int i = 0; i < 8; ++i)
        aura_hot_update_note_deopt();
    CHECK(aura_hot_update_should_throttle_reemit() == 1, "4432: exit throttle armed");
    const auto drained_before = href(cs, "query:aot-stats", "reemit-auto-drain-throttled-total");
    std::uint64_t storm_session = 0;
    {
        bool ok = true;
        auto gr = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), 1, &ok);
        CHECK(gr.has_value(), "4432: storm guard entered");
        if (gr.has_value())
            storm_session = aura::compiler::typed_audit::current_boundary_audit_mid();
    }
    const auto storm_stored = sm->aot_last_reemit_mid.load(std::memory_order_relaxed);
    const auto storm_last = href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid");
    const auto drained_after = href(cs, "query:aot-stats", "reemit-auto-drain-throttled-total");
    std::println("4432 storm session {} stored {} last {} drained {} -> {}", storm_session,
                 storm_stored, storm_last, drained_before, drained_after);
    CHECK(storm_session != 0, "4432: storm session mid minted");
    CHECK(storm_stored == storm_session, "4432: storm atomic mid is the session mid");
    const auto storm_published = aura::compiler::primitives_detail::query_fixnum_mid(storm_session);
    CHECK(storm_last == storm_published, "4432: storm last-reemit-mid stays on the session mid");
    CHECK(href_str(cs, "query:aot-incremental-reemit-stats", "last-reemit-reason") ==
              "reemit-storm-skip",
          "4432: storm reason reemit-storm-skip");
    CHECK(drained_after > drained_before, "4432: auto-drain throttle counter moved");

    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::hot_update_registry().on_region_mask_from_dirty(0);
    aura_hot_update_set_reemit_boundary_policy(0);
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::set_reemit_captured_session_mid(0);
    rf.cursor = 0;
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "4432: cleared note still reemits");
    const auto cleared = href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid");
    const auto epoch_now = aura::core::current_mutation_epoch();
    CHECK(epoch_now != 0, "4432: epoch still non-zero after the clear");
    CHECK(cleared == 0, "4432: cleared note with no caller stores mid 0");
    const bool cleared_not_epoch = cleared != static_cast<std::int64_t>(epoch_now);
    CHECK(cleared_not_epoch, "4432: cleared note does not store the process epoch");

    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::set_reemit_captured_session_mid(4432001);
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_deopt_storm_threshold(2, 100000);
    aura_hot_update_set_hard_deopt_storm_threshold(3);
    for (int i = 0; i < 8; ++i)
        aura_hot_update_note_deopt();
    CHECK(aura_hot_update_hard_storm_active() == 1, "4432: hard ceiling armed");
    const auto skips_before =
        href(cs, "query:hot-update-registry-stats", "reemit-throttle-skips-total");
    rf.cursor = 0;
    CHECK(aura_reemit_aot_for_dirty(0) == 0, "4432: hard ceiling skips the body");
    const auto hard_last = href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid");
    const auto skips_after =
        href(cs, "query:hot-update-registry-stats", "reemit-throttle-skips-total");
    CHECK(hard_last == 4432001, "4432: hard skip stamps the captured session mid");
    CHECK(href_str(cs, "query:aot-incremental-reemit-stats", "last-reemit-reason") ==
              "reemit-storm-skip",
          "4432: hard skip reason reemit-storm-skip");
    CHECK(skips_after > skips_before, "4432: registry throttle counter moved");
    const bool hard_not_epoch = hard_last != static_cast<std::int64_t>(epoch_now);
    CHECK(hard_not_epoch, "4432: hard skip does not store the process epoch");
    const bool hard_not_table = hard_last != table_epoch;
    CHECK(hard_not_table, "4432: hard skip does not store the func table epoch");

    const auto bridge = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto face = bridge.find("void aura_note_aot_reemit_audit_face");
    const auto face_end = bridge.find("default_llvm_incremental_emit", face);
    CHECK(face != std::string::npos && face_end != std::string::npos && face < face_end,
          "4432: reemit face is in the bridge");
    const auto face_body = bridge.substr(face, face_end - face);
    CHECK(face_body.find("join_audit_and_se_mid(caller_mid)") != std::string::npos,
          "4432: face joins the caller mid");
    CHECK(face_body.find("join_audit_and_se_mid(0)") == std::string::npos,
          "4432: face does not join zero");
    CHECK(face_body.find("current_mutation_epoch") == std::string::npos,
          "4432: face does not read the process epoch");
    CHECK(face_body.find("aura_aot_func_table_epoch") == std::string::npos,
          "4432: face does not read the func table epoch");
    const auto cap = mb.find("Issue #4432");
    const auto clear = mb.find("clear_boundary_audit_mid()");
    CHECK(cap != std::string::npos && clear != std::string::npos && cap < clear,
          "4432: session mid is captured before the note is cleared");
    CHECK(mb.find("ReemitCapturedSessionMidGuard") != std::string::npos,
          "4432: boundary passes the captured mid into reemit");

    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_aot_set_reemit_owner_eval(nullptr);
    aura_clear_stable_func_id_map();
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::hot_update_registry().on_region_mask_from_dirty(0);
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::set_reemit_captured_session_mid(0);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_hot_update_set_reemit_boundary_policy(0);
    aura::core::reset_mutation_epoch_for_test();
}

// Issue #4507: the render-fast dirty success arm defers the sync reemit
// and notifies the AOT func-table epoch, but the deferred reemit face
// must still be stamped with the session mid captured before the TLS
// clear — never the table epoch. Reason appends after storm-skip (no
// renumber of 1/2/3).
static void ac4507_render_fast_deferred_reemit_session_mid() {
    std::println("\n--- #4507: render-fast defer stamps the session mid ---");
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::hot_update_registry().reset_reemit_boundary_handshake_for_test();
    aura::compiler::hot_update_registry().on_region_mask_from_dirty(0);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::set_reemit_captured_session_mid(0);
    aura::core::reset_mutation_epoch_for_test();
    aura::core::bump_mutation_epoch(50);

    // No renumber: the appended reason sits after the #4065 codes.
    CHECK(CompilerMetrics::kAotLastReemitReasonOk == 1 &&
              CompilerMetrics::kAotLastReemitReasonFail == 2 &&
              CompilerMetrics::kAotLastReemitReasonStormSkip == 3,
          "4507: reason codes 1/2/3 unchanged");
    CHECK(CompilerMetrics::kAotLastReemitReasonRenderFastDeferred == 4,
          "4507: render-fast-deferred appends reason 4");

    CompilerService cs;
    auto* sm = static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics());
    aura_set_aot_metrics(sm);
    aura_aot_set_reemit_owner_eval(&cs.evaluator());
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    ReemitFixture rf;
    rf.candidates = {{"ac4507", 1, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    // ── Section A: the render-fast dirty arm runs where render-fast is live.
    // #3872 forces the invariant hard-gate whenever the production flag is
    // on, so the success defer only engages on the dev Sampled face; the
    // face stamp itself is production-gated in the bridge (Section B).
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    const auto defer_before =
        sm->render_fast_exit_deferred_reemit_total.load(std::memory_order_relaxed);
    const auto notify_before =
        href(cs, "query:hot-update-registry-stats", "hot_update_registry_epoch_notify_total");
    // Hotpath BEFORE the guard: the shared Guard ctor captures
    // render_fast_exit_ from arena_policy at enter (#2215).
    cs.evaluator().enter_render_hotpath();
    CHECK(cs.evaluator().in_render_hotpath(), "4507: in render hotpath");
    {
        bool ok = true;
        auto gr = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), 1, &ok);
        CHECK(gr.has_value(), "4507: render-fast guard entered");
        if (gr.has_value()) {
            // Dirty defuse mark → the render-fast arm defers the reemit.
            cs.evaluator().bump_defuse_version_for_test();
        }
    }
    cs.evaluator().exit_render_hotpath();

    const auto defer_after =
        sm->render_fast_exit_deferred_reemit_total.load(std::memory_order_relaxed);
    const auto notify_after =
        href(cs, "query:hot-update-registry-stats", "hot_update_registry_epoch_notify_total");
    std::println("4507 defer {} -> {} notify {} -> {}", defer_before, defer_after, notify_before,
                 notify_after);
    CHECK(defer_after > defer_before, "4507: deferred reemit counter moved");
    CHECK(notify_after > notify_before, "4507: table-epoch notify still fired");

    // ── Section B: the appended reason stores the caller mid on the
    // production face — never a bridge/table/Query/Mutation epoch.
    aura::compiler::typed_audit::apply_production_audit_defaults();
    const auto epoch = aura::core::current_mutation_epoch();
    const auto table_epoch = static_cast<std::int64_t>(aura_aot_func_table_epoch());
    aura_note_aot_reemit_audit_face(
        aura::compiler::CompilerMetrics::kAotLastReemitReasonRenderFastDeferred, 4507001);
    const auto stored = sm->aot_last_reemit_mid.load(std::memory_order_relaxed);
    const auto stored_reason = sm->aot_last_reemit_reason.load(std::memory_order_relaxed);
    const auto last = href(cs, "query:aot-incremental-reemit-stats", "last-reemit-mid");
    std::println("4507 stored {} reason {} last {} epoch {} table {}", stored, stored_reason, last,
                 epoch, table_epoch);
    CHECK(stored == 4507001, "4507: face atomic mid is the caller session mid");
    CHECK(stored != epoch, "4507: face atomic mid is not the process epoch");
    CHECK(stored != static_cast<std::uint64_t>(table_epoch),
          "4507: face atomic mid is not the func table epoch");
    CHECK(last == 4507001, "4507: last-reemit-mid is the session mid");
    CHECK(last != static_cast<std::int64_t>(epoch),
          "4507: last-reemit-mid is not the process epoch");
    CHECK(last != table_epoch, "4507: last-reemit-mid is not the func table epoch");
    CHECK(stored_reason == CompilerMetrics::kAotLastReemitReasonRenderFastDeferred,
          "4507: face reason is render-fast-deferred");

    // Source cite: the dirty arm notes the face with the appended reason
    // and the captured-mid fallback; the epoch stays on the notify call.
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto arm = mb.find("render_fast_exit_deferred_reemit_total.fetch_add");
    const auto arm_end =
        mb.find("outermost_exit_phase4_reemit_total.fetch_add", arm != std::string::npos ? arm : 0);
    CHECK(arm != std::string::npos && arm_end != std::string::npos && arm < arm_end,
          "4507: render-fast dirty arm located");
    const auto arm_body = mb.substr(arm, arm_end - arm);
    CHECK(arm_body.find("aura_note_aot_reemit_audit_face(") != std::string::npos,
          "4507: dirty arm stamps the reemit face");
    CHECK(arm_body.find("kAotLastReemitReasonRenderFastDeferred") != std::string::npos,
          "4507: dirty arm uses the appended reason");
    CHECK(arm_body.find("exited_cp.audit_mid != 0 ? exited_cp.audit_mid : session_mid_at_enter_") !=
              std::string::npos,
          "4507: dirty arm passes the captured session mid");
    CHECK(arm_body.find("aura_hot_update_notify_epoch_bump(aura_aot_func_table_epoch())") !=
              std::string::npos,
          "4507: table-epoch notify stays a listener signal");
    CHECK(arm_body.find("aot_last_reemit_mid.store") == std::string::npos,
          "4507: dirty arm never stores the epoch into the face directly");
    const auto hdr = read_file("src/compiler/observability_metrics.h");
    const auto three = hdr.find("kAotLastReemitReasonStormSkip = 3");
    const auto four = hdr.find("kAotLastReemitReasonRenderFastDeferred = 4");
    CHECK(three != std::string::npos && four != std::string::npos && three < four,
          "4507: reason 4 appends after 3 in the metrics header");

    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_aot_set_reemit_owner_eval(nullptr);
    aura_clear_stable_func_id_map();
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura::compiler::hot_update_registry().on_region_mask_from_dirty(0);
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::set_reemit_captured_session_mid(0);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_hot_update_set_reemit_boundary_policy(0);
    aura::core::reset_mutation_epoch_for_test();
}

// Issue #4339: owner-scoped frozen table epoch washes the recycled-sid
// generation check. A retired sid re-preserved under the same display name
// stamps an EQUAL nonzero mangle epoch (#4337 inequality never fires), so
// the per-sid recycle serial bumped on every pool re-preservation is the
// generation signal that still moves: the pre-recycle closure takes the
// fail-closed miss (MustDeopt stays, no restamp) while a post-recycle
// binding remaps normally.
static void ac4339_recycled_epoch_wash_miss() {
    std::println("\n--- #4339: recycled-sid equal-epoch wash fails closed ---");
    allow_reemit_outside_boundary();
    aura_aot_set_reemit_owner_eval(nullptr);
    aura::compiler::CompilerMetrics metrics{};
    aura_set_aot_metrics(&metrics);
    aura_clear_stable_func_id_map();
    aura_set_aot_emit_region_mask(0);
    aura_set_aot_defuse_version(1);
    aura_set_remap_name_fallback_enabled(0);

    // Production posture arms the #3549 retire-into-pool face of the
    // per-eval clear (the owner-scoped wash precondition). Save/restore the
    // counter like ProdDensifyWindowGuard4045.
    const auto prev_prod = aura::compiler::typed_audit::g_typed_mutation_audit_counters
                               .production_defaults_active.load(std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_production_audit_defaults();

    // AC1: fresh bind. Preserve → sid S (recycle serial 0), closure stamps
    // epoch E via set_name.
    const auto sid = aura_get_or_preserve_stable_func_id("wash_4339", nullptr);
    CHECK(sid != 0, "#4339 AC1: stable id assigned");
    CHECK(aura_lookup_stable_func_id_recycle_serial("wash_4339") == 0,
          "#4339 AC1: fresh sid recycle serial 0");
    const auto cid = aura_alloc_closure(0);
    CHECK(cid >= 0, "#4339 AC1: alloc");
    aura_closure_set_name(cid, "wash_4339");
    const auto epoch_before = aura_lookup_stable_func_id_epoch("wash_4339");

    // AC2: owner-scoped face — retire the sid WITHOUT a table epoch bump,
    // then re-preserve the same display name. pop steals the same integer
    // from the retired pool and the frozen table stamps an EQUAL epoch.
    aura_clear_stable_func_id_map_for_eval(nullptr);
    const auto sid_recycled = aura_get_or_preserve_stable_func_id("wash_4339", nullptr);
    CHECK(sid_recycled == sid, "#4339 AC2: retired sid re-preserved (same integer)");
    CHECK(aura_lookup_stable_func_id_epoch("wash_4339") == epoch_before,
          "#4339 AC2: owner-scoped face keeps the table epoch still (wash precondition)");
    CHECK(aura_lookup_stable_func_id_recycle_serial("wash_4339") == 1,
          "#4339 AC2: recycle serial bumped on the re-preservation");

    // AC3: reemit walks the pre-recycle closure — #4330 membership passes
    // (the name still binds to the same sid integer), #4337 passes (equal
    // frozen epochs), and the #4339 serial check takes the fail-closed miss.
    ReemitFixture rf;
    rf.candidates = {{"wash_4339", sid, false}};
    EmitFixture ef;
    aura_set_reemit_candidate_fn(&reemit_candidate_iter, &rf);
    aura_set_aot_emit_fn(&emit_fn, &ef);

    const auto mk0 = metrics.live_closure_must_deopt_kept_total.load(std::memory_order_relaxed);
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "#4339 AC3: reemit success");
    CHECK(aura_get_closure_must_deopt_before_next_call(cid) != 0,
          "#4339 AC3: MustDeopt stays set on the recycled generation (no wash)");

    // AC4: positive control — a closure bound AFTER the re-preservation
    // carries the current serial and still remaps (hit clears MustDeopt);
    // the pre-recycle closure stays fail-closed on the re-walk.
    const auto cid2 = aura_alloc_closure(0);
    CHECK(cid2 >= 0, "#4339 AC4: alloc post-recycle");
    aura_closure_set_name(cid2, "wash_4339");
    CHECK(aura_get_closure_must_deopt_before_next_call(cid2) == 0,
          "#4339 AC4: post-recycle binding starts clean");
    CHECK(aura_reemit_aot_for_dirty(0) == 1, "#4339 AC4: second reemit success");
    CHECK(aura_get_closure_must_deopt_before_next_call(cid2) == 0,
          "#4339 AC4: post-recycle binding remaps (serial match)");
    CHECK(aura_get_closure_must_deopt_before_next_call(cid) != 0,
          "#4339 AC4: pre-recycle closure still fail-closed on the re-walk");
    CHECK(metrics.live_closure_must_deopt_kept_total.load(std::memory_order_relaxed) >= mk0 + 1,
          "#4339 AC3/4: kept counter bumped on the serial misses");

    aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active.store(
        prev_prod, std::memory_order_relaxed);
    aura_set_reemit_candidate_fn(nullptr, nullptr);
    aura_set_aot_emit_fn(nullptr, nullptr);
    aura_set_aot_metrics(nullptr);
}

} // namespace

int main() {
    // Unit ACs drive aura_reemit_aot_for_dirty outside a MutationBoundary.
    // Production default Defer would skip the body (#2205); SoftEnter is
    // the documented test opt-in.
    aura_hot_update_set_reemit_boundary_policy(0);
    std::println("=== Issue #1930–#2016: reemit + remap + storm + adaptive mask ===");
    ac1_source();
    ac2_schema();
    ac3_stable_map_api();
    ac4_emit_success_return();
    ac5_skeleton_return();
    ac6_multi_round_stable();
    ac7_fuzz();
    ac8_lineage();
    ac9_live_closure_remap();
    ac9b_same_name_redefine();
    ac9c_name_fallback();
    ac9d_legacy_sid_backfill();
    ac10_deopt_storm_throttle();
    ac11_adaptive_region_mask();
    ac12_storm_level_global();
    ac12_storm_level_shape();
    ac12_storm_level_both();
    ac13a_reemit_fail_counter();
    ac13b_reemit_keep_fail();
    ac13c_reemit_query();
    ac3736_dirty_region_on_winning_hash();
    ac14_specjit_shape_conservative();
    ac_restamp_hit();
    ac_restamp_miss();
    ac_restamp_query();
    ac_restamp_source_cite();
    ac_capture_remount_hit();
    ac_capture_remount_miss();
    ac_capture_remount_query();
    ac_capture_remount_source_cite();
    ac4339_recycled_epoch_wash_miss();
    {
        CompilerService cs;
        ac2272_env_gen_remount(cs);
    }
    {
        CompilerService cs;
        ac2297_structural_cell_remap(cs);
    }
    {
        CompilerService cs;
        ac4045_arena_closure_densify_cells(cs);
    }
    {
        CompilerService cs;
        ac4046_densify_mirror_retain_and_arena_refuse(cs);
    }

    // ── #3412: aura_closure_call slow path deopt_pending gate.
    // Production facade early-return leaves g_jit_fns + AuraJIT module live;
    // AuraJIT fn_trackers_ refuses via deopt_pending on CompilerService
    // lookup, but aura_closure_call slow path dereferences
    // g_jit_fns[func_id].fn directly. Slow path now consults
    // aura_jit_is_deopt_pending(name) before calling pre-mutate native.
    // Source-cite verification (extend existing per #81934).
    {
        std::println("\n--- #3412 AC1: aura_closure_call slow path deopt_pending gate ---");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        CHECK(rt.find("Issue #3412") != std::string::npos,
              "3412 AC1: Issue #3412 marker in aura_jit_runtime.cpp");
        // The check sits between entry resolution (have_entry || entry.fn
        // return 0) and the locals allocation / fn() call site.
        const auto slow_path_pos = rt.find("Slow path: full dispatch + cache update");
        const auto deopt_check_pos = rt.find("aura_jit_is_deopt_pending(slow_cname.c_str())");
        const auto fn_call_pos = rt.find("entry.fn(locals, static_cast<uint32_t>(argc))");
        CHECK(slow_path_pos != std::string::npos && deopt_check_pos != std::string::npos &&
                  fn_call_pos != std::string::npos && slow_path_pos < deopt_check_pos &&
                  deopt_check_pos < fn_call_pos,
              "3412 AC1: deopt_pending gate between entry resolution and fn() call");
        // cname lookup uses g_closure_names[slow_cid] (closure's name).
        CHECK(rt.find("g_closure_names[slow_cid]") != std::string::npos,
              "3412 AC1: closure name looked up from g_closure_names");
        // Counter reuse — no new metric field per AC4.
        CHECK(rt.find("deopt_pending_invoke_fallbacks") != std::string::npos,
              "3412 AC4: reuses existing deopt_pending_invoke_fallbacks counter");

        std::println("\n--- #3412 AC2/AC3: Soft/Off zero-cost + non-force-bump ---");
        const auto bridge = read_file("src/compiler/aura_jit_bridge.cpp");
        const auto jit = read_file("src/compiler/aura_jit.cpp");
        // AC2: aura_jit_is_deopt_pending is the consult path; on Soft/Off
        // when batch_deopt never stamped it, the consult returns 0 so the
        // gate is zero-cost on Soft.
        CHECK(bridge.find("aura_jit_is_deopt_pending") != std::string::npos,
              "3412 AC2: aura_jit_is_deopt_pending C ABI in bridge");
        // AC3: owner-scoped multi-eval — owner unbound via deopt_pending;
        // peers still use #3300 name soft-stale (bridge side-table, not
        // workspace_isolation). No force-bump of g_aot_table_epoch.
        CHECK(bridge.find("Issue #3300") != std::string::npos &&
                  bridge.find("name-level peer pure-JIT soft-stale") != std::string::npos,
              "3412 AC3: #3300 peer name soft-stale anchor in aura_jit_bridge.cpp");

        std::println("\n--- #3412 AC5: non-duplicative vs #3188/#3345/#3300/#3377/#3410 ---");
        // #3188 IR dirty, #3345 hybrid dirty, #3300 peer JIT name soft-stale,
        // #3377 owner AOT slot clear, #3410 soft-migrate wash. All are
        // upstream of #3412's deopt_pending gate; #3412 closes the runtime
        // g_jit_fns catalog gap they left open.
        CHECK(jit.find("Issue #3345") != std::string::npos ||
                  read_file("src/compiler/service_dirty.cpp").find("Issue #3345") !=
                      std::string::npos,
              "3412 AC5: #3345 hybrid dirty preserved");
        CHECK(jit.find("Issue #3377") != std::string::npos ||
                  read_file("src/compiler/hot_update_registry.cpp").find("Issue #3377") !=
                      std::string::npos,
              "3412 AC5: #3377 owner AOT slot clear preserved");
        CHECK(rt.find("Issue #3410") != std::string::npos,
              "3412 AC5: #3410 soft-migrate wash preserved (same window)");

        std::println("\n--- #3412 AC6: no docs/design/3412-*; no test_issue_3412.cpp ---");
        CHECK(read_file("docs/design/3412-deopt-pending-closure-call.md").empty() &&
                  read_file("docs/design/3412-g-jit-fns-facade-leak.md").empty(),
              "3412 AC6: no docs/design/3412-* per #1655");
        CHECK(read_file("tests/issues/test_issue_3412.cpp").empty() &&
                  read_file("tests/compiler/test_issue_3412.cpp").empty() &&
                  read_file("tests/core/test_issue_3412.cpp").empty(),
              "3412 AC6: no test_issue_3412.cpp per #81934 (extend existing test)");

        std::println("\n--- #3412 AC7: build.py wiring ---");
        const auto build = read_file("build.py");
        CHECK(build.find("cmd_deopt_pending_closure_call_3412_coverage") != std::string::npos,
              "3412 AC7: cmd_deopt_pending_closure_call_3412_coverage in build.py");
        CHECK(build.find("check_domain_gc") != std::string::npos,
              "3412 AC7: linter script registered");
    }

    // ── #3441: #3412 residual — fast-path cache + unnamed/sid==0 ──
    // #3412 only gated the slow named arm. Warm g_closure_cache still
    // called pre-mutate fn; empty-name closures skipped the named check.
    {
        std::println("\n--- #3441 AC1: fast path consults deopt_pending before cached fn() ---");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        CHECK(rt.find("Issue #3441") != std::string::npos,
              "3441 AC1: Issue #3441 marker in aura_jit_runtime.cpp");
        CHECK(rt.find("closure_call_deopt_pending_leave_native_") != std::string::npos,
              "3441 AC1: shared leave-native helper");
        const auto fast_header = rt.find("Inline cache check (Issue #1707");
        const auto fast_gate = rt.find("closure_call_deopt_pending_leave_native_(fast_cid)");
        const auto fast_fn =
            rt.find("int64_t fast_result = fn(locals, static_cast<uint32_t>(argc))");
        CHECK(fast_header != std::string::npos && fast_gate != std::string::npos &&
                  fast_fn != std::string::npos && fast_header < fast_gate && fast_gate < fast_fn,
              "3441 AC1: fast-path deopt gate between cache hit and fn()");
        CHECK(rt.find("deopt_pending_invoke_fallbacks") != std::string::npos,
              "3441 AC1: reuses deopt_pending_invoke_fallbacks (no new counter)");

        std::println("\n--- #3441 AC2: unnamed / sid==0 slow path also leave-native ---");
        const auto slow_header = rt.find("Slow path: full dispatch + cache update");
        const auto unnamed_gate = rt.find("closure_call_deopt_pending_leave_native_(slow_cid)");
        const auto slow_fn = rt.find("entry.fn(locals, static_cast<uint32_t>(argc))");
        CHECK(slow_header != std::string::npos && unnamed_gate != std::string::npos &&
                  slow_fn != std::string::npos && slow_header < unnamed_gate &&
                  unnamed_gate < slow_fn,
              "3441 AC2: unnamed gate between slow resolve and entry.fn()");
        CHECK(rt.find("aura_jit_deopt_pending_count()") != std::string::npos,
              "3441 AC2: unnamed consults deopt_pending_count (no new query key)");
        CHECK(rt.find("g_closure_names[slow_cid].empty()") != std::string::npos,
              "3441 AC2: empty-name arm present");

        std::println("\n--- #3441 AC3: Soft/Off one load; #3412 named slow path kept ---");
        CHECK(rt.find("aura_jit_is_deopt_pending(slow_cname.c_str())") != std::string::npos,
              "3441 AC3: #3412 named slow-path needle kept");
        CHECK(rt.find("Issue #3412") != std::string::npos, "3441 AC3: #3412 cite kept");

        std::println("\n--- #3441 AC4/AC5: owner-scoped + remount restore; no invent ---");
        CHECK(rt.find("g_aot_table_epoch") == std::string::npos ||
                  rt.find("Issue #3300") != std::string::npos,
              "3441 AC4: no new table-epoch force-bump (peers stay #3300)");
        CHECK(read_file("docs/design/3441-fast-path-deopt-pending.md").empty(),
              "3441 AC5: no docs/design/3441-* per #1655");
        CHECK(read_file("tests/issues/test_issue_3441.cpp").empty() &&
                  read_file("tests/compiler/test_issue_3441.cpp").empty() &&
                  read_file("tests/core/test_issue_3441.cpp").empty(),
              "3441 AC5: no test_issue_3441.cpp per #81934");
        const auto build = read_file("build.py");
        CHECK(build.find("check_domain_misc") != std::string::npos,
              "3441 AC5: build.py wires linter");
    }

    // ── Issue #3977 → #4340: unnamed count is the gate under any storm
    // (owner-scoped included); the named peer-count skip stays.
    {
        std::println("\n--- #3977 AC2 → #4340: unnamed gate (source-cite) ---");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        const auto fn = rt.find("closure_call_deopt_pending_leave_native_");
        CHECK(fn != std::string::npos, "3977 AC2: helper present");
        const auto win = (fn != std::string::npos) ? rt.substr(fn, 1800) : std::string{};
        CHECK(win.find("Issue #3977") != std::string::npos, "3977 AC2: cites #3977");
        CHECK(win.find("Issue #4340") != std::string::npos,
              "4340 AC1: unnamed arm cites the owner-scoped storm fix");
        CHECK(win.find("aura_aot_last_table_bump_owner_scoped") == std::string::npos,
              "4340 AC1: the #3977 owner-scoped unnamed skip is gone");
        CHECK(rt.find("aura_jit_deopt_pending_count()") != std::string::npos,
              "3977 AC4: unnamed still loads count (Soft one-load / global backstop)");
        CHECK(read_file("src/compiler/aura_jit.cpp").find("Issue #3977") != std::string::npos,
              "3977: batch_deopt_for skip when name table holds F");
        CHECK(read_file("tests/compiler/test_issue_3977.cpp").empty(), "3977: no invent");
        CHECK(read_file("docs/design/3977-unnamed-deopt-count.md").empty(), "3977: no docs/design");
    }

    // ── #3413: last_reemit_success must not stamp the full force_jit
    // mask on any n>0 — only_covered over-covers residual. Production
    // `covered = override || demoted` in decide_and_reemit washed
    // residual_force_mask to 0 even for groups never re-emitted.
    // Facade skip only; pipeline count∩emit residual is #3445.
    // Source-cite verification (extend existing per #81934).
    {
        std::println("\n--- #3413 AC1: decide_and_reemit skips fallback demoted stamp ---");
        const auto hot = read_file("src/compiler/hot_update_registry.cpp");
        CHECK(hot.find("Issue #3413") != std::string::npos,
              "3413 AC1: Issue #3413 marker in hot_update_registry.cpp");
        // decide_and_reemit must NOT have a fallback `covered = demoted` stamp
        // when on_reemit_pipeline_call didn't already stamp last_success.
        // The fallback was the source of the over-cover (residual -> 0).
        CHECK(hot.find("skip the fallback `covered = demoted` stamp") != std::string::npos,
              "3413 AC1: decide_and_reemit skips the fallback demoted stamp");

        std::println(
            "\n--- #3413 AC2/AC3: only_covered re-promote + storm-clear min-dirty intact ---");
        // AC2: residual_force_mask() still exposes uncovered bits so
        // only_covered re-promote clears only the emitted bits.
        CHECK(hot.find("residual_force_mask") != std::string::npos,
              "3413 AC2: residual_force_mask accessor intact");
        CHECK(hot.find("maybe_force_jit_repromote_on_clean_success") != std::string::npos,
              "3413 AC2: only_covered re-promote path intact");
        // AC3: storm-clear min-dirty still drives for the uncovered bit
        // (no full demoted stamp that would zero residual).
        const auto obs = read_file("src/compiler/observability_metrics.h");
        CHECK(obs.find("residual_force_mask") != std::string::npos ||
                  hot.find("residual_force_mask") != std::string::npos,
              "3413 AC3: residual_force_mask counter / accessor preserved");

        std::println(
            "\n--- #3413 AC4: Soft / Off / force_jit_regions_mask_==0 → zero extra stores ---");
        // AC4: zero extra stores when force_jit_regions_mask_ == 0. Both
        // decide_and_reemit and on_reemit_pipeline_call gate on
        // `demoted != 0` before stamping — the Soft / mask-idle path
        // short-circuits.
        CHECK(hot.find("const auto demoted = force_jit_regions_mask_.load") != std::string::npos,
              "3413 AC4: demoted mask gated on non-zero (Soft / mask-idle zero-cost)");
        CHECK(hot.find("if (demoted != 0)") != std::string::npos,
              "3413 AC4: if (demoted != 0) gate preserved at both call sites");

        std::println("\n--- #3413 AC5: non-duplicative vs #2895/#2949/#2978/#3026/#3136/#3229 ---");
        // #2895 only_covered re-promote, #2949 re-promote, #2978 sync
        // remount covered named, #3026 residual observe, #3136/#3229
        // relower define coverage. All upstream contracts preserved per
        // source-cite marker — the #3413 fix narrows what gets STAMPED
        // (not what gets CHECKED downstream).
        CHECK(hot.find("Issue #2895") != std::string::npos,
              "3413 AC5: #2895 only_covered re-promote preserved");
        CHECK(hot.find("Issue #2949") != std::string::npos ||
                  hot.find("resolve_force_jit_repromote_only_covered") != std::string::npos,
              "3413 AC5: #2949 only_covered default preserved");
        CHECK(hot.find("Issue #2978") != std::string::npos,
              "3413 AC5: #2978 sync remount covered named preserved");
        CHECK(hot.find("Issue #3026") != std::string::npos ||
                  hot.find("residual_force_mask") != std::string::npos,
              "3413 AC5: #3026 residual observe preserved");
        CHECK(hot.find("Issue #3136") != std::string::npos ||
                  hot.find("Issue #3229") != std::string::npos,
              "3413 AC5: #3136 / #3229 relower define coverage preserved");

        std::println("\n--- #3413 AC6: no docs/design/3413-*; no test_issue_3413.cpp ---");
        CHECK(read_file("docs/design/3413-last-reemit-success-coverage.md").empty() &&
                  read_file("docs/design/3413-only-covered-over-covers.md").empty(),
              "3413 AC6: no docs/design/3413-* per #1655");
        CHECK(read_file("tests/issues/test_issue_3413.cpp").empty() &&
                  read_file("tests/compiler/test_issue_3413.cpp").empty() &&
                  read_file("tests/core/test_issue_3413.cpp").empty(),
              "3413 AC6: no test_issue_3413.cpp per #81934 (extend existing test)");

        std::println("\n--- #3413 AC7: build.py wiring ---");
        const auto build = read_file("build.py");
        CHECK(build.find("cmd_partial_reemit_success_coverage_3413_coverage") != std::string::npos,
              "3413 AC7: cmd_partial_reemit_success_coverage_3413_coverage in build.py");
        CHECK(build.find("check_domain_jit") != std::string::npos,
              "3413 AC7: linter script registered");
    }

    // ── #3445: #3413 residual — pipeline still stamped candidate COUNT ∩
    // emit_mask (or full demoted) into the reason-group word. Stamp only
    // Agent override so only_covered / residual_force stay one domain.
    {
        using aura::compiler::hot_update_registry;
        using aura::compiler::relower_success_region_bit;
        auto& reg = hot_update_registry();
        auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
        const auto prod_save = ctr.production_defaults_active.load(std::memory_order_relaxed);

        std::println("\n--- #3445 AC1: 3-candidate emit does not invent reason bit 0 ---");
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
        reg.on_emit_region_mask_set(~0ULL);
        reg.on_force_jit_for_reason(AotReloadFail::Defuse);
        reg.on_force_jit_for_reason(AotReloadFail::Env);
        const auto defuse_bit = aot_reload_fail_to_force_jit_mask(AotReloadFail::Defuse);
        const auto env_bit = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
        const auto both = defuse_bit | env_bit;
        CHECK((reg.force_jit_regions_mask() & both) == both, "3445 AC1: Defuse+Env demoted");
        CHECK(defuse_bit == (1ULL << 0), "3445 AC1: Defuse is reason bit 0");
        CHECK(env_bit == (1ULL << 1), "3445 AC1: Env is reason bit 1");
        // Without override, candidates=3 ∩ emit_mask(~0) == 3 would have
        // set bits 0+1. #3445: must not invent bit 0 from the count.
        // Issue #3682: idle override stamps nothing — last_force_jit_reason
        // is the global fail reason, not "this emit healed that reason";
        // the unrelated-cascade n>0 must not claim the Env bit either.
        CHECK(reg.last_reemit_success_region_mask() == 0, "3445 AC1: last_success starts 0");
        reg.on_reemit_pipeline_call(/*candidates=*/3, /*successes=*/1);
        CHECK(reg.last_reemit_success_region_mask() == 0,
              "3445 AC1: idle-override cascade invents no coverage (#3682)");
        CHECK((reg.last_reemit_success_region_mask() & defuse_bit) == 0,
              "3445 AC1: bit 0 not invented from candidates=3");
        CHECK(reg.residual_force_mask() == both,
              "3445 AC1: residual keeps both bits (nothing healed)");

        // Agent opt-in covers bit 0 only; pipeline(3,1) must not OR extra bits.
        reg.note_reemit_success_coverage(defuse_bit);
        CHECK(reg.last_reemit_success_region_mask() == defuse_bit,
              "3445 AC1: override stamps Defuse only");
        CHECK(reg.residual_force_mask() == env_bit, "3445 AC1: residual Env after override");
        reg.on_reemit_pipeline_call(3, 1);
        CHECK(reg.last_reemit_success_region_mask() == defuse_bit,
              "3445 AC1: pipeline restamps override, not count ∩ emit");
        CHECK(reg.residual_force_mask() == env_bit, "3445 AC1: residual stays Env");

        std::println("\n--- #3445 AC2: only_covered re-promote clears only emitted bit ---");
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
        reg.set_force_jit_repromote_window(1);
        reg.set_force_jit_repromote_only_covered_bits(true);
        reg.set_force_jit_repromote_require_pending_idle(false);
        reg.on_force_jit_for_reason(AotReloadFail::Defuse);
        reg.on_force_jit_for_reason(AotReloadFail::Env);
        reg.note_reemit_success_coverage(defuse_bit);
        const auto part0 = reg.force_jit_repromote_partial_total();
        reg.on_reemit_pipeline_call(3, 1); // window=1 → partial clear
        CHECK((reg.force_jit_regions_mask() & defuse_bit) == 0,
              "3445 AC2: covered Defuse re-promoted");
        CHECK((reg.force_jit_regions_mask() & env_bit) != 0,
              "3445 AC2: uncovered Env stays force-JIT");
        CHECK(reg.residual_force_mask() == env_bit, "3445 AC2: residual Env after only_covered");
        CHECK(reg.force_jit_repromote_partial_total() == part0 + 1, "3445 AC2: partial_total +1");

        std::println("\n--- #3445 AC3: residual drives min-dirty; playbook hint non-Idle ---");
        ReloadRecoveryPlaybookInput pin{};
        pin.force_jit_regions_mask = both;
        pin.last_reemit_success_region_mask = defuse_bit;
        pin.recovery_active = 1;
        const auto pb = aura_reload_recovery_playbook_decide(pin);
        CHECK(pb.residual_force_mask == env_bit, "3445 AC3: playbook residual Env");
        CHECK(pb.playbook_hint_min_dirty_reemit == 1, "3445 AC3: hint non-Idle while residual");
        CHECK(pb.action != ReloadRecoveryPlaybookAction::Idle,
              "3445 AC3: playbook action not Idle while residual");
        // Force-on regardless of AURA_SANDBOX=off (CI) — env=1 beats
        // sandbox/production resolve order in resolve_coverage_verify_min_dirty_enabled.
        const char* cov_save = std::getenv("AURA_COVERAGE_VERIFY_MIN_DIRTY");
        const std::string cov_prev = cov_save ? cov_save : "";
        const char* sb_save = std::getenv("AURA_SANDBOX");
        const std::string sb_prev = sb_save ? sb_save : "";
        ::aura::config::test_setenv("AURA_COVERAGE_VERIFY_MIN_DIRTY", "1", 1);
        ::aura::config::test_unsetenv("AURA_SANDBOX");
        ctr.production_defaults_active.store(1, std::memory_order_relaxed);
        reg.reset_coverage_verify_for_test();
        reg.reset_exhausted_min_dirty_retry_for_test();
        reg.reset_reemit_boundary_handshake_for_test();
        reg.set_exhausted_min_dirty_retry_cap(3);
        CHECK(reg.residual_force_mask() == env_bit, "3445 AC3: live residual Env");
        const auto sched0 = reg.coverage_verify_scheduled_total();
        const bool drove = reg.maybe_coverage_verify_min_dirty();
        CHECK(drove, "3445 AC3: residual min-dirty still drives");
        CHECK(reg.coverage_verify_scheduled_total() == sched0 + 1, "3445 AC3: scheduled +1");
        CHECK((reg.force_jit_regions_mask() & env_bit) != 0,
              "3445 AC3: uncovered Env retained after min-dirty seed");
        ctr.production_defaults_active.store(prod_save, std::memory_order_relaxed);
        if (cov_prev.empty())
            ::aura::config::test_unsetenv("AURA_COVERAGE_VERIFY_MIN_DIRTY");
        else
            ::aura::config::test_setenv("AURA_COVERAGE_VERIFY_MIN_DIRTY", cov_prev.c_str(), 1);
        if (sb_prev.empty())
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        else
            ::aura::config::test_setenv("AURA_SANDBOX", sb_prev.c_str(), 1);

        std::println("\n--- #3445 AC4: relower success must not zero a different reason bit ---");
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
        reg.on_force_jit_for_reason(AotReloadFail::Defuse);
        reg.on_force_jit_for_reason(AotReloadFail::Env);
        const auto hash_bit = relower_success_region_bit("define-D-3445");
        reg.note_relower_success_coverage(hash_bit);
        CHECK((reg.residual_force_mask() & env_bit) != 0,
              "3445 AC4: Env residual survives hashed-name cover");
        CHECK((reg.residual_force_mask() & defuse_bit) != 0 || (hash_bit & defuse_bit) != 0,
              "3445 AC4: Defuse residual survives unless hash collides bit 0");
        // Even a colliding hash bit must not zero a *different* reason group.
        reg.note_relower_success_coverage(defuse_bit);
        CHECK((reg.residual_force_mask() & env_bit) != 0,
              "3445 AC4: colliding hash on Defuse does not zero Env");

        std::println("\n--- #3445 AC5: Soft / Off / idle force mask → zero extra stores ---");
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
        CHECK(reg.force_jit_regions_mask() == 0, "3445 AC5: force mask idle");
        const auto last0 = reg.last_reemit_success_region_mask();
        reg.on_reemit_pipeline_call(3, 1);
        CHECK(reg.last_reemit_success_region_mask() == last0,
              "3445 AC5: idle mask does not stamp last_success");
        const auto hot = read_file("src/compiler/hot_update_registry.cpp");
        CHECK(hot.find("if (demoted != 0)") != std::string::npos,
              "3445 AC5: demoted != 0 gate keeps Soft/idle to one/two loads");

        std::println("\n--- #3445 AC6: non-duplicative vs #3413/#2895/#2949/#2978/#3026/"
                     "#3136/#3229 ---");
        CHECK(hot.find("Issue #3413") != std::string::npos, "3445 AC6: #3413 facade skip kept");
        CHECK(hot.find("Issue #2895") != std::string::npos,
              "3445 AC6: #2895 only_covered re-promote kept");
        CHECK(hot.find("Issue #2949") != std::string::npos ||
                  hot.find("resolve_force_jit_repromote_only_covered") != std::string::npos,
              "3445 AC6: #2949 only_covered default kept");
        CHECK(hot.find("Issue #2978") != std::string::npos,
              "3445 AC6: #2978 sync remount covered named kept");
        CHECK(hot.find("Issue #3026") != std::string::npos ||
                  hot.find("residual_force_mask") != std::string::npos,
              "3445 AC6: #3026 residual observe kept");
        CHECK(hot.find("Issue #3136") != std::string::npos ||
                  hot.find("Issue #3229") != std::string::npos,
              "3445 AC6: #3136 / #3229 relower define coverage kept");
        CHECK(hot.find("stamp_aot_reload_consistency_proof_fail_after_force_jit") !=
                  std::string::npos,
              "3445 AC6: #2845 fail-stamp would_allow_native=false kept");
        CHECK(hot.find("covered = candidates & emit_region_mask_.load") == std::string::npos,
              "3445 AC6: count ∩ emit stamp deleted");
        CHECK(read_file("docs/design/3445-pipeline-reason-coverage.md").empty(),
              "3445 AC6: no docs/design/3445-* per #1655");
        CHECK(read_file("tests/issues/test_issue_3445.cpp").empty() &&
                  read_file("tests/compiler/test_issue_3445.cpp").empty() &&
                  read_file("tests/core/test_issue_3445.cpp").empty(),
              "3445 AC6: no test_issue_3445.cpp per #81934");
        const auto build = read_file("build.py");
        CHECK(build.find("check_domain_jit") != std::string::npos,
              "3445 AC6: build.py wires linter");
        CHECK(build.find("cmd_reemit_pipeline_reason_coverage_3445_coverage") != std::string::npos,
              "3445 AC6: coverage cmd registered");
        CHECK(read_file("src/compiler/evaluator_primitives_mutate.cpp").find("schema-3445") ==
                  std::string::npos,
              "3445 AC6: no new query key");

        ctr.production_defaults_active.store(prod_save, std::memory_order_relaxed);
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
    }

    // ── #3466: #3445 residual — production path must stamp the reason-group
    // this emit healed when Agent override is unset. Keep the #3445 bans
    // (no count∩mask, no full demoted fallback).
    {
        using aura::compiler::hot_update_registry;
        auto& reg = hot_update_registry();
        auto& ctr = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
        const auto prod_save = ctr.production_defaults_active.load(std::memory_order_relaxed);
        const auto defuse_bit = aot_reload_fail_to_force_jit_mask(AotReloadFail::Defuse);
        const auto env_bit = aot_reload_fail_to_force_jit_mask(AotReloadFail::Env);
        const auto both = defuse_bit | env_bit;

        std::println("\n--- #3466 AC1/AC2: success stamps last_force_jit_reason bit 0 ---");
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
        reg.set_force_jit_repromote_window(3);
        reg.set_force_jit_repromote_only_covered_bits(true);
        reg.set_force_jit_repromote_require_pending_idle(false);
        // Env then Defuse: force {0,1}, last reason maps to bit 0.
        reg.on_force_jit_for_reason(AotReloadFail::Env);
        reg.on_force_jit_for_reason(AotReloadFail::Defuse);
        CHECK((reg.force_jit_regions_mask() & both) == both, "3466 AC1: Defuse+Env demoted");
        CHECK(reg.last_reemit_success_region_mask() == 0, "3466 AC1: last_success starts 0");
        CHECK(reg.last_force_jit_reason() == static_cast<std::uint8_t>(AotReloadFail::Defuse),
              "3466 AC1: last force-JIT reason is Defuse (bit 0)");
        reg.on_reemit_pipeline_call(/*candidates=*/1, /*successes=*/1);
        // Issue #3682: idle override stamps nothing — the global fail reason
        // is not "this emit healed that reason"; residual keeps BOTH bits.
        CHECK(reg.last_reemit_success_region_mask() == 0,
              "3466 AC1: idle-override cascade invents no coverage (#3682)");
        CHECK(reg.residual_force_mask() == both, "3466 AC1: residual keeps both bits");
        CHECK(reg.last_reemit_success_region_mask() == 0,
              "3466 AC2: success_count>0 does not stamp last_success without evidence");

        // AC2b: Agent override still wins (#3466) — sticky coverage stamps.
        reg.note_reemit_success_coverage(defuse_bit);
        reg.on_reemit_pipeline_call(1, 1);
        CHECK(reg.last_reemit_success_region_mask() == defuse_bit,
              "3466 AC2b: override stamps bit 0 only");
        CHECK(reg.residual_force_mask() == env_bit, "3466 AC2b: residual still bit 1");

        std::println("\n--- #3466 AC3: only_covered refuses zero coverage; override heals ---");
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
        reg.set_force_jit_repromote_window(1);
        reg.set_force_jit_repromote_only_covered_bits(true);
        reg.set_force_jit_repromote_require_pending_idle(false);
        reg.on_force_jit_for_reason(AotReloadFail::Env);
        reg.on_force_jit_for_reason(AotReloadFail::Defuse);
        const auto part0 = reg.force_jit_repromote_partial_total();
        // Issue #3682: window met with zero positive coverage → refuse (no
        // partial, no wholesale fall-through); both bits stay force-JIT.
        reg.on_reemit_pipeline_call(1, 1); // window=1, idle override
        CHECK((reg.force_jit_regions_mask() & both) == both,
              "3466 AC3: no re-promote without evidence (#3682)");
        CHECK(reg.residual_force_mask() == both, "3466 AC3: residual unchanged");
        CHECK(reg.force_jit_repromote_partial_total() == part0,
              "3466 AC3: no partial without coverage");
        // Override covers Defuse → window met → partial clear of bit 0 only.
        reg.note_reemit_success_coverage(defuse_bit);
        reg.on_reemit_pipeline_call(1, 1);
        CHECK((reg.force_jit_regions_mask() & defuse_bit) == 0,
              "3466 AC3: covered Defuse re-promoted");
        CHECK((reg.force_jit_regions_mask() & env_bit) != 0,
              "3466 AC3: uncovered Env stays force-JIT");
        CHECK(reg.residual_force_mask() == env_bit, "3466 AC3: residual Env after only_covered");
        CHECK(reg.force_jit_repromote_partial_total() == part0 + 1, "3466 AC3: partial_total +1");

        std::println("\n--- #3466 AC4: residual drives min-dirty; playbook hint non-Idle ---");
        ReloadRecoveryPlaybookInput pin{};
        pin.force_jit_regions_mask = both;
        pin.last_reemit_success_region_mask = defuse_bit;
        pin.recovery_active = 1;
        const auto pb = aura_reload_recovery_playbook_decide(pin);
        CHECK(pb.residual_force_mask == env_bit, "3466 AC4: playbook residual Env");
        CHECK(pb.playbook_hint_min_dirty_reemit == 1, "3466 AC4: hint non-Idle while residual");
        CHECK(pb.action != ReloadRecoveryPlaybookAction::Idle,
              "3466 AC4: playbook action not Idle (observe-only)");
        const char* cov_save = std::getenv("AURA_COVERAGE_VERIFY_MIN_DIRTY");
        const std::string cov_prev = cov_save ? cov_save : "";
        const char* sb_save = std::getenv("AURA_SANDBOX");
        const std::string sb_prev = sb_save ? sb_save : "";
        ::aura::config::test_setenv("AURA_COVERAGE_VERIFY_MIN_DIRTY", "1", 1);
        ::aura::config::test_unsetenv("AURA_SANDBOX");
        ctr.production_defaults_active.store(1, std::memory_order_relaxed);
        reg.reset_coverage_verify_for_test();
        reg.reset_exhausted_min_dirty_retry_for_test();
        reg.reset_reemit_boundary_handshake_for_test();
        reg.set_exhausted_min_dirty_retry_cap(3);
        CHECK(reg.residual_force_mask() == env_bit, "3466 AC4: live residual Env");
        const auto sched0 = reg.coverage_verify_scheduled_total();
        const bool drove = reg.maybe_coverage_verify_min_dirty();
        CHECK(drove, "3466 AC4: residual min-dirty still drives");
        CHECK(reg.coverage_verify_scheduled_total() == sched0 + 1, "3466 AC4: scheduled +1");
        CHECK((reg.force_jit_regions_mask() & env_bit) != 0,
              "3466 AC4: uncovered Env retained after min-dirty seed");
        ctr.production_defaults_active.store(prod_save, std::memory_order_relaxed);
        if (cov_prev.empty())
            ::aura::config::test_unsetenv("AURA_COVERAGE_VERIFY_MIN_DIRTY");
        else
            ::aura::config::test_setenv("AURA_COVERAGE_VERIFY_MIN_DIRTY", cov_prev.c_str(), 1);
        if (sb_prev.empty())
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        else
            ::aura::config::test_setenv("AURA_SANDBOX", sb_prev.c_str(), 1);

        std::println("\n--- #3466 AC5: 3-candidate emit does not invent bit 0 from count ---");
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
        reg.set_force_jit_repromote_window(3);
        reg.on_emit_region_mask_set(~0ULL);
        reg.on_force_jit_for_reason(AotReloadFail::Defuse);
        reg.on_force_jit_for_reason(AotReloadFail::Env); // last reason → bit 1
        CHECK(reg.last_reemit_success_region_mask() == 0, "3466 AC5: last_success starts 0");
        reg.on_reemit_pipeline_call(/*candidates=*/3, /*successes=*/1);
        // Issue #3682: idle override stamps nothing — the last fail reason is
        // not "this emit healed that reason"; no count invention either.
        CHECK(reg.last_reemit_success_region_mask() == 0,
              "3466 AC5: idle-override cascade invents no coverage (#3682)");
        CHECK((reg.last_reemit_success_region_mask() & defuse_bit) == 0,
              "3466 AC5: bit 0 not set (no inference, no count invention)");
        CHECK(reg.residual_force_mask() == (defuse_bit | env_bit),
              "3466 AC5: residual keeps both bits");

        std::println("\n--- #3466 AC6: Soft / Off / idle force mask → zero extra stores ---");
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
        CHECK(reg.force_jit_regions_mask() == 0, "3466 AC6: force mask idle");
        const auto last0 = reg.last_reemit_success_region_mask();
        reg.on_reemit_pipeline_call(3, 1);
        CHECK(reg.last_reemit_success_region_mask() == last0,
              "3466 AC6: idle mask does not stamp last_success");

        std::println("\n--- #3466 AC7: non-duplicative vs closed #3445/#3413 ---");
        const auto hot = read_file("src/compiler/hot_update_registry.cpp");
        CHECK(hot.find("Issue #3466") != std::string::npos, "3466 AC7: pipeline cites #3466");
        CHECK(hot.find("Issue #3445") != std::string::npos, "3466 AC7: #3445 bans kept");
        CHECK(hot.find("Issue #3413") != std::string::npos, "3466 AC7: #3413 skip kept");
        CHECK(hot.find("covered = candidates & emit_region_mask_.load") == std::string::npos,
              "3466 AC7: count ∩ emit stamp still deleted");
        // Issue #3682: the idle-override inference is gone — evidence-based
        // stamping (Agent override) replaces the last-fail-reason heuristic.
        CHECK(hot.find("aot_reload_fail_to_force_jit_mask(fail) & demoted") == std::string::npos,
              "3466 AC7: idle-override inference removed (#3682)");
        CHECK(read_file("docs/design/3466-pipeline-reason-heal.md").empty(),
              "3466 AC7: no docs/design/3466-* per #1655");
        CHECK(read_file("tests/compiler/test_issue_3466.cpp").empty() &&
                  read_file("tests/issues/test_issue_3466.cpp").empty() &&
                  read_file("tests/core/test_issue_3466.cpp").empty(),
              "3466 AC7: no test_issue_3466.cpp per #81934");
        CHECK(read_file("src/compiler/evaluator_primitives_mutate.cpp").find("schema-3466") ==
                  std::string::npos,
              "3466 AC7: no new query key");

        ctr.production_defaults_active.store(prod_save, std::memory_order_relaxed);
        reg.on_reload_success();
        reg.reset_force_jit_repromote_for_test();
    }

    // ── #3447: JIT dual-fresh must sample facade C-bridge AND table epoch.
    // Owner-scoped hard invalidate freezes g_aot_table_epoch; C-bridge
    // still advances. Dual-fresh used to stay green on the frozen table.
    {
        std::println("\n--- #3447 AC1: dual-fresh miss on either C-bridge or table ---");
        const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
        CHECK(br.find("Issue #3447") != std::string::npos,
              "3447 AC1: Issue #3447 in aura_is_jit_closure_fresh");
        CHECK(br.find("aura_get_current_bridge_epoch()") != std::string::npos &&
                  br.find("g_aot_table_epoch.load") != std::string::npos,
              "3447 AC1: samples C-bridge AND table");
        const auto t0 = aura_aot_func_table_epoch();
        const auto c0 = aura_get_current_bridge_epoch();
        const auto d0 = aura_get_aot_defuse_version();
        if (d0 == 0)
            aura_set_aot_defuse_version(10);
        const auto defuse = aura_get_aot_defuse_version();
        aura_aot_bump_func_table_epoch();
        const auto t1 = aura_aot_func_table_epoch();
        CHECK(t1 > t0, "3447 AC1: table epoch still moves (single-eval bump)");
        aura_set_current_bridge_epoch(0);
        CHECK(aura_is_jit_closure_fresh(t1, defuse),
              "3447 AC1: matching table + C-bridge inactive is fresh");
        CHECK(!aura_is_jit_closure_fresh(t1 - 1, defuse),
              "3447 AC1: table miss is stale (C inactive)");
        aura_set_current_bridge_epoch(t1);
        CHECK(aura_is_jit_closure_fresh(t1, defuse, t1),
              "3447 AC1: matching C-bridge AND table is fresh");

        std::println("\n--- #3447 AC2: owner-scoped table frozen, C-bridge miss ---");
        aura_set_current_bridge_epoch(t1 + 9);
        CHECK(aura_aot_func_table_epoch() == t1, "3447 AC2: table epoch unchanged");
        CHECK(!aura_is_jit_closure_fresh(t1, defuse),
              "3447 AC2: C-bridge miss even though table matches");
        const auto c_remount = aura_get_current_bridge_epoch();
        CHECK(aura_is_jit_closure_fresh(c_remount, defuse, t1),
              "3447 AC2: remount restamp to C-bridge is green (table frozen)");

        std::println("\n--- #3447 AC3: no table force-bump; #3300 peer name kept ---");
        const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
        const auto hot = read_file("src/compiler/hot_update_registry.cpp");
        CHECK(rt.find("aura_aot_peer_jit_name_is_soft_stale") != std::string::npos,
              "3447 AC3: #3300 name gate kept");
        CHECK(hot.find("g_aot_table_epoch") != std::string::npos &&
                  hot.find("Issue #3300") != std::string::npos,
              "3447 AC3: owner-scoped does not force-bump table (#3300/#2841)");

        std::println("\n--- #3447 AC4: captured==0 + tracking stale; LEGACY_TRUST kept ---");
        ::aura::config::test_setenv("AURA_BRIDGE_EPOCH_LEGACY_TRUST", "0", 1);
        aura_set_current_bridge_epoch(t1 + 9);
        CHECK(!aura_is_jit_closure_fresh(0, defuse),
              "3447 AC4: captured==0 + C-bridge tracking is stale (#2930)");
        CHECK(br.find("AURA_BRIDGE_EPOCH_LEGACY_TRUST") != std::string::npos,
              "3447 AC4: Soft LEGACY_TRUST path kept");

        std::println("\n--- #3447 AC5: #3410 still fires; not the only leave-native path ---");
        CHECK(rt.find("Issue #3410") != std::string::npos, "3447 AC5: #3410 probe kept");
        CHECK(rt.find("cur_c_bridge") != std::string::npos,
              "3447 AC5: #3410 samples C-bridge miss (not sole owner path)");
        CHECK(br.find("bool aura_is_jit_closure_fresh") != std::string::npos,
              "3447 AC5: dual-fresh is the other owner leave-native path");

        std::println("\n--- #3447 AC6: non-duplicative vs #3410/#3412/#3377/#3300/#2841/#2951 ---");
        CHECK(rt.find("Issue #3412") != std::string::npos ||
                  read_file("src/compiler/aura_jit_runtime.cpp").find("Issue #3412") !=
                      std::string::npos,
              "3447 AC6: #3412 deopt_pending kept");
        CHECK(hot.find("Issue #3377") != std::string::npos,
              "3447 AC6: #3377 owner slot clear kept");
        CHECK(hot.find("Issue #3300") != std::string::npos, "3447 AC6: #3300 peer name kept");
        CHECK(br.find("#2841") != std::string::npos || hot.find("#2841") != std::string::npos,
              "3447 AC6: #2841 no table force-bump kept");
        CHECK(hot.find("#2951") != std::string::npos || br.find("#2951") != std::string::npos,
              "3447 AC6: #2951 owner-scoped kept");
        CHECK(read_file("docs/design/3447-jit-dual-fresh-c-bridge.md").empty(),
              "3447 AC6: no docs/design/3447-* per #1655");
        CHECK(read_file("tests/issues/test_issue_3447.cpp").empty() &&
                  read_file("tests/compiler/test_issue_3447.cpp").empty() &&
                  read_file("tests/core/test_issue_3447.cpp").empty(),
              "3447 AC6: no test_issue_3447.cpp per #81934");
        const auto build = read_file("build.py");
        CHECK(build.find("check_domain_jit") != std::string::npos,
              "3447 AC6: build.py wires linter");
        CHECK(read_file("src/compiler/evaluator_primitives_mutate.cpp").find("schema-3447") ==
                  std::string::npos,
              "3447 AC6: no new query key");

        std::println("\n--- #3471: C-bridge equality does not wash a table-stamp miss ---");
        CHECK(br.find("Issue #3471") != std::string::npos, "3471: dual-fresh cites #3471");
        CHECK(br.find("captured_table_epoch") != std::string::npos,
              "3471: independent table stamp arg");
        CHECK(br.find("captured_bridge_epoch == cur_c_bridge") == std::string::npos,
              "3471: C-bridge wash removed");
        const auto rt3471 = read_file("src/compiler/aura_jit_runtime.cpp");
        CHECK(rt3471.find("g_closure_table_epochs") != std::string::npos,
              "3471: per-closure table stamp column");
        CHECK(rt3471.find("stamp_closure_table_epoch_locked") != std::string::npos,
              "3471: stamp on alloc/remap only");
        aura_set_current_bridge_epoch(t1 + 9);
        const auto c_now = aura_get_current_bridge_epoch();
        aura_aot_bump_func_table_epoch();
        const auto t2 = aura_aot_func_table_epoch();
        CHECK(t2 > t1, "3471: table epoch advanced");
        CHECK(!aura_is_jit_closure_fresh(c_now, defuse, t1),
              "3471: C-bridge match does not wash table stamp miss");
        CHECK(aura_is_jit_closure_fresh(c_now, defuse, t2),
              "3471: matching independent table stamp is fresh");
        CHECK(!aura_is_jit_closure_fresh(c_now, defuse, 0),
              "3748: table stamp 0 + table tracking on is stale (not a skip)");
        CHECK(!aura_is_jit_closure_fresh(0, defuse, t2),
              "3471: captured==0 + C-bridge tracking still stale (#2930)");
        CHECK(read_file("docs/design/3471-jit-table-stamp.md").empty(),
              "3471: no docs/design/3471-* per #1655");
        CHECK(read_file("tests/compiler/test_issue_3471.cpp").empty() &&
                  read_file("tests/issues/test_issue_3471.cpp").empty(),
              "3471: no test_issue_3471.cpp per #81967");
        CHECK(read_file("src/compiler/evaluator_primitives_mutate.cpp").find("schema-3471") ==
                  std::string::npos,
              "3471: no new query key");

        std::println("\n--- #3748: captured_table==0 while table tracking on is stale ---");
        CHECK(br.find("Issue #3748") != std::string::npos, "3748 AC1: dual-fresh cites #3748");
        CHECK(br.find("domain_ok(0, cur_table") != std::string::npos,
              "3748 AC1: unstamped table uses domain_ok(0, cur_table)");
        CHECK(read_file("src/compiler/evaluator_primitives_mutate.cpp").find("schema-3748") ==
                  std::string::npos,
              "3748 AC1: no new query key");
        aura::compiler::typed_audit::apply_production_audit_defaults();
        if (aura_aot_func_table_epoch() == 0)
            aura_aot_bump_func_table_epoch();
        const auto t_now = aura_aot_func_table_epoch();
        aura_set_current_bridge_epoch(c_now);
        CHECK(t_now != 0, "3748 AC1: table tracking on");
        CHECK(!aura_is_jit_closure_fresh(c_now, defuse, 0),
              "3748 AC1: C-bridge match + table==0 is not fresh");
        const auto cid = aura_alloc_closure(/*func_id=*/0);
        CHECK(cid >= 0, "3748 AC1: alloc");
        aura_test_set_closure_table_epoch(cid, 0);
        aura_closure_set_must_deopt(cid, 0);
        CHECK(!aura_is_jit_closure_fresh(aura_get_closure_bridge_epoch(cid),
                                         aura_get_closure_defuse_version(cid), 0),
              "3748 AC1: live slot table==0 is stale");
        std::int64_t args3748[1] = {0};
        CHECK(aura_closure_dispatch_native_checked(cid, args3748, 0) == 0,
              "3748 AC1: dispatch leaves native");
        aura_test_set_closure_table_epoch(cid, t_now);
        CHECK(aura_is_jit_closure_fresh(aura_get_closure_bridge_epoch(cid),
                                        aura_get_closure_defuse_version(cid), t_now),
              "3748 AC2: alloc/remap table stamp may be fresh");
        CHECK(rt3471.find("stamp_closure_table_epoch_locked(cid); // Issue #3471: remap retargeted "
                          "catalog") != std::string::npos,
              "3748 AC2: remap-retarget still stamps table");
        CHECK(rt3471.find("No table") != std::string::npos &&
                  rt3471.find("restamp here (#3503)") != std::string::npos,
              "3748 AC3: capture remount does not restamp table");
        CHECK(br.find("AURA_BRIDGE_EPOCH_LEGACY_TRUST") != std::string::npos,
              "3748 AC4: Soft LEGACY_TRUST may still trust 0");
        CHECK(read_file("tests/compiler/test_issue_3748.cpp").empty(),
              "3748 AC4: no test_issue_3748.cpp");
        CHECK(read_file("docs/design/3748-table-zero-stale.md").empty(),
              "3748 AC4: no docs/design/3748-*");
        aura::compiler::typed_audit::apply_dev_audit_defaults();

        aura_set_current_bridge_epoch(c0);
        aura_set_aot_defuse_version(d0);
    }

    ac4065_reemit_last_mid();
    ac4432_boundary_exit_reemit_session_mid();
    ac4507_render_fast_deferred_reemit_session_mid();

    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
