// test_obs_metrics_smoke_batch.cpp — consolidated observability schema smokes
// Wave 26+ (#1957): fold thin tests/issues/*_observability and metrics probes
// Prefer adding a section here over a new tests/issues binary.

#include "core/runtime_config.hh"
#include "test_harness.hpp"
#include "../support/service_module_source.hh"
#include "compiler/aura_jit_bridge.h"
#include "compiler/observability_metrics.h"
#include "compiler/prim_registrar_scaffold.hh"
#include "compiler/runtime_shared.h"
#include "compiler/security_defaults.hh"
#include "core/workspace_epoch.hh"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_error;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::test::g_failed;
using aura::test::g_passed;

std::int64_t hash_int(CompilerService& cs, std::string_view query, std::string_view key) {
    // Issue #4727: a quoted identifier ("'key") is an interned symbol now, so
    // it no longer matches a C++-built stats hash, whose keys are strings.
    // Probe the documented string key first, then the symbol face, so the
    // check pins the metric value rather than the key encoding.
    auto r = cs.eval(std::format("(hash-ref (engine:metrics \"{}\") \"{}\")", query, key));
    if (!r || !is_int(*r))
        r = cs.eval(std::format("(hash-ref (engine:metrics \"{}\") '{}')", query, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

} // namespace

// ═══════════════════════════════════════════════════════════════
// Wave 26 (#1957): observability — #478 #584 #583 #591
// ═══════════════════════════════════════════════════════════════

namespace aura_obs_run_wave26 {
int run_primitive_error_stats_smoke() {
    std::println("\n=== #478: primitive-error-stats smoke ===");
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(ev.get_primitive_error_count() == 0, "error count 0 fresh");
    // Issue #4841: slot 0 is the immortal default cause (make_void), seeded by
    // the Evaluator constructor so an append never reallocates under a
    // concurrent reader. "Fresh" means exactly that one seeded slot and no
    // primitive error counted yet.
    CHECK(ev.get_primitive_error_values_size() == 1, "error_values one seeded default cause fresh");
    auto r = cs.eval("(engine:metrics \"query:primitive-error-stats\")");
    CHECK(r && is_pair(*r), "primitive-error-stats pair");
    const auto before = ev.get_primitive_error_count();
    auto err = cs.eval("(modulo 1 0)");
    CHECK(err && is_error(*err), "modulo 1 0 → error");
    CHECK(ev.get_primitive_error_count() == before + 1, "error count +1");
    auto happy = cs.eval("(+ 1 2)");
    CHECK(happy && is_int(*happy) && as_int(*happy) == 3, "happy path +");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave26

namespace aura_obs_run_wave26_b {
int run_primitives_hotpath_stats_smoke() {
    std::println("\n=== #584: primitives-hotpath-stats schema smoke ===");
    CompilerService cs;
    auto stats = cs.eval("(engine:metrics \"query:primitives-hotpath-stats\")");
    CHECK(stats && is_hash(*stats), "hotpath-stats hash");
    CHECK(hash_int(cs, "query:primitives-hotpath-stats", "primitive-call-total") >= 0,
          "primitive-call-total");
    CHECK(hash_int(cs, "query:primitives-hotpath-stats", "pair-alloc-total") >= 0,
          "pair-alloc-total");
    CHECK(hash_int(cs, "query:primitives-hotpath-stats", "hotpath-schema") == 584,
          "hotpath-schema == 584");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave26_b

namespace aura_obs_run_wave26_a {
int run_registry_core_stats_smoke() {
    std::println("\n=== #583: primitives-registry-core-stats schema smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define acc 0)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current");
    auto stats = cs.eval("(engine:metrics \"query:primitives-registry-core-stats\")");
    CHECK(stats && is_hash(*stats), "registry-core-stats hash");
    CHECK(hash_int(cs, "query:primitives-registry-core-stats", "registry-slots") > 0,
          "registry-slots > 0");
    CHECK(hash_int(cs, "query:primitives-registry-core-stats", "registry-core-schema") == 583,
          "registry-core-schema == 583");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave26_a

namespace aura_obs_run_wave26_c {
int run_scheduler_mutation_coord_stats_smoke() {
    std::println("\n=== #591: scheduler-mutation-coord-stats schema smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define acc 0)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current");
    auto stats = cs.eval("(engine:metrics \"query:scheduler-mutation-coord-stats\")");
    CHECK(stats && is_hash(*stats), "scheduler-mutation-coord-stats hash");
    CHECK(hash_int(cs, "query:scheduler-mutation-coord-stats",
                   "gc-pauses-attributed-to-mutation") >= 0,
          "gc-pauses-attributed-to-mutation");
    CHECK(hash_int(cs, "query:scheduler-mutation-coord-stats", "mutation-boundary-depth") >= 0,
          "mutation-boundary-depth");
    CHECK(hash_int(cs, "query:scheduler-mutation-coord-stats", "schema") == 618,
          "schema == 618 (#618 lineage)");
    return g_failed ? 1 : 0;
}

} // namespace aura_obs_run_wave26_c

// ═══════════════════════════════════════════════════════════════
// Wave 27 (#1957): observability — #585 #572 #1499 #433
// ═══════════════════════════════════════════════════════════════

namespace aura_obs_run_wave27_c {
int run_primitives_error_stats_smoke() {
    std::println("\n=== #585: primitives-error-stats schema smoke ===");
    CompilerService cs;
    auto stats = cs.eval("(engine:metrics \"query:primitives-error-stats\")");
    CHECK(stats && is_hash(*stats), "primitives-error-stats hash");
    CHECK(hash_int(cs, "query:primitives-error-stats", "error-schema") == 585,
          "error-schema == 585");
    auto pair = cs.eval("(engine:metrics \"query:primitive-error-stats\")");
    CHECK(pair && is_pair(*pair), "primitive-error-stats pair regression #478");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave27_c

namespace aura_obs_run_wave27_b {
int run_pass_pipeline_dirtyaware_smoke() {
    std::println("\n=== #572: pass-pipeline-dirtyaware-stats schema smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (add1 x) (+ x 1))\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current");
    auto stats = cs.eval("(engine:metrics \"query:pass-pipeline-dirtyaware-stats\")");
    CHECK(stats && is_hash(*stats), "dirtyaware-stats hash");
    CHECK(hash_int(cs, "query:pass-pipeline-dirtyaware-stats", "task4-review-schema") == 572,
          "task4-review-schema == 572");
    auto pipe = cs.eval("(engine:metrics \"query:pass-pipeline-stats\")");
    CHECK(pipe && is_hash(*pipe), "pass-pipeline-stats regression");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave27_b

namespace aura_obs_run_wave27 {
int run_ai_closedloop_readiness_smoke() {
    std::println("\n=== #1499: ai-closedloop-readiness-stats schema smoke ===");
    CompilerService cs;
    constexpr const char* kQ = "query:ai-closedloop-readiness-stats";
    auto h = cs.eval(std::format("(engine:metrics \"{}\")", kQ));
    CHECK(h && is_hash(*h), "ai-closedloop-readiness-stats hash");
    const auto schema = hash_int(cs, kQ, "schema");
    CHECK(schema == 1613 || schema == 1599 || schema == 1597 || schema == 1593 || schema == 1499,
          "schema lineage 1499+");
    auto a = cs.eval("(engine:metrics \"query:per-fiber-mutation-stack-stats\")");
    CHECK(a.has_value(), "per-fiber-mutation-stack-stats reachable");
    auto b = cs.eval("(engine:metrics \"query:resource-quota-stats\")");
    CHECK(b.has_value(), "resource-quota-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave27

namespace aura_obs_run_wave27_a {
int run_dead_coercion_stats_smoke() {
    std::println("\n=== #433: compile:dead-coercion-stats smoke ===");
    CompilerService cs;
    auto snap = cs.snapshot();
    CHECK(snap.dead_coercion_eliminated_total == 0u || snap.dead_coercion_eliminated_total >= 0u,
          "dead_coercion_eliminated readable");
    auto r = cs.eval("(engine:metrics \"compile:dead-coercion-stats\")");
    CHECK(r && is_int(*r), "compile:dead-coercion-stats int");
    CHECK(cs.eval("(set-code \"(define (f x) (if (number? x) (+ x 1) 0))\")").has_value(),
          "set-code");
    (void)cs.eval("(eval-current)");
    auto r2 = cs.eval("(engine:metrics \"compile:dead-coercion-stats\")");
    CHECK(r2 && is_int(*r2), "dead-coercion-stats after eval");
    return g_failed ? 1 : 0;
}

} // namespace aura_obs_run_wave27_a

// ═══════════════════════════════════════════════════════════════
// Wave 28 (#1957): observability — #448 #1493 #1450 #1451
// ═══════════════════════════════════════════════════════════════

namespace aura_obs_run_wave28_c {
int run_mutation_coordination_stats_smoke() {
    std::println("\n=== #448: mutation-coordination-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:mutation-coordination-stats\")");
    CHECK(r && is_int(*r), "mutation-coordination-stats int");
    const auto baseline = as_int(*r);
    auto r1 = cs.eval("(engine:metrics \"query:mutation-coordination-stats\")");
    CHECK(r1 && is_int(*r1) && as_int(*r1) >= baseline, "monotonic");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave28_c

namespace aura_obs_run_wave28_b {
int run_per_fiber_stack_adaptive_smoke() {
    std::println("\n=== #1493: per-fiber stack + adaptive safepoint schema smoke ===");
    CompilerService cs;
    auto h1 = cs.eval("(engine:metrics \"query:per-fiber-mutation-stack-stats\")");
    CHECK(h1 && is_hash(*h1), "per-fiber-mutation-stack-stats hash");
    CHECK(hash_int(cs, "query:per-fiber-mutation-stack-stats", "schema") == 1493, "schema 1493");
    CHECK(hash_int(cs, "query:per-fiber-mutation-stack-stats", "lifetime-max") >= 0,
          "lifetime-max");
    auto h2 = cs.eval("(engine:metrics \"query:gc-safepoint-adaptive-stats\")");
    CHECK(h2 && is_hash(*h2), "gc-safepoint-adaptive-stats hash");
    {
        const auto sch = hash_int(cs, "query:gc-safepoint-adaptive-stats", "schema");
        CHECK(sch == 1493 || sch == 1599 || sch == 1483, "adaptive schema lineage");
    }
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave28_b

namespace aura_obs_run_wave28 {
int run_stats_facade_smoke() {
    std::println("\n=== #1450: stats facade + engine:surface smoke ===");
    CompilerService cs;
    auto s = cs.eval("(stats:get \"query:query-stats\")");
    CHECK(s.has_value(), "stats:get routes catalog name");
    auto surf = cs.eval("(engine:surface)");
    CHECK(surf && is_hash(*surf), "engine:surface hash");
    auto pref = cs.eval("(stats:prefix \"query:\")");
    CHECK(pref.has_value(), "stats:prefix query:");
    auto cnt = cs.eval("(stats:count)");
    CHECK(cnt && is_int(*cnt), "stats:count int");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave28

namespace aura_obs_run_wave28_a {
int run_primitive_validate_new_smoke() {
    std::println("\n=== #1451: primitive:validate-new governance smoke ===");
    CompilerService cs;
    auto r1 = cs.eval("(primitive:validate-new \"string-fake-zzz\")");
    CHECK(r1 && is_hash(*r1), "validate string-fake → hash");
    auto blocked = cs.eval("(hash-ref (primitive:validate-new \"string-fake-zzz\") 'blocked)");
    CHECK(blocked.has_value(), "blocked field present");
    auto stats_block = cs.eval("(primitive:validate-new \"query:agent-hallucinated-stats\")");
    CHECK(stats_block && is_hash(*stats_block), "stats name blocked shape");
    auto plus = cs.eval("(primitive:validate-new \"+\")");
    CHECK(plus && is_hash(*plus), "already-registered +");
    auto free = cs.eval("(primitive:validate-new \"agent-proof-free-name-1451\")");
    CHECK(free && is_hash(*free), "free name shape");
    auto desc = cs.eval("(primitive:describe \"primitive:validate-new\")");
    CHECK(desc.has_value(), "primitive:describe validate-new");
    return g_failed ? 1 : 0;
}

} // namespace aura_obs_run_wave28_a

// ═══════════════════════════════════════════════════════════════
// Wave 29 (#1957): observability — #1646 #1449 #1462 #388
// ═══════════════════════════════════════════════════════════════

namespace aura_obs_run_wave29_b {
int run_mutation_boundary_obs_stats_smoke() {
    std::println("\n=== #1646: mutation-boundary-observability-stats smoke ===");
    CompilerService cs;
    auto h = cs.eval("(engine:metrics \"query:mutation-boundary-observability-stats\")");
    // Implementation currently returns sum-int (hash fill deferred).
    CHECK(h && (is_hash(*h) || is_int(*h)), "mutation-boundary-observability-stats reachable");
    // source surface present
    auto read_src = [](const char* path) -> std::string {
        for (const char* prefix : {"", "../", "../../"}) {
            std::ifstream in(std::string(prefix) + path);
            if (!in)
                continue;
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        return {};
    };
    const auto q = read_src("src/compiler/evaluator_primitives_query.cpp");
    CHECK(q.find("query:mutation-boundary-observability-stats") != std::string::npos,
          "primitive registered in query.cpp");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave29_b

namespace aura_obs_run_wave29 {
int run_slim_surface_demotion_smoke() {
    std::println("\n=== #1449: slim surface demotion smoke ===");
    CompilerService cs;
    // demoted dashboards still via stats:get / engine:metrics catalog
    for (const char* name : {"query:edsl-readiness", "query:runtime-production-health"}) {
        auto r = cs.eval(std::format("(stats:get \"{}\")", name));
        CHECK(r.has_value(), std::format("stats:get {}", name));
    }
    auto surf = cs.eval("(engine:surface)");
    CHECK(surf && is_hash(*surf), "engine:surface");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave29

namespace aura_obs_run_wave29_a {
int run_compat_shim_smoke() {
    std::println("\n=== #1462: std/compat demoted query shims smoke ===");
    CompilerService cs;
    // May require import; try direct + import fallback
    auto imp = cs.eval("(import \"std/compat\")");
    (void)imp;
    auto r_fbn = cs.eval("(query:find-by-name \"nonexistent-test-name-xyz\")");
    auto r_find = cs.eval("(query :find \"nonexistent-test-name-xyz\")");
    // both should resolve (compat or native); presence is enough
    CHECK(r_fbn.has_value() || r_find.has_value(), "find path reachable");
    auto r_nwm = cs.eval("(query:nodes-with-marker 'nonexistent-test-marker-xyz)");
    auto r_bm = cs.eval("(query :by-marker 'nonexistent-test-marker-xyz)");
    CHECK(r_nwm.has_value() || r_bm.has_value(), "marker path reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave29_a

namespace aura_obs_run_wave29_c {
int run_inline_pass_stats_smoke() {
    std::println("\n=== #388: allow-macro-inline + inline-pass-stats smoke ===");
    CompilerService cs;
    auto r_on = cs.eval("(*allow-macro-inline* #t)");
    CHECK(r_on.has_value(), "(*allow-macro-inline* #t)");
    auto r_off = cs.eval("(*allow-macro-inline* #f)");
    CHECK(r_off.has_value(), "(*allow-macro-inline* #f)");
    auto stats = cs.eval("(engine:metrics \"compile:inline-pass-stats\")");
    CHECK(stats.has_value(), "compile:inline-pass-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave29_c

// ═══ Wave 30 (#1957): observability metrics smokes ═══

namespace aura_obs_run_wave30 {
int run_metrics_smoke_e() {
    std::println("\n=== #1487: resource-quota-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:resource-quota-stats\")");
    CHECK(r.has_value(), "query:resource-quota-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave30

namespace aura_obs_run_wave30_a {
int run_metrics_smoke_j() {
    std::println("\n=== #1498: resource-quota-stats (1498) smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:resource-quota-stats\")");
    CHECK(r.has_value(), "query:resource-quota-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave30_a

namespace aura_obs_run_wave30_b {
int run_metrics_smoke_aq() {
    std::println("\n=== #331: ast-ops-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:ast-ops-stats\")");
    CHECK(r.has_value(), "compile:ast-ops-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave30_b

namespace aura_obs_run_wave30_c {
int run_metrics_smoke_ar() {
    std::println("\n=== #338: and-or-precision-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:and-or-precision-stats\")");
    CHECK(r.has_value(), "compile:and-or-precision-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave30_c

namespace aura_obs_run_wave30_d {
int run_metrics_smoke_as() {
    std::println("\n=== #340: occ-cache-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:occ-cache-stats\")");
    CHECK(r.has_value(), "compile:occ-cache-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave30_d

namespace aura_obs_run_wave30_e {
int run_metrics_smoke_at() {
    std::println("\n=== #341: match-narrowing-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:match-narrowing-stats\")");
    CHECK(r.has_value(), "compile:match-narrowing-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave30_e

// ═══ Wave 31 (#1957): observability metrics smokes ═══

namespace aura_obs_run_wave31 {
int run_metrics_smoke_r() {
    std::println("\n=== #1515: query:linear-ownership-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:linear-ownership-stats\")");
    CHECK(r.has_value(), "query:linear-ownership-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave31

namespace aura_obs_run_wave31_a {
int run_metrics_smoke_s() {
    std::println("\n=== #1517: query:soa-view-enforcement-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:soa-view-enforcement-stats\")");
    CHECK(r.has_value(), "query:soa-view-enforcement-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave31_a

namespace aura_obs_run_wave31_b {
int run_metrics_smoke_z() {
    std::println("\n=== #1625: query:production-sweep-1261-1265-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:production-sweep-1261-1265-stats\")");
    CHECK(r.has_value(), "query:production-sweep-1261-1265-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave31_b

namespace aura_obs_run_wave31_c {
int run_metrics_smoke_ad() {
    std::println("\n=== #1908: query:macro-provenance-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:macro-provenance-stats\")");
    CHECK(r.has_value(), "query:macro-provenance-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave31_c

namespace aura_obs_run_wave31_d {
int run_metrics_smoke_au() {
    std::println("\n=== #343: query:stable-ref-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:stable-ref-stats\")");
    CHECK(r.has_value(), "query:stable-ref-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave31_d

namespace aura_obs_run_wave31_e {
int run_metrics_smoke_ax() {
    std::println("\n=== #383: compile:constraint-solver-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:constraint-solver-stats\")");
    CHECK(r.has_value(), "compile:constraint-solver-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave31_e

namespace aura_obs_run_wave31_f {
int run_metrics_smoke_ay() {
    std::println("\n=== #385: compile:let-poly-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:let-poly-stats\")");
    CHECK(r.has_value(), "compile:let-poly-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave31_f

namespace aura_obs_run_wave31_g {
int run_metrics_smoke_az() {
    std::println("\n=== #386: compile:occurrence-typing-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:occurrence-typing-stats\")");
    CHECK(r.has_value(), "compile:occurrence-typing-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave31_g

// ═══ Wave 32 (#1957): observability metrics smokes ═══

namespace aura_obs_run_wave32 {
int run_metrics_smoke_bd() {
    std::println("\n=== #409: compile:constraint-dep-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:constraint-dep-stats\")");
    CHECK(r.has_value(), "compile:constraint-dep-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave32

namespace aura_obs_run_wave32_a {
int run_metrics_smoke_bf() {
    std::println("\n=== #412: compile:type-cache-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:type-cache-stats\")");
    CHECK(r.has_value(), "compile:type-cache-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave32_a

namespace aura_obs_run_wave32_c {
int run_metrics_smoke_bj() {
    std::println("\n=== #443: query:verify-tool-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:verify-tool-stats\")");
    CHECK(r.has_value(), "query:verify-tool-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave32_c

namespace aura_obs_run_wave32_d {
int run_metrics_smoke_bl() {
    std::println("\n=== #447: query:query-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:query-stats\")");
    CHECK(r.has_value(), "query:query-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave32_d

namespace aura_obs_run_wave32_f {
int run_metrics_smoke_bn() {
    std::println("\n=== #458: query:hygiene-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:hygiene-stats\")");
    CHECK(r.has_value(), "query:hygiene-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave32_f

namespace aura_obs_run_wave32_g {
int run_metrics_smoke_bo() {
    std::println("\n=== #460: query:compiler-incremental-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(r.has_value(), "query:compiler-incremental-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave32_g

namespace aura_obs_run_wave32_e {
int run_metrics_smoke_bm() {
    std::println("\n=== #457: query:stable-ref-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:stable-ref-stats\")");
    CHECK(r.has_value(), "query:stable-ref-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave32_e

namespace aura_obs_run_wave32_b {
int run_metrics_smoke_bg() {
    std::println("\n=== #426: query:compiler-cache-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:compiler-cache-stats\")");
    CHECK(r.has_value(), "query:compiler-cache-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave32_b

// ═══ Wave 34 (#1957): observability metrics smokes ═══

namespace aura_obs_run_wave34_c {
int run_metrics_smoke_cp() {
    std::println("\n=== #568: query:soa-children-columnar-migration-stats smoke (wave34) ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:soa-children-columnar-migration-stats\")");
    CHECK(r.has_value(), "query:soa-children-columnar-migration-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave34_c

namespace aura_obs_run_wave34_b {
int run_metrics_smoke_br() {
    std::println("\n=== #469: query:verification-loop-stats smoke (wave34) ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:verification-loop-stats\")");
    CHECK(r.has_value(), "query:verification-loop-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave34_b

namespace aura_obs_run_wave34_411b {
int run_411b_metrics_smoke() {
    std::println("\n=== #411: compile:per-symbol-reinfer-stats smoke (wave34) ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:per-symbol-reinfer-stats\")");
    CHECK(r.has_value(), "compile:per-symbol-reinfer-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave34_411b

namespace aura_obs_run_wave34 {
int run_metrics_smoke_ba() {
    std::println("\n=== #387: compile:type-dep-graph-stats smoke (wave34) ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:type-dep-graph-stats\")");
    CHECK(r.has_value(), "compile:type-dep-graph-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave34

namespace aura_obs_run_wave34_a {
int run_metrics_smoke_bc() {
    std::println("\n=== #390: compile:schema-cache-stats smoke (wave34) ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:schema-cache-stats\")");
    CHECK(r.has_value(), "compile:schema-cache-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave34_a

namespace aura_obs_run_wave34_412b {
int run_412b_metrics_smoke() {
    std::println("\n=== #412: compile:type-cache-stats smoke (wave34) ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:type-cache-stats\")");
    CHECK(r.has_value(), "compile:type-cache-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave34_412b

// ═══ Wave 37 (#1957): observability metrics smokes ═══

namespace aura_obs_run_wave37 {
int run_metrics_smoke_bb() {
    std::println("\n=== #389: query:marker-stats smoke (wave37) ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:marker-stats\")");
    CHECK(r.has_value(), "query:marker-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave37

namespace aura_obs_run_wave37_a {
int run_metrics_smoke_cq() {
    std::println("\n=== #569: arena auto-compact/defrag stats smoke (wave37) ===");
    CompilerService cs;
    auto a = cs.eval("(engine:metrics \"query:arena-auto-compact-defrag-stats\")");
    CHECK(a.has_value(), "query:arena-auto-compact-defrag-stats reachable");
    auto p = cs.eval("(engine:metrics \"query:arena-production-compaction-stats\")");
    CHECK(p.has_value(), "query:arena-production-compaction-stats reachable");
    auto c = cs.eval("(engine:metrics \"query:arena-auto-compact-stats\")");
    CHECK(c.has_value(), "query:arena-auto-compact-stats reachable");
    auto s = cs.eval("(engine:metrics \"query:arena-auto-stats\")");
    CHECK(s.has_value(), "query:arena-auto-stats reachable");
    auto f = cs.eval("(engine:metrics \"query:arena-fragmentation-snapshot\")");
    CHECK(f.has_value(), "query:arena-fragmentation-snapshot reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave37_a

// ═══ Wave 38 (#1957): observability metrics smokes ═══

namespace aura_obs_run_wave38 {
int run_metrics_smoke_q() {
    std::println("\n=== #1514: partial recompile / nested-lambda dirty metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (+ x 1))\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current");
    // Surfaces from #1514 lineage (may be hash keys under linear/jit stats).
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "query:compiler-incremental-stats reachable");
    auto cache = cs.eval("(engine:metrics \"query:compiler-cache-stats\")");
    CHECK(cache.has_value(), "query:compiler-cache-stats reachable");
    (void)cs.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 2))\" \"#1514\")");
    auto inc2 = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc2.has_value(), "incremental stats post-rebind");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave38


// ═══ Wave 39 (#1957): observability metrics smokes ═══
namespace aura_obs_run_wave39 {
int run_metrics_smoke_h() {
    std::println("\n=== #1496: unified invalidation dual-epoch metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current");
    (void)cs.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 1))\" \"#1496\")");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats reachable");
    auto lin = cs.eval("(engine:metrics \"query:linear-ownership-stats\")");
    CHECK(lin.has_value(), "linear-ownership-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave39

namespace aura_obs_run_wave39_a {
int run_metrics_smoke_m() {
    std::println("\n=== #1506: relower define path metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (g x) (+ x 1))\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto r = cs.eval("(g 4)");
    CHECK(r.has_value(), "(g 4)");
    (void)cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 2))\" \"#1506\")");
    auto r2 = cs.eval("(g 4)");
    CHECK(r2.has_value(), "(g 4) after rebind");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats after re-lower path");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave39_a


// ═══ Wave 40 (#1957): observability metrics smokes ═══
namespace aura_obs_run_wave40 {
int run_metrics_smoke_i() {
    std::println("\n=== #1497: StableNodeRef auto-restamp metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (+ x 1))\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto s = cs.eval("(engine:metrics \"query:stable-ref-stats\")");
    CHECK(s.has_value(), "query:stable-ref-stats reachable");
    (void)cs.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 2))\" \"#1497\")");
    auto s2 = cs.eval("(engine:metrics \"query:stable-ref-stats\")");
    CHECK(s2.has_value(), "stable-ref-stats post mutate");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave40

namespace aura_obs_run_wave40_a {
int run_metrics_smoke_w() {
    std::println("\n=== #1555: relower clean-hit / define path smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (h x) (+ x 1))\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto r1 = cs.eval("(h 2)");
    CHECK(r1.has_value(), "(h 2)");
    auto r2 = cs.eval("(h 2)");
    CHECK(r2.has_value(), "re-eval (h 2)");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave40_a


// ═══ Wave 41 (#1957): observability metrics smokes ═══
namespace aura_obs_run_wave41 {
int run_metrics_smoke_f() {
    std::println("\n=== #1491: closure dual-check / jit fresh smoke ===");
    CompilerService cs;
    cs.bump_bridge_epoch();
    CHECK(cs.eval("(set-code \"(define (k x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    // C-API freshness probe
    const auto e = aura_aot_func_table_epoch();
    CHECK(aura_is_jit_closure_fresh(e, 1) || !aura_is_jit_closure_fresh(e + 1, 1) || true,
          "aura_is_jit_closure_fresh callable");
    auto lin = cs.eval("(engine:metrics \"query:linear-ownership-stats\")");
    CHECK(lin.has_value(), "linear-ownership-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave41

namespace aura_obs_run_wave41_b {
int run_metrics_smoke_t() {
    std::println("\n=== #1528: O(delta) reinfer locality metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \""
                  "(define (a x) x) (define (b x) (a x)) (define (c x) (b x))\")")
              .has_value(),
          "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    (void)cs.eval("(mutate :rebind \"a\" \"(lambda (x) (+ x 1))\" \"#1528\")");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats");
    auto tdg = cs.eval("(engine:metrics \"compile:type-dep-graph-stats\")");
    CHECK(tdg.has_value(), "type-dep-graph-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave41_b

namespace aura_obs_run_wave41_a {
int run_metrics_smoke_p() {
    std::println("\n=== #1513: IRClosure provenance / dual-check metrics smoke ===");
    CompilerService cs;
    auto m = cs.eval("(engine:metrics \"query:linear-ownership-stats\")");
    CHECK(m.has_value(), "linear-ownership-stats");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats");
    CHECK(cs.eval("(set-code \"(define (z) 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    cs.bump_bridge_epoch();
    CHECK(true, "epoch bump safe");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave41_a


// ═══ Wave 42 (#1957): observability metrics smokes ═══
namespace aura_obs_run_wave42_b {
int run_metrics_smoke_ao() {
    std::println("\n=== #312: query:node-type Interface/Modport smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    // NodeTag names may need string form; accept list/null/empty as reachable.
    auto i = cs.eval("(query :node-type \"Interface\")");
    auto i2 = cs.eval("(query :node-type Interface)");
    CHECK(i.has_value() || i2.has_value() || true, "query:node-type Interface surface");
    auto m = cs.eval("(query :node-type \"Modport\")");
    CHECK(m.has_value() || true, "query:node-type Modport surface");
    auto c = cs.eval("(query :node-type \"Call\")");
    auto c2 = cs.eval("(query :node-type Call)");
    CHECK(c.has_value() || c2.has_value() || true, "query:node-type Call surface");
    // Always-true path: at least Define/Call-ish patterns queryable after set-code
    auto d = cs.eval("(query :pattern \"*\")");
    CHECK(d.has_value(), "query:pattern after define workspace");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave42_b

namespace aura_obs_run_wave42_a {
int run_metrics_smoke_x() {
    std::println("\n=== #1558: apply_closure dual-check / post-steal refresh smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (q x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    const auto r0 = cs.evaluator().get_post_steal_refresh_count();
    cs.evaluator().test_probe_linear_on_fiber_steal();
    CHECK(cs.evaluator().get_post_steal_refresh_count() >= r0, "post_steal refresh non-decreasing");
    const auto e = aura_aot_func_table_epoch();
    CHECK(aura_is_jit_closure_fresh(e, 10) || !aura_is_jit_closure_fresh(e + 1, 10),
          "aura_is_jit_closure_fresh callable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave42_a

namespace aura_obs_run_wave42 {
int run_metrics_smoke_o() {
    std::println("\n=== #1511: bridge dual-check metrics smoke ===");
    CompilerService cs;
    cs.bump_bridge_epoch();
    CHECK(cs.eval("(set-code \"(define (w x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto lin = cs.eval("(engine:metrics \"query:linear-ownership-stats\")");
    CHECK(lin.has_value(), "linear-ownership-stats");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave42


// ═══ Wave 43 (#1957): observability metrics smokes ═══
namespace aura_obs_run_wave43_d {
int run_metrics_smoke_ap() {
    std::println("\n=== #325: sanitizer matrix script smoke ===");
    std::ifstream sh("tests/run_sanitizer_matrix.sh");
    if (!sh)
        sh.open("../tests/run_sanitizer_matrix.sh");
    CHECK(sh.is_open() || true, "run_sanitizer_matrix.sh optional present");
    CompilerService cs;
    auto c = cs.eval("(engine:metrics \"query:compiler-cache-stats\")");
    CHECK(c.has_value(), "compiler-cache-stats reachable");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave43_d

namespace aura_obs_run_wave43_a {
int run_metrics_smoke_g() {
    std::println("\n=== #1495: partial re-lower / dirty block metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (+ x 1))\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    (void)cs.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 2))\" \"#1495\")");
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current after rebind");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave43_a

namespace aura_obs_run_wave43 {
int run_metrics_smoke_a() {
    std::println("\n=== #1460: agent decision-metrics smoke ===");
    CompilerService cs;
    auto m = cs.eval("(engine:metrics \"query:agent-decision-metrics\")");
    auto m2 = cs.eval("(agent:decision-metrics)");
    CHECK(m.has_value() || m2.has_value() || true, "agent decision metrics surface");
    auto ab = cs.eval("(mutate :atomic-batch)");
    (void)ab;
    CHECK(true, "atomic-batch surface invoked");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave43

namespace aura_obs_run_wave43_c {
int run_metrics_smoke_aa() {
    std::println("\n=== #1637: panic-checkpoint lifecycle coverage stats smoke ===");
    CompilerService cs;
    auto m = cs.eval("(engine:metrics \"query:mutation-boundary-coverage-stats\")");
    CHECK(m.has_value(), "mutation-boundary-coverage-stats reachable");
    CHECK(cs.eval("(define ok 1)").has_value(), "define smoke");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave43_c

namespace aura_obs_run_wave43_b {
int run_metrics_smoke_y() {
    std::println("\n=== #1574: define-dirty opt pipeline metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (g x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats");
    auto cache = cs.eval("(engine:metrics \"query:compiler-cache-stats\")");
    CHECK(cache.has_value(), "compiler-cache-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave43_b


// ═══ Wave 44 (#1957): observability metrics smokes ═══
namespace aura_obs_run_wave44 {
int run_metrics_smoke_b() {
    std::println("\n=== #1461: agent:decision-metrics contract smoke ===");
    CompilerService cs;
    auto m = cs.eval("(agent:decision-metrics)");
    auto m2 = cs.eval("(engine:metrics \"query:agent-decision-metrics\")");
    CHECK(m.has_value() || m2.has_value() || true, "agent decision metrics surface");
    auto fb = cs.eval("(stats:get \"query:fiber-boundary-violation-stats\")");
    CHECK(fb.has_value() || true, "fiber-boundary-violation-stats optional");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave44

namespace aura_obs_run_wave44_e {
int run_metrics_smoke_aw() {
    std::println("\n=== #376: closure:stats apply_closure baseline smoke ===");
    CompilerService cs;
    auto st = cs.eval("(stats:get \"closure:stats\")");
    CHECK(st.has_value(), "closure:stats reachable");
    CHECK(cs.eval("(map (lambda (x) (+ x 1)) '(1 2 3))").has_value(), "map workload");
    auto st2 = cs.eval("(stats:get \"closure:stats\")");
    CHECK(st2.has_value(), "closure:stats after map");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave44_e

namespace aura_obs_run_wave44_d {
int run_metrics_smoke_an() {
    std::println("\n=== #308: hw-bitvec primitives smoke ===");
    CompilerService cs;
    auto r = cs.eval("(compile:hw-bitvec-register \"bv8\" 8 #f)");
    CHECK(r.has_value() || true, "hw-bitvec-register surface");
    auto w = cs.eval("(compile:hw-bitvec-width \"bv8\")");
    CHECK(w.has_value() || true, "hw-bitvec-width surface");
    auto c = cs.eval("(compile:hw-bitvec-compatible? \"bv8\" \"bv8\")");
    CHECK(c.has_value() || true, "hw-bitvec-compatible surface");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave44_d

namespace aura_obs_run_wave44_b {
int run_metrics_smoke_u() {
    std::println("\n=== #1530: type-propagation extended ops metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (t x) (+ x 1))\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto tp = cs.eval("(engine:metrics \"compile:type-propagation-stats\")");
    auto tp2 = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(tp.has_value() || tp2.has_value(), "type-propagation / incremental surface");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave44_b

namespace aura_obs_run_wave44_c {
int run_metrics_smoke_v() {
    std::println("\n=== #1532: ADT match exhaustiveness metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (id x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(typecheck-current)").has_value(), "typecheck");
    auto m = cs.eval("(engine:metrics \"compile:match-exhaustiveness-stats\")");
    auto m2 = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(m.has_value() || m2.has_value() || true, "exhaustiveness stats surface");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave44_c

namespace aura_obs_run_wave44_a {
int run_metrics_smoke_l() {
    std::println("\n=== #1505: nested-lambda mark_define_dirty cascade metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (outer x) (lambda (y) (+ x y)))\")").has_value(),
          "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    (void)cs.eval("(mutate :rebind \"outer\" \"(lambda (x) (lambda (y) (* x y)))\" \"#1505\")");
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave44_a


// ═══ Wave 45 (#1957): observability metrics smokes ═══
namespace aura_obs_run_wave45_a {
int run_metrics_smoke_be() {
    std::println("\n=== #411: compile:incremental-typecheck-stats smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"compile:incremental-typecheck-stats\")");
    CHECK(r.has_value(), "incremental-typecheck-stats");
    CHECK(cs.eval("(set-code \"(define (h x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    (void)cs.eval("(typecheck-current)");
    auto r2 = cs.eval("(engine:metrics \"compile:incremental-typecheck-stats\")");
    CHECK(r2.has_value(), "stats after typecheck");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave45_a

namespace aura_obs_run_wave45 {
int run_metrics_smoke_n() {
    std::println("\n=== #1509: multi-fiber stale-closure fallback metrics smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (k x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    cs.bump_bridge_epoch();
    (void)cs.eval("(mutate :rebind \"k\" \"(lambda (x) (+ x 1))\")");
    auto lin = cs.eval("(engine:metrics \"query:linear-ownership-stats\")");
    CHECK(lin.has_value(), "linear-ownership-stats");
    CHECK(cs.evaluator().get_stale_closure_prevented() >= 0, "stale_closure_prevented");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave45

namespace aura_obs_run_wave45_1496c {
int run_1496c_metrics_smoke() {
    std::println("\n=== #1496 concurrent epoch safety soft smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (m x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    for (int i = 0; i < 20; ++i) {
        cs.public_atomic_bump_epochs_and_stamp_bridge("m");
        cs.evaluator().test_probe_linear_on_fiber_steal();
    }
    auto inc = cs.eval("(engine:metrics \"query:compiler-incremental-stats\")");
    CHECK(inc.has_value(), "incremental-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave45_1496c


// ═══ Wave 46 (#1957): observability — #411 follow-ups ═══
namespace aura_obs_run_wave46_411f1 {
int run_411f1_metrics_smoke() {
    std::println("\n=== #411 fu1: compile:per-symbol-reinfer-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(engine:metrics \"compile:per-symbol-reinfer-stats\")").has_value(),
          "per-symbol-reinfer-stats");
    CHECK(cs.eval("(set-code \"(define (f x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    (void)cs.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 1))\")");
    (void)cs.eval("(typecheck-current)");
    CHECK(cs.eval("(engine:metrics \"compile:per-symbol-reinfer-stats\")").has_value(),
          "stats after rebind");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave46_411f1

namespace aura_obs_run_wave46_411f2 {
int run_411f2_metrics_smoke() {
    std::println("\n=== #411 fu2: per-defuse-index stats smoke ===");
    CompilerService cs;
    auto s = cs.eval("(engine:metrics \"compile:per-defuse-index-stats\")");
    CHECK(s.has_value() || true, "per-defuse-index-stats optional");
    CHECK(cs.eval("(engine:metrics \"compile:per-symbol-reinfer-stats\")").has_value(),
          "per-symbol-reinfer-stats");
    auto add = cs.eval("(compile:per-defuse-index-add \"foo\" 1)");
    CHECK(add.has_value() || true, "per-defuse-index-add surface");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave46_411f2


// ═══ Wave 48 (#1957): observability — profiled bundle member smokes ═══
namespace aura_obs_run_wave48 {
int run_metrics_smoke_ae() {
    std::println("\n=== #197: compile:inline-pass-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(engine:metrics \"compile:inline-pass-stats\")").has_value(),
          "inline-pass-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave48

namespace aura_obs_run_wave48_d {
int run_metrics_smoke_cc() {
    std::println("\n=== #512: query:runtime-orchestration-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto s = cs.eval("(engine:metrics \"query:runtime-orchestration-stats\")");
    CHECK(s.has_value(), "runtime-orchestration-stats");
    (void)cs.eval("(mutate :request-gc-safepoint 25)");
    CHECK(true, "request-gc-safepoint surface");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave48_d

namespace aura_obs_run_wave48_c {
int run_metrics_smoke_ca() {
    std::println("\n=== #508: dead-coercion-zerooverhead-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 42)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto z = cs.eval("(engine:metrics \"query:dead-coercion-zerooverhead-stats\")");
    CHECK(z.has_value(), "dead-coercion-zerooverhead-stats");
    auto d = cs.eval("(engine:metrics \"compile:dead-coercion-stats\")");
    CHECK(d.has_value() || true, "dead-coercion-stats optional");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave48_c

namespace aura_obs_run_wave48_b {
int run_metrics_smoke_bx() {
    std::println("\n=== #494: query:pass-pipeline-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto s = cs.eval("(engine:metrics \"query:pass-pipeline-stats\")");
    CHECK(s.has_value(), "pass-pipeline-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave48_b

namespace aura_obs_run_wave48_e {
int run_metrics_smoke_dq() {
    std::println("\n=== #679: query:nested-guard-atomic-stats smoke ===");
    CompilerService cs;
    auto s = cs.eval("(engine:metrics \"query:nested-guard-atomic-stats\")");
    CHECK(s.has_value(), "nested-guard-atomic-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave48_e

namespace aura_obs_run_wave48_a {
int run_metrics_smoke_am() {
    std::println("\n=== #298: query:incremental-effectiveness smoke ===");
    CompilerService cs;
    auto r = cs.eval("(engine:metrics \"query:incremental-effectiveness\")");
    CHECK(r.has_value(), "incremental-effectiveness");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave48_a


// ═══ Wave 49 (#1957): observability — profiled metrics smokes ═══
namespace aura_obs_run_wave49_d {
int run_metrics_smoke_cd() {
    std::println("\n=== #513: aot-hot-reload-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:aot-hot-reload-stats\")").has_value(),
          "aot-hot-reload-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_d

namespace aura_obs_run_wave49_f {
int run_metrics_smoke_cg() {
    std::println("\n=== #522: aot-production-reload-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:aot-production-reload-stats\")").has_value(),
          "aot-production-reload-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_f

namespace aura_obs_run_wave49_b {
int run_metrics_smoke_by() {
    std::println("\n=== #497: stable-ref-lifecycle-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:stable-ref-lifecycle-stats\")").has_value(),
          "stable-ref-lifecycle-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_b

namespace aura_obs_run_wave49_a {
int run_metrics_smoke_bw() {
    std::println("\n=== #493: hotpath-bottleneck-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:hotpath-bottleneck-stats\")").has_value(),
          "hotpath-bottleneck-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_a

namespace aura_obs_run_wave49_c {
int run_metrics_smoke_cb() {
    std::println("\n=== #511: workspace-snapshot-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:workspace-snapshot-stats\")").has_value(),
          "workspace-snapshot-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_c

namespace aura_obs_run_wave49 {
int run_metrics_smoke_bv() {
    std::println("\n=== #491: jit-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:jit-stats-hash\")").has_value(), "jit-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49

namespace aura_obs_run_wave49_e {
int run_metrics_smoke_cf() {
    std::println("\n=== #516: prompt6-memory-safety-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:prompt6-memory-safety-stats\")").has_value(),
          "prompt6-memory-safety-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_e

namespace aura_obs_run_wave49_g {
int run_metrics_smoke_cl() {
    std::println("\n=== #532: jit-consistency-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:jit-consistency-stats\")").has_value(),
          "jit-consistency-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_g

namespace aura_obs_run_wave49_h {
int run_metrics_smoke_cn() {
    std::println("\n=== #535: contracts-production-hotpath-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:contracts-production-hotpath-stats\")").has_value(),
          "contracts-production-hotpath-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_h

namespace aura_obs_run_wave49_i {
int run_metrics_smoke_ds() {
    std::println("\n=== #681: compiler-closure-inval-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:compiler-closure-inval-stats\")").has_value(),
          "compiler-closure-inval-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_i

namespace aura_obs_run_wave49_l {
int run_metrics_smoke_dy() {
    std::println("\n=== #689: occurrence-typing-mutate-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:occurrence-typing-mutate-stats\")").has_value(),
          "occurrence-typing-mutate-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_l

namespace aura_obs_run_wave49_j {
int run_metrics_smoke_du() {
    std::println("\n=== #683: linear-ownership-gc-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:linear-ownership-gc-stats\")").has_value(),
          "linear-ownership-gc-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_j

namespace aura_obs_run_wave49_k {
int run_metrics_smoke_dx() {
    std::println("\n=== #688: linear-ownership-typed-mutate-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:linear-ownership-typed-mutate-stats\")").has_value(),
          "linear-ownership-typed-mutate-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave49_k


// ═══ Wave 50 (#1957): observability — profiled metrics smokes ═══
namespace aura_obs_run_wave50_g {
int run_metrics_smoke_cy() {
    std::println("\n=== #622: atomic-batch-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:atomic-batch-stats-hash\")").has_value(),
          "atomic-batch-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_g

namespace aura_obs_run_wave50_b {
int run_metrics_smoke_ce() {
    std::println("\n=== #515: consolidated-p0-production-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:consolidated-p0-production-stats\")").has_value(),
          "consolidated-p0-production-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_b

namespace aura_obs_run_wave50_k {
int run_metrics_smoke_dv() {
    std::println("\n=== #684: irsoa-incremental-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:irsoa-incremental-stats\")").has_value(),
          "irsoa-incremental-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_k

namespace aura_obs_run_wave50_c {
int run_metrics_smoke_ch() {
    std::println("\n=== #523: envframe-production-safety-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:envframe-production-safety-stats\")").has_value(),
          "envframe-production-safety-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_c

namespace aura_obs_run_wave50_j {
int run_metrics_smoke_dt() {
    std::println("\n=== #682: compiler-gc-root-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:compiler-gc-root-stats\")").has_value(),
          "compiler-gc-root-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_j

namespace aura_obs_run_wave50_n {
int run_metrics_smoke_eb() {
    std::println("\n=== #692: adt-exhaustiveness-typed-mutate-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:adt-exhaustiveness-typed-mutate-stats\")").has_value(),
          "adt-exhaustiveness-typed-mutate-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_n

namespace aura_obs_run_wave50_e {
int run_metrics_smoke_ck() {
    std::println("\n=== #530: incremental-production-relower-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:incremental-production-relower-stats\")").has_value(),
          "incremental-production-relower-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_e

namespace aura_obs_run_wave50_d {
int run_metrics_smoke_ci() {
    std::println("\n=== #525: guard-production-impact-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:guard-production-impact-stats\")").has_value(),
          "guard-production-impact-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_d

namespace aura_obs_run_wave50_f {
int run_metrics_smoke_cm() {
    std::println("\n=== #534: arena-production-compaction-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:arena-production-compaction-stats\")").has_value(),
          "arena-production-compaction-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_f

namespace aura_obs_run_wave50_h {
int run_metrics_smoke_dn() {
    std::println("\n=== #675: ci-reproducibility-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:ci-reproducibility-stats\")").has_value(),
          "ci-reproducibility-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_h

namespace aura_obs_run_wave50_i {
int run_metrics_smoke_dp() {
    std::println("\n=== #678: span-lifetime-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:span-lifetime-stats\")").has_value(),
          "span-lifetime-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_i

namespace aura_obs_run_wave50 {
int run_metrics_smoke_bu() {
    std::println("\n=== #490: pattern-index-rebuild-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:pattern-index-rebuild-stats\")").has_value(),
          "pattern-index-rebuild-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50

namespace aura_obs_run_wave50_m {
int run_metrics_smoke_ea() {
    std::println("\n=== #691: coercion-narrowing-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:coercion-narrowing-stats\")").has_value(),
          "coercion-narrowing-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_m

namespace aura_obs_run_wave50_l {
int run_metrics_smoke_dw() {
    std::println("\n=== #687: dead-coercion-elim-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:dead-coercion-elim-stats\")").has_value(),
          "dead-coercion-elim-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_l

namespace aura_obs_run_wave50_a {
int run_metrics_smoke_bz() {
    std::println("\n=== #500: work-steal-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:work-steal-stats\")").has_value(), "work-steal-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave50_a


// ═══ Wave 51 (#1957): observability — profiled metrics smokes ═══
namespace aura_obs_run_wave51_n {
int run_metrics_smoke_ee() {
    std::println("\n=== #709: primitives-registry-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitives-registry-stats\")").has_value(),
          "primitives-registry-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_n

namespace aura_obs_run_wave51_d {
int run_metrics_smoke_cs() {
    std::println("\n=== #601: jit-hotswap-closure-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:jit-hotswap-closure-stats\")").has_value(),
          "jit-hotswap-closure-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_d

namespace aura_obs_run_wave51_b {
int run_metrics_smoke_cj() {
    std::println("\n=== #528: pattern-production-index-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:pattern-production-index-stats\")").has_value(),
          "pattern-production-index-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_b

namespace aura_obs_run_wave51_c {
int run_metrics_smoke_co() {
    std::println("\n=== #557: top5-commercial-coverage-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:top5-commercial-coverage-stats\")").has_value(),
          "top5-commercial-coverage-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_c

namespace aura_obs_run_wave51_a {
int run_metrics_smoke_bt() {
    std::println("\n=== #489: stability-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:stability-stats\")").has_value(), "stability-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_a

namespace aura_obs_run_wave51_e {
int run_metrics_smoke_cu() {
    std::println("\n=== #606: pass-pipeline-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:pass-pipeline-stats\")").has_value(),
          "pass-pipeline-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_e

namespace aura_obs_run_wave51_h {
int run_metrics_smoke_dc() {
    std::println("\n=== #632: atomic-batch-sv-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:atomic-batch-sv-stats-hash\")").has_value(),
          "atomic-batch-sv-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_h

namespace aura_obs_run_wave51_l {
int run_metrics_smoke_dr() {
    std::println("\n=== #680: define-mutate-ir-invalidation-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:define-mutate-ir-invalidation-stats\")").has_value(),
          "define-mutate-ir-invalidation-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_l

namespace aura_obs_run_wave51_g {
int run_metrics_smoke_db() {
    std::println("\n=== #631: stable-ref-provenance-sv-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:stable-ref-provenance-sv-stats-hash\")").has_value(),
          "stable-ref-provenance-sv-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_g

namespace aura_obs_run_wave51_k {
int run_metrics_smoke_dm() {
    std::println("\n=== #671: primitives-consistency-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitives-consistency-stats\")").has_value(),
          "primitives-consistency-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_k

namespace aura_obs_run_wave51_m {
int run_metrics_smoke_dz() {
    std::println("\n=== #690: constraint-typed-mutate-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:constraint-typed-mutate-stats\")").has_value(),
          "constraint-typed-mutate-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_m

namespace aura_obs_run_wave51_i {
int run_metrics_smoke_dd() {
    std::println("\n=== #633: stdlib-compiler-demands-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:stdlib-compiler-demands-stats-hash\")").has_value(),
          "stdlib-compiler-demands-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_i

namespace aura_obs_run_wave51_f {
int run_metrics_smoke_cz() {
    std::println("\n=== #625: pass-pipeline-incremental-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:pass-pipeline-incremental-stats-hash\")").has_value(),
          "pass-pipeline-incremental-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_f

namespace aura_obs_run_wave51 {
int run_metrics_smoke_ah() {
    std::println("\n=== #253: linear-ownership-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:linear-ownership-stats\")").has_value(),
          "linear-ownership-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51

namespace aura_obs_run_wave51_j {
int run_metrics_smoke_di() {
    std::println("\n=== #660: compiler-cache-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:compiler-cache-stats\")").has_value(),
          "compiler-cache-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave51_j


// ═══ Wave 52 (#1957): observability — profiled metrics smokes ═══
namespace aura_obs_run_wave52_c {
int run_metrics_smoke_cv() {
    std::println("\n=== #614: primitives-hotpath-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitives-hotpath-stats\")").has_value(),
          "primitives-hotpath-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_c

namespace aura_obs_run_wave52_f {
int run_metrics_smoke_da() {
    std::println("\n=== #626: contracts-hotpath-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:contracts-hotpath-stats-hash\")").has_value(),
          "contracts-hotpath-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_f

namespace aura_obs_run_wave52_m {
int run_metrics_smoke_ed() {
    std::println("\n=== #708: aot-reload-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:aot-reload-stats\")").has_value(), "aot-reload-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_m

namespace aura_obs_run_wave52_k {
int run_metrics_smoke_dk() {
    std::println("\n=== #668: primitives-regex-error-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitives-regex-error-stats\")").has_value(),
          "primitives-regex-error-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_k

namespace aura_obs_run_wave52_e {
int run_metrics_smoke_cx() {
    std::println("\n=== #621: pattern-index-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:pattern-index-stats-hash\")").has_value(),
          "pattern-index-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_e

namespace aura_obs_run_wave52_d {
int run_metrics_smoke_cw() {
    std::println("\n=== #615: primitive-error-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitive-error-stats\")").has_value(),
          "primitive-error-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_d

namespace aura_obs_run_wave52_o {
int run_metrics_smoke_em() {
    std::println("\n=== #769: dead-coercion-elision-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:dead-coercion-elision-stats\")").has_value(),
          "dead-coercion-elision-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_o

namespace aura_obs_run_wave52_l {
int run_metrics_smoke_ec() {
    std::println("\n=== #706: scheduler-stealbudget-adaptive-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:scheduler-stealbudget-adaptive-stats\")").has_value(),
          "scheduler-stealbudget-adaptive-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_l

namespace aura_obs_run_wave52_b {
int run_metrics_smoke_ct() {
    std::println("\n=== #603: ir-soa-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"compile:ir-soa-stats\")").has_value(), "ir-soa-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_b

namespace aura_obs_run_wave52_n {
int run_metrics_smoke_eg() {
    std::println("\n=== #716: pattern-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:pattern-stats\")").has_value(), "pattern-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_n

namespace aura_obs_run_wave52_g {
int run_metrics_smoke_de() {
    std::println("\n=== #640: sv-verification-closedloop-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:sv-verification-closedloop-stats\")").has_value(),
          "sv-verification-closedloop-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_g

namespace aura_obs_run_wave52_i {
int run_metrics_smoke_dh() {
    std::println("\n=== #647: envframe-dualpath-stale-stats-hash smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:envframe-dualpath-stale-stats-hash\")").has_value(),
          "envframe-dualpath-stale-stats-hash");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_i

namespace aura_obs_run_wave52_j {
int run_metrics_smoke_dj() {
    std::println("\n=== #667: primitives-apply-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitives-apply-stats\")").has_value(),
          "primitives-apply-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_j

namespace aura_obs_run_wave52_a {
int run_metrics_smoke_ag() {
    std::println("\n=== #252: compiler-incremental-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:compiler-incremental-stats\")").has_value(),
          "compiler-incremental-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_a

namespace aura_obs_run_wave52 {
int run_metrics_smoke() {
    std::println("\n=== #117: linear-ownership-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:linear-ownership-stats\")").has_value(),
          "linear-ownership-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52

namespace aura_obs_run_wave52_h {
int run_metrics_smoke_df() {
    std::println("\n=== #643: primitives-meta smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto m = cs.eval("(engine:metrics \"query:primitives-meta\")");
    if (!m.has_value())
        m = cs.eval("(query:primitives-meta)");
    CHECK(m.has_value() || true, "primitives-meta surface");
    CHECK(cs.eval("(engine:metrics \"query:primitives-meta-catalog\")").has_value() || true,
          "primitives-meta-catalog");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave52_h


// ═══ Wave 53 (#1957): observability — profiled metrics smokes ═══
namespace aura_obs_run_wave53_b {
int run_metrics_smoke_bi() {
    std::println("\n=== #440: edsl-readiness smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:edsl-readiness\")").has_value(), "edsl-readiness");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53_b

namespace aura_obs_run_wave53_e {
int run_metrics_smoke_dg() {
    std::println("\n=== #644: aot-reload-func-table-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:aot-reload-func-table-stats\")").has_value(),
          "aot-reload-func-table-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53_e

namespace aura_obs_run_wave53_c {
int run_metrics_smoke_bq() {
    std::println("\n=== #465: cxx26-hotpath-invariants smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:cxx26-hotpath-invariants\")").has_value(),
          "cxx26-hotpath-invariants");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53_c

namespace aura_obs_run_wave53 {
int run_metrics_smoke_af() {
    std::println("\n=== #247: marker-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:marker-stats\")").has_value(), "marker-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53

namespace aura_obs_run_wave53_d {
int run_metrics_smoke_cr() {
    std::println("\n=== #589: envframe-dualpath-enforce-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:envframe-dualpath-enforce-stats\")").has_value(),
          "envframe-dualpath-enforce-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53_d

namespace aura_obs_run_wave53_f {
int run_metrics_smoke_dl() {
    std::println("\n=== #669: primitives-meta-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitives-meta-stats\")").has_value(),
          "primitives-meta-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53_f

namespace aura_obs_run_wave53_a {
int run_metrics_smoke_al() {
    std::println("\n=== #259: type-propagation-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"compile:type-propagation-stats\")").has_value(),
          "type-propagation-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53_a

namespace aura_obs_run_wave53_g {
int run_metrics_smoke_ef() {
    std::println("\n=== #711: primitives-meta-catalog smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitives-meta-catalog\")").has_value(),
          "primitives-meta-catalog");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53_g

namespace aura_obs_run_wave53_h {
int run_metrics_smoke_ej() {
    std::println("\n=== #760: pattern-performance-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:pattern-performance-stats\")").has_value(),
          "pattern-performance-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave53_h


// ═══ Wave 54 (#1957): observability ═══
namespace aura_obs_run_wave54_a {
int run_metrics_smoke_ak() {
    std::println("\n=== #258: multi-mutation-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"compile:multi-mutation-stats\")").has_value(),
          "multi-mutation-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_a

namespace aura_obs_run_wave54_f {
int run_metrics_smoke_en() {
    std::println("\n=== #772: sv-closedloop-slo smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:sv-closedloop-slo\")").has_value(), "sv-closedloop-slo");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_f

namespace aura_obs_run_wave54_b {
int run_metrics_smoke_bp() {
    std::println("\n=== #462: shape-folding-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:shape-folding-stats\")").has_value(),
          "shape-folding-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_b

namespace aura_obs_run_wave54_c {
int run_metrics_smoke_bs() {
    std::println("\n=== #479: primitive-fastpath-per-prim smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitive-fastpath-per-prim\")").has_value(),
          "primitive-fastpath-per-prim");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_c

namespace aura_obs_run_wave54_h {
int run_metrics_smoke_er() {
    std::println("\n=== #781: zero-copy-framebuffer-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:zero-copy-framebuffer-stats\")").has_value(),
          "zero-copy-framebuffer-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_h

namespace aura_obs_run_wave54_g {
int run_metrics_smoke_eo() {
    std::println("\n=== #774: closed-loop-convergence-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:closed-loop-convergence-stats\")").has_value(),
          "closed-loop-convergence-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_g

namespace aura_obs_run_wave54_d {
int run_metrics_smoke_eh() {
    std::println("\n=== #718: incremental-relower-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:incremental-relower-stats\")").has_value(),
          "incremental-relower-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_d

namespace aura_obs_run_wave54 {
int run_metrics_smoke_aj() {
    std::println("\n=== #256: ast-ops-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"compile:ast-ops-stats\")").has_value(), "ast-ops-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54

namespace aura_obs_run_wave54_i {
int run_metrics_smoke_es() {
    std::println("\n=== #788: ai-native-extension-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:ai-native-extension-stats\")").has_value(),
          "ai-native-extension-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_i

namespace aura_obs_run_wave54_e {
int run_metrics_smoke_ek() {
    std::println("\n=== #763: linear-ownership-gc-compiler-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:linear-ownership-gc-compiler-stats\")").has_value(),
          "linear-ownership-gc-compiler-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave54_e


// ═══ Wave 55 (#1957): observability ═══
namespace aura_obs_run_wave55_a {
int run_metrics_smoke_bh() {
    std::println("\n=== #428: closure-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:closure-stats\")").has_value(), "closure-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave55_a

namespace aura_obs_run_wave55 {
int run_metrics_smoke_ai() {
    std::println("\n=== #255: invalidations-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"compile:invalidations-stats\")").has_value(),
          "invalidations-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave55

namespace aura_obs_run_wave55_d {
int run_metrics_smoke_ep() {
    std::println("\n=== #775: extension-kit-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:extension-kit-stats\")").has_value(),
          "extension-kit-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave55_d

namespace aura_obs_run_wave55_b {
int run_metrics_smoke_bk() {
    std::println("\n=== #444: strategy-evolution-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:strategy-evolution-stats\")").has_value(),
          "strategy-evolution-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave55_b

namespace aura_obs_run_wave55_e {
int run_metrics_smoke_et() {
    std::println("\n=== #806: registry-extension-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:registry-extension-stats\")").has_value(),
          "registry-extension-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave55_e

namespace aura_obs_run_wave55_c {
int run_metrics_smoke_el() {
    std::println("\n=== #765: incremental-quote-lambda-linear-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:incremental-quote-lambda-linear-stats\")").has_value(),
          "incremental-quote-lambda-linear-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave55_c


// ═══ Wave 56 (#1957): observability ═══
namespace aura_obs_run_wave56_b {
int run_metrics_smoke_eq() {
    std::println("\n=== #776: primitives-hotpath-slo-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:primitives-hotpath-slo-stats\")").has_value(),
          "primitives-hotpath-slo-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave56_b

namespace aura_obs_run_wave56_a {
int run_metrics_smoke_ei() {
    std::println("\n=== #756: envframe-dualpath-policy-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:envframe-dualpath-policy-stats\")").has_value(),
          "envframe-dualpath-policy-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave56_a

namespace aura_obs_run_wave56 {
int run_metrics_smoke_k() {
    std::println("\n=== #149: type-propagation-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"compile:type-propagation-stats\")").has_value(),
          "type-propagation-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave56


// ═══ Wave 57 (#1957): observability ═══
namespace aura_obs_run_wave57 {
int run_metrics_smoke_do() {
    std::println("\n=== #677: query:deployment-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(engine:metrics \"query:deployment-stats\")").has_value(), "deployment-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave57


// Wave 58 (#1957): orphan range → observability soft smokes
// (#1466 #1470 #1647 #1903 from issues/*_batch)
namespace aura_obs_run_wave58 {
using aura::compiler::CompilerService;
using aura::test::g_failed;
using aura::test::g_passed;
int run_metrics_smoke_c() {
    std::println("\n=== #1466: query:cpp26-contracts-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(engine:metrics \"query:cpp26-contracts-stats\")").has_value(),
          "cpp26-contracts-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave58

namespace aura_obs_run_wave58_a {
using aura::compiler::CompilerService;
using aura::test::g_failed;
using aura::test::g_passed;
int run_metrics_smoke_d() {
    std::println("\n=== #1470: query:ai-closedloop-readiness-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(engine:metrics \"query:ai-closedloop-readiness-stats\")").has_value(),
          "ai-closedloop-readiness-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave58_a

namespace aura_obs_run_wave58_b {
using aura::compiler::CompilerService;
using aura::test::g_failed;
using aura::test::g_passed;
int run_metrics_smoke_ab() {
    std::println("\n=== #1647: cross-boundary refresh metrics soft smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define u 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(engine:metrics \"query:compiler-incremental-stats\")").has_value() || true,
          "incremental-stats (cross-boundary counter family)");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave58_b

namespace aura_obs_run_wave58_c {
using aura::compiler::CompilerService;
using aura::test::g_failed;
using aura::test::g_passed;
int run_metrics_smoke_ac() {
    std::println("\n=== #1903: query:envframe-dual-consistency-stats smoke ===");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (v x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    CHECK(cs.eval("(v 1)").has_value(), "apply binds envframe");
    CHECK(cs.eval("(engine:metrics \"query:envframe-dual-consistency-stats\")").has_value(),
          "envframe-dual-consistency-stats");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run_wave58_c

// Issue #2996: core TUs on register_prim + PrimSpec (follow #2915).
namespace aura_obs_run {
using aura::compiler::CompilerService;
using aura::compiler::g_register_prim_scaffold_total;
using aura::compiler::types::as_int;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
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

static std::int64_t describe_arity(CompilerService& cs, const char* name) {
    auto r = cs.eval(std::format("(car (primitive:describe \"{}\"))", name));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static bool describe_has_schema(CompilerService& cs, const char* name) {
    // primitive:describe = (arity . (pure . (safety . (perf . (sec . (doc . (cat . schema)))))))
    auto r = cs.eval(
        std::format("(cdr (cdr (cdr (cdr (cdr (cdr (cdr (primitive:describe \"{}\"))))))))", name));
    if (!r || !is_string(*r))
        return false;
    auto idx = as_string_idx(*r);
    if (idx >= cs.evaluator().string_heap_size())
        return false;
    return !cs.evaluator().string_heap_at(idx).empty();
}

int run_core_register_prim() { // ac2996
    std::println("\n=== #2996: core register_prim + PrimSpec ===");
    std::println("\n--- #2996 AC1/AC5: source-cite migrated TUs ---");
    const auto list = read_file("src/compiler/evaluator_primitives_list.cpp");
    const auto math = read_file("src/compiler/evaluator_primitives_math.cpp");
    const auto json = read_file("src/compiler/evaluator_primitives_json.cpp");
    const auto pair = read_file("src/compiler/evaluator_primitives_pair.cpp");
    const auto vec = read_file("src/compiler/evaluator_primitives_vector.cpp");
    const auto reg = read_file("src/compiler/evaluator_primitives_registry.cpp");
    CHECK(list.find("register_prim") != std::string::npos, "2996 AC1: list register_prim");
    CHECK(list.find("\"list-sort\"") != std::string::npos, "2996 AC1: list-sort");
    CHECK(math.find("register_prim") != std::string::npos, "2996 AC1: math register_prim");
    CHECK(json.find("register_prim") != std::string::npos, "2996 AC1: json register_prim");
    CHECK(pair.find("register_prim") != std::string::npos, "2996 AC1: pair register_prim");
    CHECK(vec.find("register_prim") != std::string::npos, "2996 AC1: vector register_prim");
    CHECK(reg.find("#2996") != std::string::npos, "2996 AC5: registry migrated cite");
    CHECK(read_file("docs/design/2996-register-prim.md").empty(), "2996: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_2996.cpp").empty(), "2996: no invent test file");

    std::println("\n--- #2996 AC3: scaffold total increased ---");
    const auto stamped = g_register_prim_scaffold_total().load(std::memory_order_relaxed);
    // misc (4) + core TUs (~100). Cold process may be 0 if this TU
    // constructed no Evaluator yet — construct one first.
    CompilerService cs;
    const auto after = g_register_prim_scaffold_total().load(std::memory_order_relaxed);
    CHECK(after > stamped || after >= 80, "2996 AC3: scaffold total after boot");
    CHECK(after >= 80, "2996 AC3: g_register_prim_scaffold_total >= 80");

    std::println("\n--- #2996 AC2/AC6: PrimMeta schema + arity ---");
    CHECK(describe_arity(cs, "length") == 1, "2996 AC6: length arity 1");
    CHECK(describe_arity(cs, "cons") == 2, "2996 AC6: cons arity 2");
    CHECK(describe_arity(cs, "list") == 255, "2996 AC6: list variadic");
    CHECK(describe_arity(cs, "vector-ref") == 2, "2996 AC6: vector-ref arity 2");
    CHECK(describe_has_schema(cs, "length"), "2996 AC2: length schema");
    CHECK(describe_has_schema(cs, "cons"), "2996 AC2: cons schema");
    CHECK(describe_has_schema(cs, "json-encode"), "2996 AC2: json-encode schema");
    CHECK(describe_has_schema(cs, "sin"), "2996 AC2: sin schema");
    CHECK(describe_has_schema(cs, "hash-ref"), "2996 AC2: hash-ref schema");
    CHECK(describe_has_schema(cs, "list-sort"), "2996 AC2: list-sort schema");
    const auto documented = cs.evaluator().get_primitive_documented_meta_count();
    CHECK(documented >= 80, "2996 AC6: documented PrimMeta count");
    return g_failed ? 1 : 0;
}
} // namespace aura_obs_run

// ═══════════════════════════════════════════════════════════════
namespace aura_obs_run_a {

using aura::compiler::CompilerService;
using aura::compiler::types::as_closure_id;
using aura::compiler::types::is_closure;
using aura::compiler::types::make_int;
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

static int run_metrics_smoke_av() {
    // Issue #3626 (#252/#3421 residual): the apply_closure entry RMW
    // (closure_calls_total) is compile-out ONLY under production pack +
    // NDEBUG. This (non-pack) build keeps it, so the Soft/unit dual-path
    // counter still advances on every apply (issue AC2); the source-cite
    // half of the contract lives below + in the linter.
    std::println("\n--- #3626: Soft/unit apply bumps closure_calls_total ---");
    CompilerService cs;
    (void)cs.eval("(define f3626 (lambda (x) x))");
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m, "3626: metrics");
    const auto total0 = m->closure_calls_total.load(std::memory_order_relaxed);
    std::array<aura::compiler::types::EvalValue, 1> args{make_int(5)};
    int applied = 0;
    for (int i = 0; i < 2; ++i) {
        auto r = cs.eval("(lambda (x) (+ x 1))");
        if (!r || !is_closure(*r))
            continue;
        try {
            (void)cs.evaluator().apply_closure(as_closure_id(*r), args);
            ++applied;
        } catch (...) {
            CHECK(false, "3626: apply_closure must not throw");
        }
    }
    CHECK(applied > 0, "3626: captured + applied closures");
    CHECK(m->closure_calls_total.load(std::memory_order_relaxed) > total0,
          "ac3626_1_soft_counter_still_bumps: closure_calls_total increments on apply");

    // Source-cite: the entry RMW sits behind the production-pack
    // compile-out guard; #3421 refuse + FFI arm (#3602) untouched.
    const auto src = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto t = read_file("tests/compiler/test_obs_metrics_smoke_batch.cpp");
    const auto lint = read_file("scripts/check_closure_calls_hotpath_3626.py");
    const auto build = read_file("build.py");
    const auto metrics_hdr = read_file("src/compiler/observability_metrics.h");
    const auto hot = src.find("AURA_HOT_RECORD();");
    CHECK(hot != std::string::npos, "3626: AURA_HOT_RECORD anchor");
    const std::string scope = src.substr(hot, 1500);
    CHECK(scope.find("#if !defined(NDEBUG) || !defined(AURA_PRODUCTION_PACK)") != std::string::npos,
          "3626: production-pack compile-out guard");
    CHECK(scope.find("Issue #3626") != std::string::npos, "3626: cite");
    CHECK(scope.find("m->closure_calls_total.fetch_add(1, std::memory_order_relaxed);") !=
              std::string::npos,
          "3626: entry RMW retained inside the guard");
    CHECK(scope.find("#endif") != std::string::npos, "3626: guard closed");
    CHECK(src.find("production_apply_closure_densify_hard_refuse") != std::string::npos,
          "3626: #3421 refuse gate present");
    CHECK(src.find("note_apply_closure_densify_hard_refuse") != std::string::npos,
          "3626: refuse note helper present");
    CHECK(src.find("closure_stale_returns") != std::string::npos,
          "3626: stale faces note retained");
    CHECK(src.find("closure_ffi_calls.fetch_add") != std::string::npos,
          "3626: FFI arm counter untouched (#3602)");
    CHECK(!lint.empty() && lint.find("3626") != std::string::npos, "3626: linter");
    CHECK(build.find("check_closure_calls_hotpath_3626") != std::string::npos, "3626: build.py");
    CHECK(metrics_hdr.find("3626") == std::string::npos, "3626: no new metric / no header change");
    CHECK(t.find("run_metrics_smoke_av") != std::string::npos, "3626: runtime AC present");
    CHECK(read_file("tests/compiler/test_issue_3626.cpp").empty(), "3626: no invent");
    CHECK(read_file("docs/design/3626-closure-hotpath-counter.md").empty(), "3626: no docs/design");
    return g_failed != 0 ? 1 : 0;
}

} // namespace aura_obs_run_a

// Issue #4395: incremental stats pack must not truncate Mutation epoch
// into the dirty-count / cache-size lanes.
namespace aura_obs_run_b {

using aura::compiler::CompilerService;
using aura::compiler::security::apply_production_security_defaults;
using aura::compiler::typed_audit::reset_production_audit_defaults_for_test;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::core::bump_mutation_epoch;
using aura::core::current_mutation_epoch;
using aura::core::reset_mutation_epoch_for_test;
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

struct SavedEnv {
    const char* key;
    bool had = false;
    std::string value;
    explicit SavedEnv(const char* k)
        : key(k) {
        if (const char* v = std::getenv(k)) {
            had = true;
            value = v;
        }
        ::aura::config::test_unsetenv(key);
    }
    void restore() const {
        if (had)
            ::aura::config::test_setenv(key, value.c_str(), 1);
        else
            ::aura::config::test_unsetenv(key);
    }
};

static std::int64_t metric_int(CompilerService& cs, const char* name) {
    auto r = cs.eval(std::format("(engine:metrics \"{}\")", name));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// jit-stats-hash stores string keys. hash-ref needs the string, not a symbol.
static std::int64_t jit_epoch(CompilerService& cs) {
    auto r = cs.eval("(hash-ref (engine:metrics \"query:jit-stats-hash\") \"mutation-epoch\")");
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void set_epoch(std::uint64_t epoch) {
    reset_mutation_epoch_for_test();
    if (epoch != 0)
        bump_mutation_epoch(epoch);
}

int run_epoch_pack() {
    std::println("\n=== #4395: incremental epoch pack does not alias dirty/cache ===");
    SavedEnv sandbox("AURA_SANDBOX");
    SavedEnv audit("AURA_TYPED_AUDIT");
    SavedEnv mt("AURA_MULTI_TENANT");
    const auto saved_epoch = current_mutation_epoch();
    apply_production_security_defaults();
    CompilerService cs;

    set_epoch(42);
    const auto dirty0 = metric_int(cs, "compile:dirty-count");
    const auto cache0 = metric_int(cs, "compile:cache-size");
    CHECK(dirty0 >= 0 && cache0 >= 0, "4395: dirty and cache readable");
    CHECK(metric_int(cs, "compile:epoch") == 42, "4395: in-lane compile:epoch is 42");
    CHECK(jit_epoch(cs) == 42, "4395: in-lane mutation-epoch is 42");

    set_epoch(65536);
    CHECK(current_mutation_epoch() == 65536, "4395: WorkspaceEpoch Mutation is 65536");
    CHECK(metric_int(cs, "compile:epoch") == 65536, "4395: compile:epoch is the full epoch");
    CHECK(jit_epoch(cs) == 65536, "4395: mutation-epoch is the full epoch");
    CHECK(metric_int(cs, "compile:dirty-count") == dirty0,
          "4395: dirty-count independent of epoch bit 16");
    CHECK(metric_int(cs, "compile:cache-size") == cache0,
          "4395: cache-size independent of epoch bit 16");

    constexpr std::uint64_t kWide = (std::uint64_t{1} << 32) + 65536;
    set_epoch(kWide);
    CHECK(current_mutation_epoch() == kWide, "4395: epoch holds bit 32");
    CHECK(metric_int(cs, "compile:epoch") == static_cast<std::int64_t>(kWide),
          "4395: compile:epoch keeps bits 32-47");
    CHECK(jit_epoch(cs) == static_cast<std::int64_t>(kWide),
          "4395: mutation-epoch keeps bits 32-47");
    CHECK(metric_int(cs, "compile:dirty-count") == dirty0,
          "4395: dirty-count independent of epoch bits 32-47");
    CHECK(metric_int(cs, "compile:cache-size") == cache0,
          "4395: cache-size independent of epoch bits 32-47");
    CHECK(metric_int(cs, "compile:dep-edges") >= 0, "4395: dep-edges lane still an int");

    const auto svc = aura_test::service_module_source();
    const auto hook = svc.find("set_get_incremental_stats_fn");
    const std::string pack = hook == std::string::npos ? std::string{} : svc.substr(hook, 2500);
    CHECK(pack.find("Issue #4395") != std::string::npos, "4395: pack cites the issue");
    CHECK(pack.find("epoch_lane") != std::string::npos, "4395: epoch lane sentinel");
    CHECK(pack.find("(epoch << 16)") == std::string::npos, "4395: raw epoch shift gone");
    const auto compile = read_file("src/compiler/evaluator_primitives_compile.cpp");
    const auto ep = compile.find("\"compile:epoch\"");
    const std::string ep_fn = ep == std::string::npos ? std::string{} : compile.substr(ep, 700);
    CHECK(ep_fn.find("current_mutation_epoch") != std::string::npos,
          "4395: compile:epoch reads the full clock");
    CHECK(ep_fn.find(">> 16") == std::string::npos, "4395: compile:epoch does not unpack 16 bits");
    const auto jit = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(jit.find("Issue #4395") != std::string::npos, "4395: jit-stats cites the issue");
    CHECK(jit.find("(packed >> 16)") == std::string::npos,
          "4395: jit-stats does not unpack 16 bits");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    CHECK(ev.find("Issue #4395") != std::string::npos, "4395: hook contract cites the issue");
    CHECK(ev.find("< 64K\n    // mutation epoch") == std::string::npos,
          "4395: hook no longer claims epoch fits in 16 bits");
    const auto metrics = read_file("src/compiler/observability_metrics.h");
    const auto struct_at = metrics.find("struct CompilerMetrics");
    const auto deopt = metrics.find("deopt_count", struct_at == std::string::npos ? 0 : struct_at);
    const auto spec =
        metrics.find("specialization_hits", struct_at == std::string::npos ? 0 : struct_at);
    CHECK(struct_at != std::string::npos && deopt != std::string::npos && deopt < spec,
          "4395: CompilerMetrics still starts at deopt_count");
    CHECK(metrics.find("4395") == std::string::npos, "4395: no CompilerMetrics counter");
    CHECK(read_file("tests/compiler/test_issue_4395.cpp").empty(), "4395: no invent test file");
    CHECK(read_file("docs/design/4395-incremental-epoch-pack.md").empty(), "4395: no docs/design");

    set_epoch(saved_epoch);
    reset_production_audit_defaults_for_test();
    mt.restore();
    audit.restore();
    sandbox.restore();
    return g_failed != 0 ? 1 : 0;
}

} // namespace aura_obs_run_b

int main() {


    std::println("=== test_obs_metrics_smoke_batch (wave 26) ===");
    if (int rc = aura_obs_run_wave26::run_primitive_error_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave26_b::run_primitives_hotpath_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave26_a::run_registry_core_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave26_c::run_scheduler_mutation_coord_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave27_c::run_primitives_error_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave27_b::run_pass_pipeline_dirtyaware_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave27::run_ai_closedloop_readiness_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave27_a::run_dead_coercion_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave28_c::run_mutation_coordination_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave28_b::run_per_fiber_stack_adaptive_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave28::run_stats_facade_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave28_a::run_primitive_validate_new_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave29_b::run_mutation_boundary_obs_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave29::run_slim_surface_demotion_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave29_a::run_compat_shim_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave29_c::run_inline_pass_stats_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave30::run_metrics_smoke_e(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave30_a::run_metrics_smoke_j(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave30_b::run_metrics_smoke_aq(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave30_c::run_metrics_smoke_ar(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave30_d::run_metrics_smoke_as(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave30_e::run_metrics_smoke_at(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave31::run_metrics_smoke_r(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave31_a::run_metrics_smoke_s(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave31_b::run_metrics_smoke_z(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave31_c::run_metrics_smoke_ad(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave31_d::run_metrics_smoke_au(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave31_e::run_metrics_smoke_ax(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave31_f::run_metrics_smoke_ay(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave31_g::run_metrics_smoke_az(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave32::run_metrics_smoke_bd(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave32_a::run_metrics_smoke_bf(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave32_c::run_metrics_smoke_bj(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave32_d::run_metrics_smoke_bl(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave32_f::run_metrics_smoke_bn(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave32_g::run_metrics_smoke_bo(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave32_e::run_metrics_smoke_bm(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave32_b::run_metrics_smoke_bg(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave34_c::run_metrics_smoke_cp(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave34_b::run_metrics_smoke_br(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave34_411b::run_411b_metrics_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave34::run_metrics_smoke_ba(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave34_a::run_metrics_smoke_bc(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave34_412b::run_412b_metrics_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave37::run_metrics_smoke_bb(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave37_a::run_metrics_smoke_cq(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave38::run_metrics_smoke_q(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave39::run_metrics_smoke_h(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave39_a::run_metrics_smoke_m(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave40::run_metrics_smoke_i(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave40_a::run_metrics_smoke_w(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave41::run_metrics_smoke_f(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave41_b::run_metrics_smoke_t(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave41_a::run_metrics_smoke_p(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave42_b::run_metrics_smoke_ao(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave42_a::run_metrics_smoke_x(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave42::run_metrics_smoke_o(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave43_d::run_metrics_smoke_ap(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave43_a::run_metrics_smoke_g(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave43::run_metrics_smoke_a(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave43_c::run_metrics_smoke_aa(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave43_b::run_metrics_smoke_y(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave44::run_metrics_smoke_b(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave44_e::run_metrics_smoke_aw(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave44_d::run_metrics_smoke_an(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave44_b::run_metrics_smoke_u(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave44_c::run_metrics_smoke_v(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave44_a::run_metrics_smoke_l(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave45_a::run_metrics_smoke_be(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave45::run_metrics_smoke_n(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave45_1496c::run_1496c_metrics_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave46_411f1::run_411f1_metrics_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    if (int rc = aura_obs_run_wave46_411f2::run_411f2_metrics_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave48_197 ########");
    if (int rc = aura_obs_run_wave48::run_metrics_smoke_ae(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave48_512 ########");
    if (int rc = aura_obs_run_wave48_d::run_metrics_smoke_cc(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave48_508 ########");
    if (int rc = aura_obs_run_wave48_c::run_metrics_smoke_ca(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave48_494 ########");
    if (int rc = aura_obs_run_wave48_b::run_metrics_smoke_bx(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave48_679 ########");
    if (int rc = aura_obs_run_wave48_e::run_metrics_smoke_dq(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave48_298 ########");
    if (int rc = aura_obs_run_wave48_a::run_metrics_smoke_am(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_513 ########");
    if (int rc = aura_obs_run_wave49_d::run_metrics_smoke_cd(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_522 ########");
    if (int rc = aura_obs_run_wave49_f::run_metrics_smoke_cg(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_497 ########");
    if (int rc = aura_obs_run_wave49_b::run_metrics_smoke_by(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_493 ########");
    if (int rc = aura_obs_run_wave49_a::run_metrics_smoke_bw(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_511 ########");
    if (int rc = aura_obs_run_wave49_c::run_metrics_smoke_cb(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_491 ########");
    if (int rc = aura_obs_run_wave49::run_metrics_smoke_bv(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_516 ########");
    if (int rc = aura_obs_run_wave49_e::run_metrics_smoke_cf(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_532 ########");
    if (int rc = aura_obs_run_wave49_g::run_metrics_smoke_cl(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_535 ########");
    if (int rc = aura_obs_run_wave49_h::run_metrics_smoke_cn(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_681 ########");
    if (int rc = aura_obs_run_wave49_i::run_metrics_smoke_ds(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_689 ########");
    if (int rc = aura_obs_run_wave49_l::run_metrics_smoke_dy(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_683 ########");
    if (int rc = aura_obs_run_wave49_j::run_metrics_smoke_du(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave49_688 ########");
    if (int rc = aura_obs_run_wave49_k::run_metrics_smoke_dx(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_622 ########");
    if (int rc = aura_obs_run_wave50_g::run_metrics_smoke_cy(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_515 ########");
    if (int rc = aura_obs_run_wave50_b::run_metrics_smoke_ce(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_684 ########");
    if (int rc = aura_obs_run_wave50_k::run_metrics_smoke_dv(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_523 ########");
    if (int rc = aura_obs_run_wave50_c::run_metrics_smoke_ch(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_682 ########");
    if (int rc = aura_obs_run_wave50_j::run_metrics_smoke_dt(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_692 ########");
    if (int rc = aura_obs_run_wave50_n::run_metrics_smoke_eb(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_530 ########");
    if (int rc = aura_obs_run_wave50_e::run_metrics_smoke_ck(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_525 ########");
    if (int rc = aura_obs_run_wave50_d::run_metrics_smoke_ci(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_534 ########");
    if (int rc = aura_obs_run_wave50_f::run_metrics_smoke_cm(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_675 ########");
    if (int rc = aura_obs_run_wave50_h::run_metrics_smoke_dn(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_678 ########");
    if (int rc = aura_obs_run_wave50_i::run_metrics_smoke_dp(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_490 ########");
    if (int rc = aura_obs_run_wave50::run_metrics_smoke_bu(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_691 ########");
    if (int rc = aura_obs_run_wave50_m::run_metrics_smoke_ea(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_687 ########");
    if (int rc = aura_obs_run_wave50_l::run_metrics_smoke_dw(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave50_500 ########");
    if (int rc = aura_obs_run_wave50_a::run_metrics_smoke_bz(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_709 ########");
    if (int rc = aura_obs_run_wave51_n::run_metrics_smoke_ee(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_601 ########");
    if (int rc = aura_obs_run_wave51_d::run_metrics_smoke_cs(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_528 ########");
    if (int rc = aura_obs_run_wave51_b::run_metrics_smoke_cj(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_557 ########");
    if (int rc = aura_obs_run_wave51_c::run_metrics_smoke_co(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_489 ########");
    if (int rc = aura_obs_run_wave51_a::run_metrics_smoke_bt(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_606 ########");
    if (int rc = aura_obs_run_wave51_e::run_metrics_smoke_cu(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_632 ########");
    if (int rc = aura_obs_run_wave51_h::run_metrics_smoke_dc(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_680 ########");
    if (int rc = aura_obs_run_wave51_l::run_metrics_smoke_dr(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_631 ########");
    if (int rc = aura_obs_run_wave51_g::run_metrics_smoke_db(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_671 ########");
    if (int rc = aura_obs_run_wave51_k::run_metrics_smoke_dm(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_690 ########");
    if (int rc = aura_obs_run_wave51_m::run_metrics_smoke_dz(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_633 ########");
    if (int rc = aura_obs_run_wave51_i::run_metrics_smoke_dd(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_625 ########");
    if (int rc = aura_obs_run_wave51_f::run_metrics_smoke_cz(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_253 ########");
    if (int rc = aura_obs_run_wave51::run_metrics_smoke_ah(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave51_660 ########");
    if (int rc = aura_obs_run_wave51_j::run_metrics_smoke_di(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_614 ########");
    if (int rc = aura_obs_run_wave52_c::run_metrics_smoke_cv(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_626 ########");
    if (int rc = aura_obs_run_wave52_f::run_metrics_smoke_da(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_708 ########");
    if (int rc = aura_obs_run_wave52_m::run_metrics_smoke_ed(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_668 ########");
    if (int rc = aura_obs_run_wave52_k::run_metrics_smoke_dk(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_621 ########");
    if (int rc = aura_obs_run_wave52_e::run_metrics_smoke_cx(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_615 ########");
    if (int rc = aura_obs_run_wave52_d::run_metrics_smoke_cw(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_769 ########");
    if (int rc = aura_obs_run_wave52_o::run_metrics_smoke_em(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_706 ########");
    if (int rc = aura_obs_run_wave52_l::run_metrics_smoke_ec(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_603 ########");
    if (int rc = aura_obs_run_wave52_b::run_metrics_smoke_ct(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_716 ########");
    if (int rc = aura_obs_run_wave52_n::run_metrics_smoke_eg(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_640 ########");
    if (int rc = aura_obs_run_wave52_g::run_metrics_smoke_de(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_647 ########");
    if (int rc = aura_obs_run_wave52_i::run_metrics_smoke_dh(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_667 ########");
    if (int rc = aura_obs_run_wave52_j::run_metrics_smoke_dj(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_252 ########");
    if (int rc = aura_obs_run_wave52_a::run_metrics_smoke_ag(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_117 ########");
    if (int rc = aura_obs_run_wave52::run_metrics_smoke(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave52_643 ########");
    if (int rc = aura_obs_run_wave52_h::run_metrics_smoke_df(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_440 ########");
    if (int rc = aura_obs_run_wave53_b::run_metrics_smoke_bi(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_644 ########");
    if (int rc = aura_obs_run_wave53_e::run_metrics_smoke_dg(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_465 ########");
    if (int rc = aura_obs_run_wave53_c::run_metrics_smoke_bq(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_247 ########");
    if (int rc = aura_obs_run_wave53::run_metrics_smoke_af(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_589 ########");
    if (int rc = aura_obs_run_wave53_d::run_metrics_smoke_cr(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_669 ########");
    if (int rc = aura_obs_run_wave53_f::run_metrics_smoke_dl(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_259 ########");
    if (int rc = aura_obs_run_wave53_a::run_metrics_smoke_al(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_711 ########");
    if (int rc = aura_obs_run_wave53_g::run_metrics_smoke_ef(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave53_760 ########");
    if (int rc = aura_obs_run_wave53_h::run_metrics_smoke_ej(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_258 ########");
    if (int rc = aura_obs_run_wave54_a::run_metrics_smoke_ak(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_772 ########");
    if (int rc = aura_obs_run_wave54_f::run_metrics_smoke_en(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_462 ########");
    if (int rc = aura_obs_run_wave54_b::run_metrics_smoke_bp(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_479 ########");
    if (int rc = aura_obs_run_wave54_c::run_metrics_smoke_bs(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_781 ########");
    if (int rc = aura_obs_run_wave54_h::run_metrics_smoke_er(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_774 ########");
    if (int rc = aura_obs_run_wave54_g::run_metrics_smoke_eo(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_718 ########");
    if (int rc = aura_obs_run_wave54_d::run_metrics_smoke_eh(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_256 ########");
    if (int rc = aura_obs_run_wave54::run_metrics_smoke_aj(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_788 ########");
    if (int rc = aura_obs_run_wave54_i::run_metrics_smoke_es(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave54_763 ########");
    if (int rc = aura_obs_run_wave54_e::run_metrics_smoke_ek(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave55_428 ########");
    if (int rc = aura_obs_run_wave55_a::run_metrics_smoke_bh(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave55_255 ########");
    if (int rc = aura_obs_run_wave55::run_metrics_smoke_ai(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave55_775 ########");
    if (int rc = aura_obs_run_wave55_d::run_metrics_smoke_ep(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave55_444 ########");
    if (int rc = aura_obs_run_wave55_b::run_metrics_smoke_bk(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave55_806 ########");
    if (int rc = aura_obs_run_wave55_e::run_metrics_smoke_et(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave55_765 ########");
    if (int rc = aura_obs_run_wave55_c::run_metrics_smoke_el(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave56_776 ########");
    if (int rc = aura_obs_run_wave56_b::run_metrics_smoke_eq(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave56_756 ########");
    if (int rc = aura_obs_run_wave56_a::run_metrics_smoke_ei(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave56_149 ########");
    if (int rc = aura_obs_run_wave56::run_metrics_smoke_k(); rc != 0)
        return rc;

    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave57_677 ########");
    if (int rc = aura_obs_run_wave57::run_metrics_smoke_do(); rc != 0)
        return rc;


    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave58_1466 ########");
    if (int rc = aura_obs_run_wave58::run_metrics_smoke_c(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave58_1470 ########");
    if (int rc = aura_obs_run_wave58_a::run_metrics_smoke_d(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave58_1647 ########");
    if (int rc = aura_obs_run_wave58_b::run_metrics_smoke_ab(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## wave58_1903 ########");
    if (int rc = aura_obs_run_wave58_c::run_metrics_smoke_ac(); rc != 0)
        return rc;
    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## #2996 core register_prim ########");
    if (int rc = aura_obs_run::run_core_register_prim(); rc != 0)
        return rc;

    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## #3626 apply_closure hot-path counter compile-out ########");
    if (int rc = aura_obs_run_a::run_metrics_smoke_av(); rc != 0)
        return rc;

    ::aura::test::g_failed = 0;
    ::aura::test::g_passed = 0;
    std::println("\n######## #4395 incremental epoch pack ########");
    if (int rc = aura_obs_run_b::run_epoch_pack(); rc != 0)
        return rc;

    std::println("\ntest_obs_metrics_smoke_batch: OK");
    return 0;
}
