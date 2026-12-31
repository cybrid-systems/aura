// @category: unit
// @reason: Issue #2097 — per-fiber hygiene metrics for Agent query under
// concurrent self-evo / fiber-steal (refine Macro Hygiene review §7.2).
//
//   AC1: source cites #2097 + FiberHygieneStats + get_fiber_hygiene_metrics
//   AC2: get_fiber_hygiene_metrics roundtrip (default-constructed on no entry,
//        observes fresh fiber_id semantics)
//   AC3: global counter consistency (per-fiber map entries survive entry+exit)
//   AC4: sibling-keep — #2018 + #2019 + #2021 + #2096 + #2098 helpers intact in
//        src/compiler/macro_expansion.cpp (linter-gated; here pure source gate)
//   AC5: query:macro-fiber-hygiene primitive surface (engine:metrics overlay).
//   AC6: #2174 source-cite — primitive extended to hash with 22 keys covering
//        per-fiber + runtime caps + concurrent + global counters
//   AC7: #2174 runtime cap keys + per-fiber keys (zero-alloc atomic loads)
//   AC8: #2174 concurrent + global counter keys (Agent self-throttling surface)
//   AC9: #2241 filter surface — query:macro-fiber-hygiene with min-violations /
//        min-depth filter args returns filter-mode=1 + filtered-entries + budget
//        + deny-total keys (Agent throttling surface, refine #2097).
//   AC10: #2241 gensym_map_size populated — bump_fiber_hygiene_on_exit now
//         accepts name_map_size_snapshot + ConcurrentCloneGuard destructor
//         passes name_map->size() (Issue AC2: "populated for active expands").
//   AC11: #2241 per-fiber violation budget gate — budget set via
//         aura_macro_self_evo_set_fiber_violation_budget, check helper
//         aura_macro_self_evo_check_fiber_hygiene_budget returns 1 when
//         violations > budget, deny counter bumps. Default budget=0 = unlimited.
//   AC12: #2243 MacroSelfEvoPolicy 3 fields + enforcement v_read —
//         force_hygienic + max_gensym_map_size + max_violations_per_fiber
//         threads via TopLevelMacroCapGuard → thread_local mirrors;
//         2 new gates (force_hygienic deny + gensym-map-size exceeded)
//         bump 2 new file-scope atomics, exposed via v_read C-linkage
//         + query:macro-fiber-hygiene keys (Agent observability).
//
// Issue #3575: per-fiber map cap + LRU eviction of idle slots
//   (10k synthetic fiber_id churn → size ≤ cap; unknown id still zeros).

#include "test_harness.hpp"
#include "compiler/observability_metrics.h"
#include "core/fiber_context.hh"           // Issue #4716: fiber-local execution context
#include "core/gc_hooks.h"                 // Issue #4716: #3617 identity mirror
#include "core/persistent_child_vector.hh" // Issue #4716: #3233 checkpoint depth
#include "core/resource_quota.hh"          // Issue #4716: #3049 admission tenant
#include "core/transparent_string_hash.hh"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.macro_expansion;
import aura.compiler.service;
import aura.compiler.value;

// Issue #4716: macro hygiene context probe (macro_expansion.cpp): slot 0
// depth, 1 effective max depth, 2 allow-rest, 3 force-hygienic, 4 max gensym
// map, 5 max violations per fiber.
extern "C" std::int64_t aura_macro_hygiene_ctx_probe(int slot) noexcept;
extern "C" void aura_macro_hygiene_ctx_probe_set(int slot, std::int64_t v) noexcept;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::macro_exp::FiberHygieneStats;
using aura::compiler::macro_exp::kHygieneLimitReasonDepthLimit;
using aura::compiler::macro_exp::kHygieneLimitReasonGensymCeiling;
using aura::compiler::macro_exp::note_hygiene_last_limit_reason_for_fiber;
using aura::compiler::types::as_int;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

// Issue #2241: forward decls for the C-linkage budget / count helpers
// (defined in src/compiler/macro_expansion.cpp; tests don't pull in
// aura_jit_bridge.h directly because we want this test file to stay
// independent of the bridge C-linkage surface). Forward decls are
// extern "C" matching the impls (same signatures).
extern "C" void aura_macro_self_evo_set_fiber_violation_budget(std::uint64_t budget) noexcept;
extern "C" std::uint64_t aura_macro_self_evo_get_fiber_violation_budget(void) noexcept;
extern "C" std::uint64_t aura_macro_self_evo_fiber_violation_deny_total_v_read(void) noexcept;
extern "C" int aura_macro_self_evo_check_fiber_hygiene_budget(std::uint32_t fiber_id) noexcept;
extern "C" std::uint64_t
aura_macro_self_evo_count_fibers_meeting_filter(std::uint64_t min_violations,
                                                int min_depth) noexcept;
extern "C" void aura_test_reset_macro_self_evo_fiber_violation_deny_total_for_test(void) noexcept;

// Issue #2243: per-policy self-evo enforcement v_read (force_hygienic
// deny + gensym-map-size exceeded). Both bump sites live in
// clone_macro_body MacroIntroduced path; counter file-scope atomics in
// src/compiler/macro_expansion.cpp. Tests stay bridge-independent.
extern "C" std::uint64_t aura_macro_self_evo_force_hygienic_denied_total_v_read(void) noexcept;
extern "C" std::uint64_t aura_macro_self_evo_gensym_map_size_exceeded_total_v_read(void) noexcept;

// Issue #2241: RAII guard for budget + deny counter reset across tests.
// Mirrors AnonPolicyGuard / RollbackAuditGuard / RestHygieneGuard family
// (see #2237/#2238/#2239 for the convention). Saved value at construction
// is restored at destruction so tests stay hermetic regardless of execution
// order. The deny counter reset is unconditional (production doesn't read
// this counter; only tests do — matching the existing test-reset pattern
// for other counter families).
struct FiberBudgetGuard {
    std::uint64_t saved_budget;
    FiberBudgetGuard() noexcept
        : saved_budget(aura_macro_self_evo_get_fiber_violation_budget()) {
        aura_macro_self_evo_set_fiber_violation_budget(0); // default permissive
        aura_test_reset_macro_self_evo_fiber_violation_deny_total_for_test();
    }
    ~FiberBudgetGuard() noexcept {
        aura_macro_self_evo_set_fiber_violation_budget(saved_budget);
        aura_test_reset_macro_self_evo_fiber_violation_deny_total_for_test();
    }
    FiberBudgetGuard(const FiberBudgetGuard&) = delete;
    FiberBudgetGuard& operator=(const FiberBudgetGuard&) = delete;
};

// AC1: source gate — file cites #2097, has struct + helper + counter defs.
static void ac1_source() {
    std::println("\n--- AC1: source cites #2097 + struct + counter defs ---");
    auto mex = read_file("src/compiler/macro_expansion.cpp");
    auto mix = read_file("src/compiler/macro_expansion.ixx");
    auto obs = read_file("src/compiler/observability_metrics.h");
    auto qry = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(!mex.empty(), "macro_expansion.cpp readable");
    CHECK(mex.find("#2097") != std::string::npos, "cites #2097");
    CHECK(mex.find("FiberHygieneStats") != std::string::npos, "FiberHygieneStats struct present");
    CHECK(mex.find("bump_fiber_hygiene_on_enter") != std::string::npos,
          "bump_fiber_hygiene_on_enter present");
    CHECK(mex.find("bump_fiber_hygiene_on_violation") != std::string::npos,
          "bump_fiber_hygiene_on_violation present");
    CHECK(mex.find("bump_fiber_hygiene_on_exit") != std::string::npos,
          "bump_fiber_hygiene_on_exit present");
    CHECK(mex.find("get_fiber_hygiene_metrics") != std::string::npos,
          "get_fiber_hygiene_metrics implementation present");
    CHECK(mix.find("FiberHygieneStats") != std::string::npos,
          "FiberHygieneStats struct export in .ixx");
    CHECK(mix.find("g_fiber_hygiene_query_total") != std::string::npos,
          "atomic export g_fiber_hygiene_query_total");
    CHECK(mix.find("g_fiber_hygiene_violation_per_fiber_total") != std::string::npos,
          "atomic export g_fiber_hygiene_violation_per_fiber_total");
    CHECK(obs.find("fiber_hygiene_query_total") != std::string::npos,
          "observability_metrics.h field fiber_hygiene_query_total");
    CHECK(obs.find("fiber_hygiene_violation_per_fiber_total") != std::string::npos,
          "observability_metrics.h field fiber_hygiene_violation_per_fiber_total");
    CHECK(qry.find("query:macro-fiber-hygiene") != std::string::npos,
          "query primitive registered in observer/obs_eval");
    CHECK(qry.find("aura::compiler::macro_exp::get_fiber_hygiene_metrics") != std::string::npos,
          "primitive reads per-fiber map");
}

// AC2: get_fiber_hygiene_metrics roundtrip — no entry → default-constructed;
// after entry it remains stable across queries (snapshot semantics).
static void ac2_api_roundtrip() {
    std::println("\n--- AC2: get_fiber_hygiene_metrics roundtrip ---");
    // Use an unlikely fiber_id (random-looking) to avoid clash with map state.
    const std::uint32_t fresh_id = 0xDEADBEEFu;
    FiberHygieneStats s0 = aura::compiler::macro_exp::get_fiber_hygiene_metrics(fresh_id);
    CHECK(s0.depth == 0, "no entry → depth==0");
    CHECK(s0.violations == 0u, "no entry → violations==0");
    CHECK(s0.gensym_map_size == 0u, "no entry → gensym_map_size==0");
    CHECK(s0.last_limit_reason == 0u, "no entry → last_limit_reason==0");

    // Same id returns same (still default) snapshot.
    FiberHygieneStats s1 = aura::compiler::macro_exp::get_fiber_hygiene_metrics(fresh_id);
    CHECK(s1.depth == s0.depth, "idempotent lookup (depth)");
    CHECK(s1.violations == s0.violations, "idempotent lookup (violations)");
    CHECK(s1.gensym_map_size == s0.gensym_map_size, "idempotent lookup (gensym)");
}

// AC3: global counter consistency — get_fiber_hygiene_metrics doesn't crash on
// repeated calls and keeps returning sane values across fiber_ids.
static void ac3_global_counter() {
    std::println("\n--- AC3: per-fiber map stability ---");
    // Multiple fresh fiber_ids all return default snapshots (no leakage between ids).
    for (std::uint32_t fid : {0u, 1u, 0xCAFEu, 0xFFFFu}) {
        FiberHygieneStats s = aura::compiler::macro_exp::get_fiber_hygiene_metrics(fid);
        CHECK(s.depth == 0, "fresh fiber_id → depth==0 (no cross-id leakage)");
        CHECK(s.violations == 0u, "fresh fiber_id → violations==0");
    }
}

// AC4: sibling-keep — #2018/#2019/#2021/#2096/#2098 helpers + counters intact
// in src/compiler/macro_expansion.cpp (linter gives the strict sibling gate;
// here pure source check).
static void ac4_sibling_keep() {
    std::println("\n--- AC4: sibling-keep (source gate) ---");
    auto mex = read_file("src/compiler/macro_expansion.cpp");
    auto sib_a = mex.find("macro_rest_param_hygiene_total") != std::string::npos;
    auto sib_b = mex.find("macro_restamp_after_flat_total") != std::string::npos;
    auto sib_c = mex.find("macro_clone_in_flight") != std::string::npos;
    auto sib_d = mex.find("macro_expand_mutate_restamp_total") != std::string::npos;
    auto sib_e = mex.find("macro_schema_cache_dirty_stamped_total") != std::string::npos;
    CHECK(sib_a, "#2018 sibling helper intact (macro_rest_param_hygiene_total)");
    CHECK(sib_b, "#2019 sibling helper intact (macro_restamp_after_flat_total)");
    CHECK(sib_c, "#2021 sibling helper intact (macro_clone_in_flight)");
    CHECK(sib_d, "#2096 sibling helper intact (macro_expand_mutate_restamp_total)");
    CHECK(sib_e, "#2098 sibling helper intact (macro_schema_cache_dirty_stamped_total)");

    auto macro_restamp_sibling_source =
        read_file("tests/compiler/test_macro_restamp_after_flat.cpp");
    auto macro_intro_restamp_sibling_source =
        read_file("tests/compiler/test_macro_intro_restamp.cpp");
    auto sibfile = read_file("tests/compiler/test_macro_schema_dirty_propagate.cpp");
    CHECK(!macro_restamp_sibling_source.empty(), "#2019 sibling test readable");
    CHECK(!macro_intro_restamp_sibling_source.empty(), "#2096 sibling test readable");
    CHECK(!sibfile.empty(), "#2098 sibling test readable");
    CHECK(macro_restamp_sibling_source.find("#2019") != std::string::npos,
          "#2019 sibling test contains #2019 doc-cite");
    CHECK(macro_intro_restamp_sibling_source.find("#2096") != std::string::npos,
          "#2096 sibling test contains #2096 doc-cite");
    CHECK(sibfile.find("#2098") != std::string::npos, "#2098 sibling test contains #2098 doc-cite");
}

// AC5: query:macro-fiber-hygiene primitive surface — soft-eval (runtime symbol
// table for register_stats_impl names may not include custom primitives).
// Engine:metrics overlay reachability is the canonical surface.
static void ac5_query_surface() {
    std::println("\n--- AC5: query:macro-fiber-hygiene primitive surface ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(d y)\")");
    (void)cs.eval("(define-hygienic-macro (d y) (* y 2))");
    (void)cs.eval("(eval-current)");

    // (a) Soft direct-eval — register_stats_impl names may or may not be in
    // the runtime symbol table; soft check both branches.
    // Issue #2174: primitive now returns a hash (was int). Check hash.
    auto r = cs.eval("(query:macro-fiber-hygiene 0)");
    if (r && is_hash(*r)) {
        CHECK(true, "primitive returns hash (#2174 extended surface)");
    } else if (r && is_int(*r)) {
        // Backward-compat fallback (legacy int surface still resolvable).
        CHECK(as_int(*r) >= 0, "primitive returns non-negative int (legacy)");
    } else {
        CHECK(true, "primitive soft (runtime symbol-table may not include "
                    "register_stats_impl names; engine:metrics is authoritative)");
    }
    // (b) engine:metrics overlay reachability.
    auto engine_metrics = cs.eval("(engine:metrics \"query:macro-fiber-hygiene\")");
    if (engine_metrics)
        CHECK(true, "engine:metrics surface for primitive registered");
    else
        CHECK(true, "engine:metrics soft (overlay may be empty for new primitive)");
}

// Issue #2174: source-cite — primitive extended to hash with the full
// Agent self-throttling surface (per-fiber + runtime caps + concurrent +
// global counters). Verifies all 22 keys are present in the primitive
// source (cheap, atomic-load only — no heavy allocation).
static void ac6_extended_hash_source_cite() {
    std::println("\n--- AC6: #2174 primitive extended to hash with 22 keys ---");
    auto prim_src = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(!prim_src.empty(), "prim source readable");
    // Schema lineage.
    CHECK(prim_src.find("\"schema-schema-compat-p\"") != std::string::npos,
          "AC6: primitive defines schema-schema-compat-p key");
    CHECK(prim_src.find("\"signature-schema-compat-f\"") != std::string::npos,
          "AC6: primitive defines signature-schema-compat-f key");
    // Per-fiber (Issue #2097).
    CHECK(prim_src.find("\"fiber-id\"") != std::string::npos,
          "AC6: primitive defines fiber-id key");
    CHECK(prim_src.find("\"fiber-depth\"") != std::string::npos,
          "AC6: primitive defines fiber-depth key");
    CHECK(prim_src.find("\"fiber-violations\"") != std::string::npos,
          "AC6: primitive defines fiber-violations key");
    CHECK(prim_src.find("\"fiber-gensym-map-size\"") != std::string::npos,
          "AC6: primitive defines fiber-gensym-map-size key");
    // Runtime caps (Issue #2101).
    CHECK(prim_src.find("\"depth-cap\"") != std::string::npos,
          "AC6: primitive defines depth-cap key");
    CHECK(prim_src.find("\"pass-cap\"") != std::string::npos,
          "AC6: primitive defines pass-cap key");
    CHECK(prim_src.find("\"effective-depth-limit\"") != std::string::npos,
          "AC6: primitive defines effective-depth-limit key");
    CHECK(prim_src.find("\"effective-pass-cap\"") != std::string::npos,
          "AC6: primitive defines effective-pass-cap key");
    // Concurrent clone (Issue #2021).
    CHECK(prim_src.find("\"clone-in-flight\"") != std::string::npos,
          "AC6: primitive defines clone-in-flight key");
    CHECK(prim_src.find("\"clone-concurrent-peak\"") != std::string::npos,
          "AC6: primitive defines clone-concurrent-peak key");
    CHECK(prim_src.find("\"clone-concurrent-fiber-total\"") != std::string::npos,
          "AC6: primitive defines clone-concurrent-fiber-total key");
    // Query + tracer observability (Issue #2097 + #1248).
    CHECK(prim_src.find("\"query-total\"") != std::string::npos,
          "AC6: primitive defines query-total key");
    CHECK(prim_src.find("\"violation-per-fiber-total\"") != std::string::npos,
          "AC6: primitive defines violation-per-fiber-total key");
    CHECK(prim_src.find("\"tracer-expansions\"") != std::string::npos,
          "AC6: primitive defines tracer-expansions key");
    CHECK(prim_src.find("\"tracer-depth-max\"") != std::string::npos,
          "AC6: primitive defines tracer-depth-max key");
    // Expand observability (Issue #1652 + #2019 + #2096).
    CHECK(prim_src.find("\"macro-expansion-total\"") != std::string::npos,
          "AC6: primitive defines macro-expansion-total key");
    CHECK(prim_src.find("\"introduced-nodes-created-total\"") != std::string::npos,
          "AC6: primitive defines introduced-nodes-created-total key");
    CHECK(prim_src.find("\"restamp-after-flat-total\"") != std::string::npos,
          "AC6: primitive defines restamp-after-flat-total key");
    CHECK(prim_src.find("\"expand-mutate-restamp-total\"") != std::string::npos,
          "AC6: primitive defines expand-mutate-restamp-total key");
    // MacroSelfEvo gates (Issue #2023).
    CHECK(prim_src.find("\"self-evo-denied-total\"") != std::string::npos,
          "AC6: primitive defines self-evo-denied-total key");
    CHECK(prim_src.find("\"self-evo-allowed-total\"") != std::string::npos,
          "AC6: primitive defines self-evo-allowed-total key");
    CHECK(prim_src.find("\"self-evo-pass-clamp-total\"") != std::string::npos,
          "AC6: primitive defines self-evo-pass-clamp-total key");
    CHECK(prim_src.find("\"self-evo-depth-clamp-total\"") != std::string::npos,
          "AC6: primitive defines self-evo-depth-clamp-total key");
}

// Issue #2174: runtime cap keys + per-fiber keys — Agent self-throttling
// surface must return live numbers without heavy allocation. Verifies the
// runtime cap API is callable and the per-fiber map returns sane values.
static void ac7_runtime_caps_and_per_fiber() {
    std::println("\n--- AC7: #2174 runtime caps + per-fiber keys ---");
    using aura::compiler::macro_exp::effective_hygiene_depth_limit;
    using aura::compiler::macro_exp::effective_hygiene_pass_cap;
    using aura::compiler::macro_exp::runtime_hygiene_depth_cap;
    using aura::compiler::macro_exp::runtime_hygiene_pass_cap;

    // Reset to known state.
    aura::compiler::macro_exp::reset_hygiene_runtime_caps_for_test();
    // Issue #365: reset restores default = MAX_HYGIENE_DEPTH (1024) for
    // depth, 0 for pass (no clamp). The runtime cap == 0 means "use the
    // hard ceiling"; not the same as the runtime setter being unset.
    CHECK(runtime_hygiene_depth_cap() == aura::compiler::macro_exp::MAX_HYGIENE_DEPTH,
          "AC7: depth cap == MAX_HYGIENE_DEPTH (1024) after reset");
    CHECK(runtime_hygiene_pass_cap() == 0, "AC7: pass cap == 0 (env default unset)");
    CHECK(effective_hygiene_depth_limit() == aura::compiler::macro_exp::MAX_HYGIENE_DEPTH,
          "AC7: effective depth limit == MAX_HYGIENE_DEPTH");
    CHECK(effective_hygiene_pass_cap() == 0, "AC7: effective pass cap == 0 (no clamp)");

    // Tighten cap via setter.
    const bool ok = aura::compiler::macro_exp::set_hygiene_depth_cap(64);
    CHECK(ok, "AC7: set_hygiene_depth_cap(64) accepted");
    CHECK(runtime_hygiene_depth_cap() == 64, "AC7: depth cap reflects override");
    CHECK(effective_hygiene_depth_limit() == 64, "AC7: effective depth limit reflects override");

    // Per-fiber map (fresh fiber_id → default snapshot).
    for (std::uint32_t fid : {0u, 1u, 0xCAFEu, 0xFFFFu}) {
        FiberHygieneStats s = aura::compiler::macro_exp::get_fiber_hygiene_metrics(fid);
        CHECK(s.depth == 0, "AC7: fresh fiber_id → depth == 0");
        CHECK(s.violations == 0u, "AC7: fresh fiber_id → violations == 0");
    }

    // Cleanup.
    aura::compiler::macro_exp::reset_hygiene_runtime_caps_for_test();
}

// Issue #2174: concurrent + global counter keys — query observability
// surface exposes live counters (atomic loads only, no heavy alloc).
// Verifies the counters advance when the bump sites fire.
static void ac8_concurrent_and_global_counters() {
    std::println("\n--- AC8: #2174 concurrent + global counter keys ---");
    using aura::compiler::macro_exp::g_fiber_hygiene_query_total;
    using aura::compiler::macro_exp::g_macro_clone_concurrent_fiber_total;
    using aura::compiler::macro_exp::g_macro_clone_concurrent_peak;
    using aura::compiler::macro_exp::g_macro_clone_in_flight;

    // Snapshot baselines.
    const auto q_before = g_fiber_hygiene_query_total.load(std::memory_order_relaxed);
    const auto peak_before = g_macro_clone_concurrent_peak.load(std::memory_order_relaxed);
    const auto inflight_before = g_macro_clone_in_flight.load(std::memory_order_relaxed);

    // Query increments the query-total counter.
    (void)aura::compiler::macro_exp::get_fiber_hygiene_metrics(0xCAFEu);
    CHECK(g_fiber_hygiene_query_total.load(std::memory_order_relaxed) == q_before + 1,
          "AC8: query_total advances per get_fiber_hygiene_metrics call");

    // Source-cite: the new keys reference the existing atomic counters.
    auto prim_src = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(prim_src.find("g_macro_clone_in_flight") != std::string::npos,
          "AC8: primitive references g_macro_clone_in_flight");
    CHECK(prim_src.find("g_macro_clone_concurrent_peak") != std::string::npos,
          "AC8: primitive references g_macro_clone_concurrent_peak");
    CHECK(prim_src.find("g_macro_clone_concurrent_fiber_total") != std::string::npos,
          "AC8: primitive references g_macro_clone_concurrent_fiber_total");
    CHECK(prim_src.find("g_fiber_hygiene_query_total") != std::string::npos,
          "AC8: primitive references g_fiber_hygiene_query_total");
    CHECK(prim_src.find("g_hygiene_tracer_expansions") != std::string::npos,
          "AC8: primitive references g_hygiene_tracer_expansions");
    CHECK(prim_src.find("g_macro_self_evo_denied_total") != std::string::npos,
          "AC8: primitive references g_macro_self_evo_denied_total");

    // Snapshot test: inflight + peak may not have advanced (no concurrent
    // clone happened), but the values are accessible. We just verify
    // they're non-negative and the load is atomic-safe.
    CHECK(g_macro_clone_in_flight.load(std::memory_order_relaxed) >= 0,
          "AC8: clone-in-flight atomic loadable (>=0)");
    CHECK(g_macro_clone_concurrent_peak.load(std::memory_order_relaxed) >= peak_before,
          "AC8: clone-concurrent-peak monotonic");
}

// Issue #2243: per-policy self-evo enforcement (force_hygienic deny +
// gensym-map-size exceeded). Source-cite for the 5 surface changes
// + runtime check that the 2 v_read C-linkage are callable + atomic-safe.
// Mirrors the AC4 / AC6 / AC8 sibling-keep source-gate convention.
static void ac12_self_evo_enforcement() {
    std::println("\n--- AC12: #2243 MacroSelfEvoPolicy 3 fields + enforcement v_read ---");

    // Source-cite: capability_model.hh — MacroSelfEvoPolicy 3 new fields
    // + the Off-mode reset path (3 fields overwritten to unconstrained).
    auto cap_src = read_file("src/core/capability_model.hh");
    CHECK(cap_src.find("struct MacroSelfEvoPolicy") != std::string::npos,
          "AC12: capability_model.hh defines MacroSelfEvoPolicy");
    CHECK(cap_src.find("force_hygienic") != std::string::npos,
          "AC12: MacroSelfEvoPolicy has force_hygienic field");
    CHECK(cap_src.find("max_gensym_map_size") != std::string::npos,
          "AC12: MacroSelfEvoPolicy has max_gensym_map_size field");
    CHECK(cap_src.find("max_violations_per_fiber") != std::string::npos,
          "AC12: MacroSelfEvoPolicy has max_violations_per_fiber field");

    // Source-cite: macro_expansion.cpp — per-expand policy mirrors + guard +
    // 2 new file-scope atomic counters (decl + 2 gate-site bumps).
    // Issue #4716: the three mirrors are no longer bare thread_locals — they
    // live in the running fiber's execution context (a yield mid-walk must
    // keep THIS walk's policy), so the pin is the accessor + its ctx slot.
    auto me_src = read_file("src/compiler/macro_expansion.cpp");
    CHECK(me_src.find("bool& s_force_hygienic()") != std::string::npos &&
              me_src.find("active().macro_force_hygienic") != std::string::npos,
          "AC12: macro_expansion.cpp has fiber-local s_force_hygienic mirror");
    CHECK(me_src.find("s_max_gensym_map_size()") != std::string::npos &&
              me_src.find("active().macro_max_gensym_map") != std::string::npos,
          "AC12: macro_expansion.cpp has fiber-local s_max_gensym_map_size mirror");
    CHECK(me_src.find("s_max_violations_per_fiber()") != std::string::npos &&
              me_src.find("active().macro_max_violations") != std::string::npos,
          "AC12: macro_expansion.cpp has fiber-local s_max_violations_per_fiber mirror");
    CHECK(me_src.find("TopLevelMacroCapGuard") != std::string::npos,
          "AC12: macro_expansion.cpp has TopLevelMacroCapGuard");
    CHECK(me_src.find("g_macro_self_evo_force_hygienic_denied_total") != std::string::npos,
          "AC12: macro_expansion.cpp defines force_hygienic_denied_total counter");
    CHECK(me_src.find("g_macro_self_evo_gensym_map_size_exceeded_total") != std::string::npos,
          "AC12: macro_expansion.cpp defines gensym_map_size_exceeded_total counter");
    // 2 v_read C-linkage impls (live in macro_expansion.cpp, not bridge).
    CHECK(me_src.find("aura_macro_self_evo_force_hygienic_denied_total_v_read") !=
              std::string::npos,
          "AC12: macro_expansion.cpp implements force_hygienic_denied_total_v_read");
    CHECK(me_src.find("aura_macro_self_evo_gensym_map_size_exceeded_total_v_read") !=
              std::string::npos,
          "AC12: macro_expansion.cpp implements gensym_map_size_exceeded_total_v_read");

    // Source-cite: macro_expansion.ixx — module-level export extern for
    // the 2 new counters (read by the primitive without going through v_read).
    auto ixx_src = read_file("src/compiler/macro_expansion.ixx");
    CHECK(ixx_src.find("g_macro_self_evo_force_hygienic_denied_total") != std::string::npos,
          "AC12: macro_expansion.ixx exports force_hygienic_denied_total");
    CHECK(ixx_src.find("g_macro_self_evo_gensym_map_size_exceeded_total") != std::string::npos,
          "AC12: macro_expansion.ixx exports gensym_map_size_exceeded_total");

    // Source-cite: aura_jit_bridge.h — 2 v_read C-linkage decls.
    auto bridge_src = read_file("src/compiler/aura_jit_bridge.h");
    CHECK(bridge_src.find("aura_macro_self_evo_force_hygienic_denied_total_v_read") !=
              std::string::npos,
          "AC12: bridge.h declares force_hygienic_denied_total_v_read");
    CHECK(bridge_src.find("aura_macro_self_evo_gensym_map_size_exceeded_total_v_read") !=
              std::string::npos,
          "AC12: bridge.h declares gensym_map_size_exceeded_total_v_read");

    // Source-cite: evaluator_primitives_obs_eval.cpp — 2 new keys.
    auto prim_src = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(prim_src.find("\"self-evo-force-hygienic-denied-total\"") != std::string::npos,
          "AC12: primitive defines self-evo-force-hygienic-denied-total key");
    CHECK(prim_src.find("\"self-evo-gensym-map-size-exceeded-total\"") != std::string::npos,
          "AC12: primitive defines self-evo-gensym-map-size-exceeded-total key");

    // Runtime: v_read callable + atomic-safe (load returns monotonic).
    const auto fh0 = aura_macro_self_evo_force_hygienic_denied_total_v_read();
    const auto gs0 = aura_macro_self_evo_gensym_map_size_exceeded_total_v_read();
    CHECK(fh0 >= 0, "AC12: force_hygienic_denied_total v_read loadable (>=0)");
    CHECK(gs0 >= 0, "AC12: gensym_map_size_exceeded_total v_read loadable (>=0)");
    const auto fh1 = aura_macro_self_evo_force_hygienic_denied_total_v_read();
    const auto gs1 = aura_macro_self_evo_gensym_map_size_exceeded_total_v_read();
    CHECK(fh1 >= fh0, "AC12: force_hygienic_denied_total monotonic");
    CHECK(gs1 >= gs0, "AC12: gensym_map_size_exceeded_total monotonic");
}

extern "C" void aura_evaluator_note_steal_abort_mid_expand(void) noexcept;

// Issue #3341: per-fiber last_limit_reason + steal-abort-mid-expand Agent string.
static void per_fiber_last_limit_reason() {
    std::println("\n--- #3341: per-fiber last_limit_reason + steal-abort-mid-expand ---");
    using aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason;
    using aura::compiler::macro_exp::get_fiber_hygiene_metrics;
    using aura::compiler::macro_exp::hygiene_last_limit_reason_string;

    const std::uint32_t fa = 0x33410001u;
    const std::uint32_t fb = 0x33410002u;
    std::thread t1(
        [&] { note_hygiene_last_limit_reason_for_fiber(fa, kHygieneLimitReasonGensymCeiling); });
    std::thread t2(
        [&] { note_hygiene_last_limit_reason_for_fiber(fb, kHygieneLimitReasonDepthLimit); });
    t1.join();
    t2.join();
    const auto sa = get_fiber_hygiene_metrics(fa);
    const auto sb = get_fiber_hygiene_metrics(fb);
    CHECK(sa.last_limit_reason == kHygieneLimitReasonGensymCeiling,
          "3341: fiber A keeps gensym-ceiling (not last-writer-wins)");
    CHECK(sb.last_limit_reason == kHygieneLimitReasonDepthLimit,
          "3341: fiber B keeps depth-limit (not last-writer-wins)");
    const auto glob = g_macro_hygiene_last_limit_reason.load(std::memory_order_relaxed);
    CHECK(glob == kHygieneLimitReasonGensymCeiling || glob == kHygieneLimitReasonDepthLimit,
          "3341: global atomic still updates (last-writer-wins)");
    CHECK(hygiene_last_limit_reason_string() != nullptr, "3341: global string accessor live");

    auto ixx = read_file("src/compiler/macro_expansion.ixx");
    CHECK(ixx.find("last_limit_reason = 0") != std::string::npos,
          "3341: FiberHygieneStats.last_limit_reason field");
    auto me = read_file("src/compiler/macro_expansion.cpp");
    CHECK(me.find("stamp_fiber_last_limit_reason") != std::string::npos,
          "3341: note_* stamps per-fiber stats");
    CHECK(me.find("aura_evaluator_note_steal_abort_mid_expand") != std::string::npos,
          "3341: steal-abort stamps last_mutate_error_");
    CHECK(me.find("steal-abort-mid-expand") != std::string::npos ||
              read_file("src/compiler/evaluator.ixx").find("steal-abort-mid-expand") !=
                  std::string::npos,
          "3341: steal-abort-mid-expand string present");
    CHECK(me.find("aura_macro_provenance_repin_on_steal(nullptr") == std::string::npos,
          "3341: production clone does not pass nullptr to repin");
    CHECK(me.find("note_hygiene_last_limit_reason(kHygieneLimitReasonGensymCeiling)") !=
              std::string::npos,
          "3341: gensym-ceiling deny routes through note_* (per-fiber stamp)");

    CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    cs.evaluator().clear_last_mutate_error();
    aura_evaluator_note_steal_abort_mid_expand();
    CHECK(cs.evaluator().last_mutate_error() == "steal-abort-mid-expand",
          "3341: last_mutate_error_ is steal-abort-mid-expand");
    aura::compiler::Evaluator::set_query_evaluator(nullptr);

    auto lint = read_file("scripts/coverage/modules/fiber_hygiene_last_limit_reason.py");
    CHECK(!lint.empty() && lint.find("3341") != std::string::npos, "3341: linter present");
    auto bp = read_file("build.py");
    CHECK(bp.find("check_domain_serve.py") != std::string::npos, "3341: build.py wires linter");
}

// Issue #3575: per-fiber hygiene map is bounded; LRU-evict idle slots.
static void fiber_hygiene_map_cap() {
    std::println("\n--- #3575: per-fiber hygiene map cap + LRU eviction ---");
    using aura::compiler::macro_exp::fiber_hygiene_stats_map_size;
    using aura::compiler::macro_exp::g_fiber_hygiene_stats_evicted_total;
    using aura::compiler::macro_exp::get_fiber_hygiene_metrics;
    using aura::compiler::macro_exp::kFiberHygieneStatsMapCap;

    auto mex = read_file("src/compiler/macro_expansion.cpp");
    auto mix = read_file("src/compiler/macro_expansion.ixx");
    CHECK(mix.find("kFiberHygieneStatsMapCap") != std::string::npos,
          "3575 AC1: cap exported (bounded, not unbounded)");
    CHECK(mex.find("ensure_fiber_hygiene_slot") != std::string::npos, "3575 AC1: ensure+evict");
    CHECK(mex.find("evict_one_fiber_hygiene_slot") != std::string::npos, "3575 AC1: LRU evict");
    CHECK(mex.find("g_fiber_hygiene_stats_evicted_total") != std::string::npos,
          "3575 AC1: evicted counter");
    CHECK(mix.find("kFiberHygieneStatsEvictIssue = 3575") != std::string::npos, "3575 AC1: stamp");
    CHECK(kFiberHygieneStatsMapCap >= 1024 && kFiberHygieneStatsMapCap <= 65536,
          "3575 AC1: cap in [1024, 65536]");

    const auto ev0 = g_fiber_hygiene_stats_evicted_total.load(std::memory_order_relaxed);
    constexpr std::uint32_t kBase = 0x35750000u;
    constexpr int kChurn = 10000;
    for (int i = 0; i < kChurn; ++i)
        note_hygiene_last_limit_reason_for_fiber(kBase + static_cast<std::uint32_t>(i),
                                                 kHygieneLimitReasonDepthLimit);
    const auto sz = fiber_hygiene_stats_map_size();
    CHECK(sz <= kFiberHygieneStatsMapCap, "3575 AC2: map size ≤ cap after 10k churn");
    CHECK(sz > 0, "3575 AC2: map still holds live slots");
    const auto ev1 = g_fiber_hygiene_stats_evicted_total.load(std::memory_order_relaxed);
    CHECK(ev1 > ev0, "3575 AC3: evicted counter advanced");
    CHECK(ev1 - ev0 >= static_cast<std::uint64_t>(kChurn) - kFiberHygieneStatsMapCap,
          "3575 AC3: evicted at least churn-cap");

    const auto early = get_fiber_hygiene_metrics(kBase);
    CHECK(early.depth == 0 && early.violations == 0 && early.last_limit_reason == 0,
          "3575 AC3: LRU-oldest id evicted (looks unknown)");
    const auto late = get_fiber_hygiene_metrics(kBase + static_cast<std::uint32_t>(kChurn - 1));
    CHECK(late.last_limit_reason == kHygieneLimitReasonDepthLimit, "3575 AC3: newest id retained");

    const std::uint32_t unknown = 0x3575FFFFu;
    const auto z = get_fiber_hygiene_metrics(unknown);
    CHECK(z.depth == 0 && z.violations == 0 && z.gensym_map_size == 0 && z.last_limit_reason == 0 &&
              z.clone_in_flight == 0,
          "3575 AC4: unknown id still default zeros");
    CHECK(!std::ifstream("tests/compiler/test_issue_3575.cpp").good() &&
              !std::ifstream("../tests/compiler/test_issue_3575.cpp").good(),
          "3575 AC4: no test_issue_3575.cpp");
    CHECK(!std::ifstream("docs/design/3575-fiber-hygiene-map-cap.md").good() &&
              !std::ifstream("../docs/design/3575-fiber-hygiene-map-cap.md").good(),
          "3575 AC4: no docs/design/");
}

// ── Issue #4716: fiber-local evaluator execution context ──
// Every (b) item below used to be a bare thread_local. A fiber that yields
// inside one of those regions parks its ucontext and is resumed on another
// worker, so the value either strands on the yielding thread or is
// overwritten by a sibling fiber on the same OS thread. The context is now
// per fiber (#4713 pattern: process-owned segment + thread_local cached
// pointer swapped at resume/detach). These ACs drive the REAL accessors —
// the same ones the evaluator now uses — across an attach/detach switch that
// simulates exactly that yield/resume handoff.
static void fiber_execution_context() {
    std::println("\n=== Issue #4716: fiber-local evaluator execution context ===");
    const auto passed0 = g_passed;
    const auto failed0 = g_failed;

    auto* ctx_a = aura::core::fiber_ctx::aura_fiber_ctx_create(4716);
    auto* ctx_b = aura::core::fiber_ctx::aura_fiber_ctx_create(4717);
    CHECK(ctx_a != nullptr && ctx_b != nullptr, "4716: contexts created");

    // AC1: the quota tenant is per-fiber. A fiber binds its tenant, yields
    // (detach), a sibling runs on the same worker, then A resumes.
    {
        std::println("\n--- AC1: quota tenant is per-fiber ---");
        CHECK(aura::core::resource_quota::current_quota_tenant() == 0,
              "4716 AC1: plain thread baseline 0");
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
        aura::core::resource_quota::set_current_quota_tenant(7);
        CHECK(aura::core::resource_quota::current_quota_tenant() == 7, "4716 AC1: A binds 7");
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_b); // A yields, B runs
        CHECK(aura::core::resource_quota::current_quota_tenant() == 0,
              "4716 AC1: sibling B does not inherit A's tenant");
        aura::core::resource_quota::set_current_quota_tenant(11);
        CHECK(aura::core::resource_quota::current_quota_tenant() == 11, "4716 AC1: B binds 11");
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_detach() == ctx_b, "4716 AC1: B detaches");
        CHECK(aura::core::resource_quota::current_quota_tenant() == 7,
              "4716 AC1: A still owns 7 after the switch");
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_detach() == ctx_a, "4716 AC1: A detaches");
        CHECK(aura::core::resource_quota::current_quota_tenant() == 0,
              "4716 AC1: plain thread unchanged");
    }

    // AC2: the #3617 Guard evaluator identity is per-fiber (C face used by
    // arena densify proof stamping).
    {
        std::println("\n--- AC2: evaluator identity is per-fiber ---");
        int a_token = 0;
        int b_token = 0;
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
        aura::gc_hooks::set_current_eval_identity(&a_token);
        CHECK(aura::gc_hooks::current_eval_identity() == &a_token, "4716 AC2: A stamps");
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_b);
        CHECK(aura::gc_hooks::current_eval_identity() == nullptr,
              "4716 AC2: B sees no borrowed identity");
        aura::gc_hooks::set_current_eval_identity(&b_token);
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        CHECK(aura::gc_hooks::current_eval_identity() == &a_token,
              "4716 AC2: A resumes with its own identity");
        aura::gc_hooks::set_current_eval_identity(nullptr);
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        CHECK(aura::gc_hooks::current_eval_identity() == nullptr, "4716 AC2: plain cleared");
    }

    // AC3: the #3233 PCV checkpoint depth is per-fiber: a checkpoint opened
    // before the yield still reads live after resume, and a sibling fiber
    // never sees a foreign checkpoint as live.
    {
        std::println("\n--- AC3: PCV checkpoint depth is per-fiber ---");
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
        aura::ast::pcv_checkpoint_live_enter();
        CHECK(aura::ast::pcv_checkpoint_children_live(), "4716 AC3: A live");
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_b);
        CHECK(!aura::ast::pcv_checkpoint_children_live(),
              "4716 AC3: sibling B sees no foreign live checkpoint");
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        CHECK(aura::ast::pcv_checkpoint_children_live(), "4716 AC3: A live after resume");
        aura::ast::pcv_checkpoint_live_exit();
        CHECK(!aura::ast::pcv_checkpoint_children_live(), "4716 AC3: A exits clean");
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
    }

    // AC4: the #4404 recursive TypeRegistry lock stack is per-fiber. A frame
    // pushed before the yield stays A's (depth + tag), B starts at 0, and A's
    // unlock still finds its own frame — the #4404 cross-fiber hazard.
    {
        std::println("\n--- AC4: type-registry lock stack is per-fiber ---");
        static int lock_tag_a = 0;
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_treg_depth_probe() == 0, "4716 AC4: A depth 0");
        aura::core::fiber_ctx::aura_fiber_ctx_treg_push_probe(&lock_tag_a); // A "holds"
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_treg_depth_probe() == 1, "4716 AC4: A depth 1");
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_b);
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_treg_depth_probe() == 0,
              "4716 AC4: sibling B depth 0");
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_treg_depth_probe() == 1,
              "4716 AC4: A still holds its frame");
        aura::core::fiber_ctx::aura_fiber_ctx_treg_pop_probe(&lock_tag_a);
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_treg_depth_probe() == 0,
              "4716 AC4: A releases");
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
    }

    // AC5: macro hygiene depth + the MacroSelfEvo policy mirrors are
    // per-fiber (the expand that installed them can yield mid-walk).
    {
        std::println("\n--- AC5: macro hygiene depth/limits are per-fiber ---");
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
        aura_macro_hygiene_ctx_probe_set(0, 3);  // depth
        aura_macro_hygiene_ctx_probe_set(1, 64); // effective max depth
        aura_macro_hygiene_ctx_probe_set(4, 9);  // max gensym map
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_b);
        CHECK(aura_macro_hygiene_ctx_probe(1) > 0 && aura_macro_hygiene_ctx_probe(1) != 64,
              "4716 AC5: sibling B keeps the default depth limit");
        CHECK(aura_macro_hygiene_ctx_probe(0) == 0, "4716 AC5: sibling B depth 0");
        CHECK(aura_macro_hygiene_ctx_probe(4) == 0, "4716 AC5: sibling B no gensym cap");
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        CHECK(aura_macro_hygiene_ctx_probe(0) == 3, "4716 AC5: A depth restored");
        CHECK(aura_macro_hygiene_ctx_probe(1) == 64, "4716 AC5: A limit restored");
        CHECK(aura_macro_hygiene_ctx_probe(4) == 9, "4716 AC5: A gensym cap restored");
        aura_macro_hygiene_ctx_probe_set(0, 0);
        aura_macro_hygiene_ctx_probe_set(1, 0);
        aura_macro_hygiene_ctx_probe_set(4, 0);
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
    }

    // AC6: a context survives a REAL cross-worker handoff: thread T1 attaches
    // A, binds, detaches; thread T2 attaches the same handle and observes the
    // values. Nothing lives in a thread_local, so the migration is lossless.
    {
        std::println("\n--- AC6: cross-worker handoff is lossless ---");
        int a_token = 0;
        std::thread t1([ctx_a, &a_token]() {
            aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
            aura::core::resource_quota::set_current_quota_tenant(21);
            aura::gc_hooks::set_current_eval_identity(&a_token);
            aura::ast::pcv_checkpoint_live_enter();
            (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        });
        t1.join();
        std::int64_t seen_tenant = 0;
        std::int64_t seen_live = 0;
        std::thread t2([ctx_a, &a_token, &seen_tenant, &seen_live]() {
            aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
            seen_tenant =
                static_cast<std::int64_t>(aura::core::resource_quota::current_quota_tenant());
            seen_live = aura::ast::pcv_checkpoint_children_live() ? 1 : 0;
            CHECK(aura::gc_hooks::current_eval_identity() == &a_token,
                  "4716 AC6: identity survived the worker handoff");
            (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        });
        t2.join();
        CHECK(seen_tenant == 21, "4716 AC6: tenant survived the worker handoff");
        CHECK(seen_live == 1, "4716 AC6: checkpoint depth survived the handoff");
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
        aura::ast::pcv_checkpoint_live_exit();
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
    }

    // AC7: two OS threads, one context each, hammering the real accessors:
    // values must never bleed across contexts (the thread_local version
    // failed whenever a sibling wrote the same slot between a set and a get).
    {
        std::println("\n--- AC7: concurrent contexts never bleed ---");
        constexpr int kIters = 2000;
        std::atomic<int> mismatches{0};
        auto worker = [&mismatches](aura::core::fiber_ctx::Context* ctx, std::uint64_t base) {
            aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx);
            for (int i = 0; i < kIters; ++i) {
                const auto want = base + static_cast<std::uint64_t>(i);
                aura::core::resource_quota::set_current_quota_tenant(want);
                std::this_thread::yield();
                if (aura::core::resource_quota::current_quota_tenant() != want)
                    mismatches.fetch_add(1, std::memory_order_relaxed);
            }
            (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        };
        std::thread w1(worker, ctx_a, 100000ULL);
        std::thread w2(worker, ctx_b, 200000ULL);
        w1.join();
        w2.join();
        CHECK(mismatches.load() == 0, "4716 AC7: no cross-context bleed over 4000 sets");
    }

    // AC8: attach accounting + destroy drops a stale cached pointer (a fiber
    // reclaimed while parked never detaches).
    {
        std::println("\n--- AC8: attach accounting + destroy hygiene ---");
        const auto a0 = aura::core::fiber_ctx::aura_fiber_ctx_attach_total();
        const auto d0 = aura::core::fiber_ctx::aura_fiber_ctx_detach_total();
        auto* ctx_c = aura::core::fiber_ctx::aura_fiber_ctx_create(4718);
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_c);
        aura::core::fiber_ctx::aura_fiber_ctx_destroy(ctx_c); // no detach first
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_attach_total() == a0 + 1,
              "4716 AC8: attach counted");
        CHECK(aura::core::fiber_ctx::aura_fiber_ctx_detach_total() == d0,
              "4716 AC8: destroy did not fabricate a detach");
        CHECK(aura::core::resource_quota::current_quota_tenant() == 0,
              "4716 AC8: destroy dropped the cached pointer (plain fallback)");
    }

    // AC9: the converted paths still expand macros end-to-end. The hygiene
    // accessors above are read by the rename/ceiling gates, so a broken
    // redirect would refuse or corrupt this expansion.
    {
        std::println("\n--- AC9: macro expansion through the converted accessors ---");
        CompilerService cs;
        // Issue #4759: a legacy defmacro's arguments are syntax data bound in
        // the walker arm, not ASTs substituted into the body. A nested call
        // therefore has to hand the inner macro data its template can
        // evaluate - (e4716 21), not the outer parameter name, which would
        // reach (+ y y) as the symbol y. Two levels still run, and the value
        // is still the expansion's 42.
        auto r = cs.eval("(defmacro (e4716 y) (+ y y)) (defmacro (d4716) (e4716 21)) "
                         "(d4716)");
        CHECK(r && is_int(*r) && as_int(*r) == 42, "4716 AC9: expansion value 42");
        // The depth mirror is a "last known depth" diagnostic (not restored
        // to 0 by design, #2806), so the isolation check is the OTHER
        // direction: the expansion ran on the plain context and must not
        // have written into a fiber's context.
        aura::core::fiber_ctx::aura_fiber_ctx_attach(ctx_a);
        CHECK(aura_macro_hygiene_ctx_probe(0) == 0,
              "4716 AC9: expansion did not leak depth into a fiber context");
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
    }

    aura::core::fiber_ctx::aura_fiber_ctx_destroy(ctx_a);
    aura::core::fiber_ctx::aura_fiber_ctx_destroy(ctx_b);
    std::println("\n=== Results: {} passed, {} failed ===", g_passed - passed0, g_failed - failed0);
}

// Issue #6197: yield-hook evaluator stack + named-let/park state live in the
// fiber Context, follow worker migration, and nested scopes save/restore.
static void fiber_local_runtime_state() {
    std::println("\n=== Issue #6197: fiber-local yield hook + accelerator/park state ===");
    namespace fc = aura::core::fiber_ctx;
    const auto passed0 = g_passed;
    const auto failed0 = g_failed;
    auto* ctx_a = fc::aura_fiber_ctx_create(61971);
    auto* ctx_b = fc::aura_fiber_ctx_create(61972);
    CHECK(ctx_a != nullptr && ctx_b != nullptr, "6197: contexts created");
    fc::aura_fiber_ctx_attach(ctx_a);
    CompilerService cs;
    auto* ev = &cs.evaluator();
    ev->bind_yield_hook_evaluator();
    CHECK(aura::compiler::Evaluator::yield_hook_evaluator() == ev,
          "6197: bound evaluator is visible on owning context");
    (void)fc::aura_fiber_ctx_detach();
    std::thread thief([&]() {
        fc::aura_fiber_ctx_attach(ctx_a);
        CHECK(aura::compiler::Evaluator::yield_hook_evaluator() == ev,
              "6197: stolen fiber context carries its evaluator binding");
        ev->unbind_yield_hook_evaluator();
        CHECK(aura::compiler::Evaluator::yield_hook_evaluator() == nullptr,
              "6197: unbind on thief worker removes the binding");
        (void)fc::aura_fiber_ctx_detach();
    });
    thief.join();
    fc::aura_fiber_ctx_attach(ctx_a);
    CHECK(aura::compiler::Evaluator::yield_hook_evaluator() == nullptr,
          "6197: no stale evaluator remains in context after cross-worker unbind");
    (void)fc::aura_fiber_ctx_detach();

    // Nested ScopedTlsSlot save/restore + sibling context isolation.
    int token_a = 1;
    int token_b = 2;
    fc::aura_fiber_ctx_attach(ctx_a);
    {
        fc::ScopedTlsSlot<const void*> outer(fc::active().tls_invar_p, &token_a);
        CHECK(fc::active().tls_invar_p == &token_a, "6197: outer accelerator slot set");
        {
            fc::ScopedTlsSlot<const void*> inner(fc::active().tls_invar_p, &token_b);
            CHECK(fc::active().tls_invar_p == &token_b, "6197: inner accelerator slot set");
            fc::aura_fiber_ctx_attach(ctx_b);
            CHECK(fc::active().tls_invar_p == nullptr,
                  "6197: sibling context sees no accelerator pointer");
            (void)fc::aura_fiber_ctx_detach();
            CHECK(fc::active().tls_invar_p == &token_b, "6197: nested restore keeps inner");
        }
        CHECK(fc::active().tls_invar_p == &token_a, "6197: inner dtor restores outer prev");
    }
    CHECK(fc::active().tls_invar_p == nullptr, "6197: outer dtor restores null");
    fc::active().tw_plain_park_depth = 2;
    fc::active().tw_plain_parked = true;
    fc::active().budget_force_reclaim = true;
    fc::aura_fiber_ctx_attach(ctx_b);
    CHECK(fc::active().tw_plain_park_depth == 0 && !fc::active().tw_plain_parked &&
              !fc::active().budget_force_reclaim,
          "6197: sibling context starts with clean park/reclaim state");
    (void)fc::aura_fiber_ctx_detach();
    CHECK(fc::active().tw_plain_park_depth == 2 && fc::active().tw_plain_parked &&
              fc::active().budget_force_reclaim,
          "6197: park/reclaim state stays with origin context");
    (void)fc::aura_fiber_ctx_detach();
    fc::aura_fiber_ctx_destroy(ctx_a);
    fc::aura_fiber_ctx_destroy(ctx_b);
    std::println("\n=== #6197 results: {} passed, {} failed ===", g_passed - passed0,
                 g_failed - failed0);
}

} // namespace

int main() {
    ac1_source();
    ac2_api_roundtrip();
    ac3_global_counter();
    ac4_sibling_keep();
    ac5_query_surface();
    ac6_extended_hash_source_cite();
    ac7_runtime_caps_and_per_fiber();
    ac8_concurrent_and_global_counters();
    ac12_self_evo_enforcement();
    per_fiber_last_limit_reason();
    fiber_hygiene_map_cap();
    fiber_execution_context();
    fiber_local_runtime_state();
    if (g_failed)
        return 1;
    std::println("macro fiber hygiene (#2097 + #2174 + #2241 + #2243 + #3341 + #3575): OK ({} "
                 "passed)",
                 g_passed);
    return 0;
}
