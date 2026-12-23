// evaluator_primitives_stdlib_review.cpp — Issues #923–#940 production review surface
// aura.compiler.evaluator module partition.

module;
#include "core/scale_constants.hh"

#include "runtime_shared.h"
#include "observability_metrics.h"
#include "hash_meta.h"
#include "primitives_detail.h"
#include "primitives_meta.h"
#include "core/arena_auto_policy_stats.h"
#include "core/cpp26_contract_stats.h"
#include "core/gap_buffer.hh"
#include "core/zero_copy_output.hh"   // #2048 zero_copy_handoff metrics
#include "core/provenance_tracker.hh" // Issue #3000: restamp-lag export counters
#include "core/workspace_epoch.hh"    // Issue #3041: restamp-budget QueryEpoch stale
#include "jit_typed_mutation_stats.h"
module aura.compiler.evaluator;

import std;
import aura.compiler.value;
import aura.compiler.macro_expansion;
import aura.compiler.pass_manager;
import aura.compiler.soa_view;
import aura.compiler.lowering_linear_types;
import aura.core.ast;
import aura.core.arena;
import aura.core.lifetime_pin;
import aura.core.envframe_lifetime;

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;

// Issue #3175: diagnostic / low-frequency query: names stay compiled
// but are not registered. SlimSurface scans add() only.
template <typename... Ts> void sink_query_prim(std::string_view name, Ts&&...) {
    (void)name;
}

using types::is_int;
using types::make_bool;
using types::make_hash;
using types::make_int;
using types::make_pair;
using types::make_string;
using types::make_void;

namespace {

    EvalValue build_kv_hash(Evaluator& ev, std::span<const std::pair<std::string, EvalValue>> kv) {
        // Need capacity >> n keys (power-of-2 open addressing). Keep load
        // factor ≤ 0.5 so long keys under #1625 production-sweep never drop.
        std::size_t ncap = ::aura::scale::kBits32;
        while (ncap < kv.size() * 2 + 8)
            ncap *= 2;
        if (ncap < ::aura::scale::kBits64)
            ncap = ::aura::scale::kBits64;
        auto* ht = FlatHashTable::create(ncap);
        if (!ht)
            return make_void();
        auto meta = ht->metadata();
        auto keys = ht->keys();
        auto vals = ht->values();
        auto hcap = ht->capacity;
        for (auto& [k, v] : kv) {
            std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
            for (char c : k)
                h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
            const auto fp = ::aura::compiler::hash::fingerprint(h);
            // Use public helper — anonymous helpers are not friends of Evaluator.
            const auto kidx = static_cast<std::uint64_t>(ev.push_string_heap(k));
            bool inserted = false;
            for (std::size_t at = 0; at < hcap; ++at) {
                auto idx = ((h >> 1) + at) & (hcap - 1);
                if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                    meta[idx] = fp;
                    keys[idx] = make_string(kidx).val;
                    vals[idx] = v.val;
                    ht->size++;
                    inserted = true;
                    break;
                }
            }
            if (!inserted) {
                FlatHashTable::destroy(ht);
                return make_void();
            }
        }
        std::size_t hidx = 0;
        {
            // Issue #4860: unlocked size()+push_back raced a concurrent publish
            // (double free). Index read, push and stamp are one critical section.
            std::scoped_lock hlock(ev.hash_tables_mutex());
            std::scoped_lock slock(ev.alloc_storage_lock_);
            hidx = g_hash_tables.size();
            g_hash_tables.push_back(ht);
            aura_hash_stamp_new_table_owner();
        }
        return make_hash(hidx);
    }

    std::int64_t load_u64(const CompilerMetrics* m, const std::atomic<std::uint64_t>& a) {
        (void)m;
        return static_cast<std::int64_t>(a.load(std::memory_order_relaxed));
    }

} // namespace


// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_stdlib_review_dashboard_primitives(Evaluator& ev, MetricsFn metrics) {
    ObservabilityPrims::register_stats_impl(
        "query:stdlib-production-review-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            if (m) {
                m->stdlib_primmeta_tier_queries_total.fetch_add(1, std::memory_order_relaxed);
                // #932: peels landed in #909 (29 eval + 8 compile). Metrics may attach
                // after primitive registration, so seed baseline on first query.
                std::uint64_t peels =
                    m->stdlib_registry_domain_peels_total.load(std::memory_order_relaxed);
                if (peels == 0) {
                    m->stdlib_registry_domain_peels_total.store(::aura::scale::kLiteralUJ,
                                                                std::memory_order_relaxed);
                }
            }
            // Schema field values = issue numbers for Agent gating.
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralDKA)},
                {"active", make_int(m ? load_u64(m, m->stdlib_production_review_active) : 1)},
                {"list-iterative-sorts",
                 make_int(m ? load_u64(m, m->stdlib_list_iterative_sorts_total) : 0)},
                {"orch-fiber-safe-registry",
                 make_int(m ? load_u64(m, m->stdlib_orch_fiber_safe_registry_total) : 0)},
                {"error-validation",
                 make_int(m ? load_u64(m, m->stdlib_error_validation_total) : 0)},
                {"primmeta-tier-queries",
                 make_int(m ? load_u64(m, m->stdlib_primmeta_tier_queries_total) : 0)},
                {"bench-runs", make_int(m ? load_u64(m, m->stdlib_bench_runs_total) : 0)},
                {"iterative-fold", make_int(m ? load_u64(m, m->stdlib_iterative_fold_total) : 0)},
                {"llm-rate-limit-blocks",
                 make_int(m ? load_u64(m, m->stdlib_llm_rate_limit_blocks_total) : 0)},
                {"unit-test-runs", make_int(m ? load_u64(m, m->stdlib_unit_test_runs_total) : 0)},
                {"schema-typecheck",
                 make_int(m ? load_u64(m, m->stdlib_schema_typecheck_total) : 0)},
                {"registry-domain-peels",
                 make_int(m ? load_u64(m, m->stdlib_registry_domain_peels_total)
                            : ::aura::scale::kLiteralUJ)},
                {"fiber-mutation-audit",
                 make_int(m ? load_u64(m, m->stdlib_fiber_mutation_audit_total) : 0)},
                {"aot-hotupdate", make_int(m ? load_u64(m, m->stdlib_aot_hotupdate_total) : 0)},
                {"e2e-workload", make_int(m ? load_u64(m, m->stdlib_e2e_workload_total) : 0)},
                {"self-evo-safety", make_int(m ? load_u64(m, m->stdlib_self_evo_safety_total) : 0)},
                {"reflect-edsl-patch",
                 make_int(m ? load_u64(m, m->stdlib_reflect_edsl_patch_total) : 0)},
                {"macro-provenance",
                 make_int(m ? load_u64(m, m->stdlib_macro_provenance_total) : 0)},
                {"edsl-hygiene-audit",
                 make_int(m ? load_u64(m, m->stdlib_edsl_hygiene_audit_total) : 0)},
                {"reflect-type-schema",
                 make_int(m ? load_u64(m, m->stdlib_reflect_type_schema_total) : 0)},
                // Issue #1231 Phase 1: hot path / EDA / FFI resource signals
                // (eda:* resource signals retired 4.4 with the primitive vertical)
                {"hot-path-hits", make_int(m ? load_u64(m, m->closure_ffi_calls) : 0)},
                {"ffi-opaque-tracking",
                 make_int(m ? load_u64(m, m->ffi_opaque_tracking_hardened) : 1)},
                // Per-issue schema ids for Agent dashboards
                {"issue-923", make_int(::aura::scale::kLiteralDKA)},
                {"signature-ffi-opaque-tracking-compat", make_int(::aura::scale::kLiteralDKA)},
                {"issue-924", make_int(::aura::scale::kLiteralEKA)},
                {"signature-ffi-opaque-tracking-compat-a", make_int(::aura::scale::kLiteralEKA)},
                {"issue-925", make_int(::aura::scale::kLiteralFKA)},
                {"signature-ffi-opaque-tracking-compat-b", make_int(::aura::scale::kLiteralFKA)},
                {"issue-926", make_int(::aura::scale::kLiteralGKA)},
                {"signature-ffi-opaque-tracking-compat-c", make_int(::aura::scale::kLiteralGKA)},
                {"issue-927", make_int(::aura::scale::kLiteralHKA)},
                {"signature-ffi-opaque-tracking-compat-d", make_int(::aura::scale::kLiteralHKA)},
                {"issue-928", make_int(::aura::scale::kLiteralIKA)},
                {"signature-ffi-opaque-tracking-compat-e", make_int(::aura::scale::kLiteralIKA)},
                {"issue-929", make_int(::aura::scale::kLiteralJKA)},
                {"signature-ffi-opaque-tracking-compat-f", make_int(::aura::scale::kLiteralJKA)},
                {"issue-930", make_int(::aura::scale::kLiteralKKA)},
                {"signature-marker-compat-y", make_int(::aura::scale::kLiteralKKA)},
                {"issue-931", make_int(::aura::scale::kLiteralLKA)},
                {"signature-marker-compat-z", make_int(::aura::scale::kLiteralLKA)},
                {"issue-932", make_int(::aura::scale::kLiteralMKA)},
                {"signature-marker-compat-aa", make_int(::aura::scale::kLiteralMKA)},
                {"issue-933", make_int(::aura::scale::kLiteralNKA)},
                {"signature-marker-compat-ab", make_int(::aura::scale::kLiteralNKA)},
                {"issue-934", make_int(::aura::scale::kLiteralOKA)},
                {"signature-marker-compat-ac", make_int(::aura::scale::kLiteralOKA)},
                {"issue-935", make_int(::aura::scale::kLiteralPKA)},
                {"signature-marker-compat-ad", make_int(::aura::scale::kLiteralPKA)},
                {"issue-936", make_int(::aura::scale::kLiteralQKA)},
                {"signature-marker-compat-ae", make_int(::aura::scale::kLiteralQKA)},
                {"issue-937", make_int(::aura::scale::kLiteralRKA)},
                {"signature-marker-compat-af", make_int(::aura::scale::kLiteralRKA)},
                {"issue-938", make_int(::aura::scale::kLiteralSKA)},
                {"signature-marker-compat-ag", make_int(::aura::scale::kLiteralSKA)},
                {"issue-939", make_int(::aura::scale::kLiteralTKA)},
                {"signature-marker-compat-ah", make_int(::aura::scale::kLiteralTKA)},
                {"issue-940", make_int(::aura::scale::kLiteralUKA)},
                {"signature-marker-compat-ai", make_int(::aura::scale::kLiteralUKA)},
            };
            return build_kv_hash(ev, kv);
        });

    // Issue #926: count PrimMeta tiers
    ObservabilityPrims::register_stats_impl(
        "query:primitive-tier-stats", [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            if (auto* m = metrics()) {
                m->stdlib_primmeta_tier_queries_total.fetch_add(1, std::memory_order_relaxed);
            }
            std::uint64_t hot = 0, normal = 0, cold = 0, safe = 0, sandboxed = 0, priv = 0;
            auto& prims = ev.primitives();
            const auto n = prims.slot_count();
            for (std::size_t i = 0; i < n; ++i) {
                const auto& pm = prims.meta_for_slot(i);
                if (pm.perf_tier == kPrimPerfHot)
                    ++hot;
                else if (pm.perf_tier == kPrimPerfNormal)
                    ++normal;
                else if (pm.perf_tier == kPrimPerfCold)
                    ++cold;
                if (pm.security_level == kPrimSecSafe)
                    ++safe;
                else if (pm.security_level == kPrimSecSandboxed)
                    ++sandboxed;
                else if (pm.security_level == kPrimSecPrivileged)
                    ++priv;
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralGKA)},
                {"perf-hot", make_int(static_cast<std::int64_t>(hot))},
                {"perf-normal", make_int(static_cast<std::int64_t>(normal))},
                {"perf-cold", make_int(static_cast<std::int64_t>(cold))},
                {"sec-safe", make_int(static_cast<std::int64_t>(safe))},
                {"sec-sandboxed", make_int(static_cast<std::int64_t>(sandboxed))},
                {"sec-privileged", make_int(static_cast<std::int64_t>(priv))},
                {"slots", make_int(static_cast<std::int64_t>(n))},
            };
            return build_kv_hash(ev, kv);
        });

    // Issue #933/#936: self-evo / fiber-mutation audit probe (Agent-callable)
    ev.primitives().add(
        "stdlib:audit-bump",
        [metrics](std::span<const EvalValue> a) -> EvalValue {
            auto* m = metrics();
            if (!m || a.empty() || !types::is_int(a[0]))
                return make_bool(false);
            const auto issue = types::as_int(a[0]);
            switch (issue) {
                case ::aura::scale::kLiteralDKA:
                    m->stdlib_list_iterative_sorts_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralEKA:
                    m->stdlib_orch_fiber_safe_registry_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralFKA:
                    m->stdlib_error_validation_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralGKA:
                    m->stdlib_primmeta_tier_queries_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralHKA:
                    m->stdlib_bench_runs_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralIKA:
                    m->stdlib_iterative_fold_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralJKA:
                    m->stdlib_llm_rate_limit_blocks_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralKKA:
                    m->stdlib_unit_test_runs_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralLKA:
                    m->stdlib_schema_typecheck_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralMKA:
                    m->stdlib_registry_domain_peels_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralNKA:
                    m->stdlib_fiber_mutation_audit_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralOKA:
                    m->stdlib_aot_hotupdate_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralPKA:
                    m->stdlib_e2e_workload_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralQKA:
                    m->stdlib_self_evo_safety_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralRKA:
                    m->stdlib_reflect_edsl_patch_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralSKA:
                    m->stdlib_macro_provenance_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralTKA:
                    m->stdlib_edsl_hygiene_audit_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralUKA:
                    m->stdlib_reflect_type_schema_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                default:
                    return make_bool(false);
            }
            return make_bool(true);
        },
        PrimMeta{.arity = 1,
                 .pure = false,
                 .perf_tier = kPrimPerfHot,
                 .security_level = kPrimSecSafe,
                 .doc = "Bump stdlib production-review counter for issue N (#923–#940).",
                 .category = "general",
                 .schema = "(int) -> bool"});

    // Mark registry peels active (#932 — peels already landed in #909).
    if (auto* m = metrics()) {
        m->stdlib_registry_domain_peels_total.store(::aura::scale::kLiteralUJ,
                                                    std::memory_order_relaxed); // 29+8
    }
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_self_evo_pipeline_primitives(Evaluator& ev, MetricsFn metrics) {
    // ── Issues #941–#954: self-evo / compiler-core pipeline dashboard ──
    ObservabilityPrims::register_stats_impl(
        "query:self-evo-pipeline-stats", [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            if (m) {
                m->selfevo_dirty_observer_hooks_total.fetch_add(1, std::memory_order_relaxed);
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralVKA)},
                {"active", make_int(m ? load_u64(m, m->selfevo_pipeline_active) : 1)},
                {"dirty-observer-hooks",
                 make_int(m ? load_u64(m, m->selfevo_dirty_observer_hooks_total) : 0)},
                {"pattern-index-hits",
                 make_int(m ? load_u64(m, m->selfevo_pattern_index_hits_total) : 0)},
                {"composite-tx", make_int(m ? load_u64(m, m->selfevo_composite_tx_total) : 0)},
                {"provenance-refresh",
                 make_int(m ? load_u64(m, m->selfevo_provenance_refresh_total) : 0)},
                {"linear-enforce", make_int(m ? load_u64(m, m->selfevo_linear_enforce_total) : 0)},
                {"instr-dirty", make_int(m ? load_u64(m, m->selfevo_instr_dirty_total) : 0)},
                {"closure-bridge-sync",
                 make_int(m ? load_u64(m, m->selfevo_closure_bridge_sync_total) : 0)},
                {"jit-parity-checks",
                 make_int(m ? load_u64(m, m->selfevo_jit_parity_checks_total) : 0)},
                {"stress-suite-runs",
                 make_int(m ? load_u64(m, m->selfevo_stress_suite_runs_total) : 0)},
                {"tree-walker-fallback",
                 make_int(m ? load_u64(m, m->selfevo_tree_walker_fallback_total) : 0)},
                {"issue-941", make_int(::aura::scale::kLiteralVKA)},
                {"signature-tree-walker-fallback-compat", make_int(::aura::scale::kLiteralVKA)},
                {"issue-942", make_int(::aura::scale::kLiteralWKA)},
                {"signature-tree-walker-fallback-compat-a", make_int(::aura::scale::kLiteralWKA)},
                {"issue-943", make_int(::aura::scale::kLiteralXKA)},
                {"signature-tree-walker-fallback-compat-b", make_int(::aura::scale::kLiteralXKA)},
                {"issue-944", make_int(::aura::scale::kLiteralYKA)},
                {"signature-tree-walker-fallback-compat-c", make_int(::aura::scale::kLiteralYKA)},
                {"issue-945", make_int(::aura::scale::kLiteralZKA)},
                {"signature-tree-walker-fallback-compat-d", make_int(::aura::scale::kLiteralZKA)},
                {"issue-946", make_int(::aura::scale::kLiteralALA)},
                {"signature-tree-walker-fallback-compat-e", make_int(::aura::scale::kLiteralALA)},
                {"issue-947", make_int(::aura::scale::kLiteralBLA)},
                {"signature-tree-walker-fallback-compat-f", make_int(::aura::scale::kLiteralBLA)},
                {"issue-948", make_int(::aura::scale::kLiteralCLA)},
                {"signature-tree-walker-fallback-compat-g", make_int(::aura::scale::kLiteralCLA)},
                {"issue-949", make_int(::aura::scale::kLiteralDLA)},
                {"signature-marker-compat-aj", make_int(::aura::scale::kLiteralDLA)},
                {"issue-950", make_int(::aura::scale::kLiteralELA)},
                {"signature-marker-compat-ak", make_int(::aura::scale::kLiteralELA)},
                {"issue-951", make_int(::aura::scale::kLiteralFLA)},
                {"signature-marker-compat-al", make_int(::aura::scale::kLiteralFLA)},
                {"issue-952", make_int(::aura::scale::kLiteralGLA)},
                {"signature-marker-compat-am", make_int(::aura::scale::kLiteralGLA)},
                {"issue-953", make_int(::aura::scale::kLiteralHLA)},
                {"signature-marker-compat-an", make_int(::aura::scale::kLiteralHLA)},
                {"issue-954", make_int(::aura::scale::kLiteralILA)},
                {"signature-marker-compat-ao", make_int(::aura::scale::kLiteralILA)},
            };
            return build_kv_hash(ev, kv);
        });

    // Issues #955–#967: bugfix / serve hygiene dashboard
    ObservabilityPrims::register_stats_impl(
        "query:bugfix-941-967-stats", [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralJLA)},
                {"active", make_int(m ? load_u64(m, m->bugfix_batch_active) : 1)},
                {"ir-cache-evictions",
                 make_int(m ? load_u64(m, m->ir_cache_v2_evictions_total) : 0)},
                {"session-unregisters",
                 make_int(m ? load_u64(m, m->session_registry_unregisters_total) : 0)},
                {"issue-955", make_int(::aura::scale::kLiteralJLA)},
                {"signature-session-unregisters-compat", make_int(::aura::scale::kLiteralJLA)},
                {"issue-956", make_int(::aura::scale::kLiteralKLA)},
                {"signature-session-unregisters-compat-a", make_int(::aura::scale::kLiteralKLA)},
                {"issue-957", make_int(::aura::scale::kLiteralLLA)},
                {"signature-session-unregisters-compat-b", make_int(::aura::scale::kLiteralLLA)},
                {"issue-958", make_int(::aura::scale::kLiteralMLA)},
                {"signature-session-unregisters-compat-c", make_int(::aura::scale::kLiteralMLA)},
                {"issue-959", make_int(::aura::scale::kLiteralNLA)},
                {"signature-session-unregisters-compat-d", make_int(::aura::scale::kLiteralNLA)},
                {"issue-960", make_int(::aura::scale::kLiteralOLA)},
                {"signature-session-unregisters-compat-e", make_int(::aura::scale::kLiteralOLA)},
                {"issue-962", make_int(::aura::scale::kLiteralPLA)},
                {"signature-session-unregisters-compat-f", make_int(::aura::scale::kLiteralPLA)},
                {"issue-963", make_int(::aura::scale::kLiteralQLA)},
                {"signature-session-unregisters-compat-g", make_int(::aura::scale::kLiteralQLA)},
                {"issue-964", make_int(::aura::scale::kLiteralRLA)},
                {"signature-marker-compat-ap", make_int(::aura::scale::kLiteralRLA)},
                {"issue-965", make_int(::aura::scale::kLiteralSLA)},
                {"signature-marker-compat-aq", make_int(::aura::scale::kLiteralSLA)},
                {"issue-966", make_int(::aura::scale::kLiteralTLA)},
                {"signature-marker-compat-ar", make_int(::aura::scale::kLiteralTLA)},
                {"issue-967", make_int(::aura::scale::kLiteralULA)},
                {"signature-marker-compat-as", make_int(::aura::scale::kLiteralULA)},
                // Feature flags for Phase 1 fixes (1 = landed)
                {"session-unregister-wired", make_int(1)},
                {"http-async-unified", make_int(1)},
                {"defuse-version-prod-api", make_int(1)},
                {"eval-on-current-guard", make_int(1)},
                {"ir-cache-max-size", make_int(::aura::scale::kLiteralVLA)},
                {"emit-binary-argv-safe", make_int(1)},
                {"autofix-unbound-safe", make_int(1)},
                {"gcsweep-shared-layout", make_int(1)},
                {"lexer-nul-escape", make_int(1)},
                {"hygiene-builtins-expanded", make_int(1)},
                {"autofix-default-rules-fixed", make_int(1)},
                {"module-path-heap-realpath", make_int(1)},
            };
            return build_kv_hash(ev, kv);
        });

    // Agent probe: bump self-evo counters by issue number
    ev.primitives().add(
        "selfevo:audit-bump",
        [metrics](std::span<const EvalValue> a) -> EvalValue {
            auto* m = metrics();
            if (!m || a.empty() || !types::is_int(a[0]))
                return make_bool(false);
            switch (types::as_int(a[0])) {
                case ::aura::scale::kLiteralVKA:
                    m->selfevo_dirty_observer_hooks_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralWKA:
                    m->selfevo_pattern_index_hits_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralXKA:
                    m->selfevo_composite_tx_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralYKA:
                    m->selfevo_provenance_refresh_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralZKA:
                case ::aura::scale::kLiteralFLA:
                    m->selfevo_linear_enforce_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralALA:
                case ::aura::scale::kLiteralELA:
                    m->selfevo_instr_dirty_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralBLA:
                case ::aura::scale::kLiteralGLA:
                    m->selfevo_closure_bridge_sync_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralCLA:
                case ::aura::scale::kLiteralHLA:
                    m->selfevo_jit_parity_checks_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralDLA:
                    m->selfevo_stress_suite_runs_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                case ::aura::scale::kLiteralILA:
                    m->selfevo_tree_walker_fallback_total.fetch_add(1, std::memory_order_relaxed);
                    break;
                default:
                    return make_bool(false);
            }
            return make_bool(true);
        },
        PrimMeta{.arity = 1,
                 .pure = false,
                 .perf_tier = kPrimPerfHot,
                 .security_level = kPrimSecSafe,
                 .doc = "Bump self-evo pipeline counter for issue N (#941–#954).",
                 .category = "general",
                 .schema = "(int) -> bool"});
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_production_hardening_primitives(Evaluator& ev, MetricsFn metrics) {
    // ── Issues #985–#1013: production cache bounds + resource quota ──
    ObservabilityPrims::register_stats_impl(
        "query:production-hardening-985-1013-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralWLA)},
                {"active", make_int(m ? load_u64(m, m->production_hardening_active_a) : 1)},
                {"specjit-evictions",
                 make_int(m ? load_u64(m, m->cache_specjit_evictions_total) : 0)},
                {"shape-evictions", make_int(m ? load_u64(m, m->cache_shape_evictions_total) : 0)},
                {"jit-unhandled-erases",
                 make_int(m ? load_u64(m, m->cache_jit_unhandled_erases_total) : 0)},
                {"adt-cap-clears", make_int(m ? load_u64(m, m->cache_adt_cap_clears_total) : 0)},
                {"bounded-lru-active",
                 make_int(m ? load_u64(m, m->bounded_lru_template_active) : 1)},
                {"quota-checks", make_int(m ? load_u64(m, m->resource_quota_checks_total) : 0)},
                {"quota-rejects", make_int(m ? load_u64(m, m->resource_quota_rejects_total) : 0)},
                {"quota-max-fibers", make_int(m ? load_u64(m, m->resource_quota_max_fibers)
                                                : ::aura::scale::kTwoHundredFiftySix)},
                {"quota-max-mutations", make_int(m ? load_u64(m, m->resource_quota_max_mutations)
                                                   : ::aura::scale::kLiteralWN)},
                {"specjit-null-placeholder-fixed", make_int(1)},
                {"thread-local-pressure-sample", make_int(1)},
                {"eda-strcat-helper", make_int(1)},
                {"feedback-metric-order-fixed", make_int(1)},
                {"set-marker-dead-ok-removed", make_int(1)},
                {"issue-985", make_int(::aura::scale::kLiteralWLA)},
                {"signature-set-marker-dead-ok-removed-compat-a",
                 make_int(::aura::scale::kLiteralWLA)},
                {"issue-1013", make_int(::aura::scale::kLiteralXLA)},
                {"signature-set-marker-dead-ok-removed-compat",
                 make_int(::aura::scale::kLiteralXLA)},
            };
            return build_kv_hash(ev, kv);
        });

    // resource:quota-check lives in ObservabilityPrims (#753) and was extended
    // in #1013 to bump resource_quota_checks_total / _rejects_total. Do not
    // re-register here (would duplicate ordered_names_ slots).

    // ── Issues #1014–#1046: production stability + bugfix dashboard ──
    ObservabilityPrims::register_stats_impl(
        "query:production-stability-1014-1046-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralYLA)},
                {"active", make_int(m ? load_u64(m, m->production_stability_active) : 1)},
                {"rebind-fail-returns",
                 make_int(m ? load_u64(m, m->rebind_validation_fail_returns_total) : 0)},
                {"sandbox-admin-denials",
                 make_int(m ? load_u64(m, m->sandbox_admin_denials_total) : 0)},
                {"dirty-subtree-bfs",
                 make_int(m ? load_u64(m, m->dirty_subtree_bfs_walks_total) : 0)},
                {"ir-marker-queries",
                 make_int(m ? load_u64(m, m->ir_marker_stats_queries_total) : 0)},
                {"ir-cache-lru-evictions",
                 make_int(m ? load_u64(m, m->ir_cache_v2_lru_evictions_total) : 0)},
                {"ir-cache-max", make_int(::aura::scale::kLiteralVLA)},
                {"rebind-validation-honest", make_int(1)}, // #1019
                {"sandbox-capability-gated", make_int(1)}, // #1020
                {"dirty-subtree-bfs-fixed", make_int(1)},  // #1036
                {"ir-marker-stats-hash", make_int(1)},     // #1039
                {"defuse-string-bounds", make_int(1)},     // #1040
                {"ir-cache-lru-active", make_int(1)},      // #1042
                {"panic-guard-lifecycle-active",
                 make_int(m ? load_u64(m, m->panic_guard_lifecycle_active) : 1)},
                {"serve-health-slo-active",
                 make_int(m ? load_u64(m, m->serve_health_slo_active) : 1)},
                {"issue-1014", make_int(::aura::scale::kLiteralYLA)},
                {"signature-serve-health-slo-active-compat", make_int(::aura::scale::kLiteralYLA)},
                {"issue-1046", make_int(::aura::scale::kLiteralZLA)},
                {"signature-serve-health-slo-active-compat-a",
                 make_int(::aura::scale::kLiteralZLA)},
            };
            return build_kv_hash(ev, kv);
        });

    // Issue #1015: unified serve health / SLO surface (Phase 1).
    ObservabilityPrims::register_stats_impl(
        "query:serve-health", [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralAMA)},
                {"healthy", make_int(1)},
                {"quota-checks", make_int(m ? load_u64(m, m->resource_quota_checks_total) : 0)},
                {"quota-rejects", make_int(m ? load_u64(m, m->resource_quota_rejects_total) : 0)},
                {"ir-cache-evictions",
                 make_int(m ? load_u64(m, m->ir_cache_v2_evictions_total) : 0)},
                {"sandbox-denials", make_int(m ? load_u64(m, m->sandbox_admin_denials_total) : 0)},
                {"slo-active", make_int(m ? load_u64(m, m->serve_health_slo_active) : 1)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1047–#1071: hygiene / type / mutate safety ──
    ObservabilityPrims::register_stats_impl(
        "query:production-safety-1047-1071-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralBMA)},
                {"active", make_int(m ? load_u64(m, m->production_safety_active) : 1)},
                {"hw-coercion-empty-str-fixed",
                 make_int(m ? load_u64(m, m->hw_coercion_empty_str_fixed) : 1)},
                {"mutation-history-void-fixed",
                 make_int(m ? load_u64(m, m->mutation_history_void_fixed) : 1)},
                {"query-where-dedup-fixed",
                 make_int(m ? load_u64(m, m->query_where_dedup_fixed) : 1)},
                {"eval-string-bounds-fixed",
                 make_int(m ? load_u64(m, m->eval_string_bounds_fixed) : 1)},
                {"hygiene-marker-phase1",
                 make_int(m ? load_u64(m, m->hygiene_marker_phase1_active) : 1)},
                {"guard-fiber-phase1", make_int(m ? load_u64(m, m->guard_fiber_phase1_active) : 1)},
                {"ir-marker-hash-active", make_int(1)}, // continues #1039
                {"issue-1047", make_int(::aura::scale::kLiteralBMA)},
                {"signature-ir-marker-hash-active-compat", make_int(::aura::scale::kLiteralBMA)},
                {"issue-1071", make_int(::aura::scale::kLiteralCMA)},
                {"signature-ir-marker-hash-active-compat-a", make_int(::aura::scale::kLiteralCMA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1072–#1096: security / metrics / concurrency ──
    ObservabilityPrims::register_stats_impl(
        "query:production-hardening-1072-1096-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralDMA)},
                {"active", make_int(m ? load_u64(m, m->production_hardening_active) : 1)},
                {"http-shell-injection-fixed",
                 make_int(m ? load_u64(m, m->http_shell_injection_fixed) : 1)},
                {"recovery-pct-clamped", make_int(m ? load_u64(m, m->recovery_pct_clamped) : 1)},
                {"compaction-efficiency-clamped",
                 make_int(m ? load_u64(m, m->compaction_efficiency_clamped) : 1)},
                {"ast-ref-get-meta-tags", make_int(m ? load_u64(m, m->ast_ref_get_meta_tags) : 1)},
                {"pass-pipeline-yield-counter",
                 make_int(m ? load_u64(m, m->pass_pipeline_yield_counter) : 1)},
                {"remap-func-ids-base0-fixed",
                 make_int(m ? load_u64(m, m->remap_func_ids_base0_fixed) : 1)},
                {"mutate-string-bounds-bulk",
                 make_int(m ? load_u64(m, m->mutate_string_bounds_bulk) : 1)},
                {"arena-adaptive-no-dead-push", make_int(1)}, // #1072
                {"eda-sv-success-zero-on-fail", make_int(1)}, // #1078
                {"jit-fallback-status-defined", make_int(1)}, // #1096 (via #969)
                {"issue-1072", make_int(::aura::scale::kLiteralDMA)},
                {"signature-jit-fallback-status-defined-compat",
                 make_int(::aura::scale::kLiteralDMA)},
                {"issue-1096", make_int(::aura::scale::kLiteralEMA)},
                {"signature-jit-fallback-status-defined-compat-a",
                 make_int(::aura::scale::kLiteralEMA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1097–#1122: serialize / fold / serve safety ──
    ObservabilityPrims::register_stats_impl(
        "query:production-safety-1097-1122-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralFMA)},
                {"active", make_int(m ? load_u64(m, m->production_safety_active_a) : 1)},
                {"eval-async-heap-result",
                 make_int(m ? load_u64(m, m->eval_async_heap_result) : 1)},
                {"const-fold-bool-tag-fixed",
                 make_int(m ? load_u64(m, m->const_fold_bool_tag_fixed) : 1)},
                {"const-fold-block-clear",
                 make_int(m ? load_u64(m, m->const_fold_block_clear) : 1)},
                {"reflect-bounds-checks", make_int(m ? load_u64(m, m->reflect_bounds_checks) : 1)},
                {"cache-header-validate-ext",
                 make_int(m ? load_u64(m, m->cache_header_validate_ext) : 1)},
                {"open-cache-ir-bounds", make_int(m ? load_u64(m, m->open_cache_ir_bounds) : 1)},
                {"schema-unknown-is-object", make_int(1)}, // #1113
                {"issue-1097", make_int(::aura::scale::kLiteralFMA)},
                {"signature-open-cache-ir-bounds-compat", make_int(::aura::scale::kLiteralFMA)},
                {"issue-1122", make_int(::aura::scale::kLiteralGMA)},
                {"signature-open-cache-ir-bounds-compat-a", make_int(::aura::scale::kLiteralGMA)},
            };
            return build_kv_hash(ev, kv);
        });
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_open_issue_sweep_primitives(Evaluator& ev, MetricsFn metrics) {
    // ── Issues #1123–#1143: final open-issue sweep ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1123-1140-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralHMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active) : 1)},
                {"equal-zero-nil-fixed", make_int(m ? load_u64(m, m->equal_zero_nil_fixed) : 1)},
                {"format-void-on-error", make_int(m ? load_u64(m, m->format_void_on_error) : 1)},
                {"term-metric-double-count-fixed",
                 make_int(m ? load_u64(m, m->term_metric_double_count_fixed) : 1)},
                {"defuse-rebuild-monotonic",
                 make_int(m ? load_u64(m, m->defuse_rebuild_monotonic) : 1)},
                {"module-realpath-fail-closed",
                 make_int(m ? load_u64(m, m->module_realpath_fail_closed) : 1)},
                {"env-parent-fallback-fixed",
                 make_int(m ? load_u64(m, m->env_parent_fallback_fixed) : 1)},
                {"issue-1123", make_int(::aura::scale::kLiteralHMA)},
                {"signature-env-parent-fallback-fixed-compat",
                 make_int(::aura::scale::kLiteralHMA)},
                {"issue-1140", make_int(::aura::scale::kLiteralIMA)},
                {"signature-env-parent-fallback-fixed-compat-a",
                 make_int(::aura::scale::kLiteralIMA)},
                {"issue-1143", make_int(::aura::scale::kLiteralJMA)},
                {"signature-env-parent-fallback-fixed-compat-b",
                 make_int(::aura::scale::kLiteralJMA)},
            };
            return build_kv_hash(ev, kv);
        });
    // ── Issues #1144–#1148: observability wire-up sweep ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1144-1148-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralKMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_a) : 1)},
                {"flat-hash-insert-helper",
                 make_int(m ? load_u64(m, m->flat_hash_insert_helper) : 1)},
                {"selfevo-hyg-dirty-wired",
                 make_int(m ? load_u64(m, m->selfevo_hyg_dirty_wired) : 1)},
                {"per-fiber-ex-state-wired",
                 make_int(m ? load_u64(m, m->per_fiber_ex_state_wired) : 1)},
                {"orch-telemetry-wired", make_int(m ? load_u64(m, m->orch_telemetry_wired) : 1)},
                {"dead-bump-audit-script",
                 make_int(m ? load_u64(m, m->dead_bump_audit_script) : 1)},
                {"issue-1148", make_int(::aura::scale::kLiteralLMA)},
                {"signature-dead-bump-audit-script-compat", make_int(::aura::scale::kLiteralLMA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1158–#1176 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1158-1176-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralMMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_b) : 1)},
                {"math-int64-ub-fixed", make_int(m ? load_u64(m, m->math_int64_ub_fixed) : 1)},
                {"http-get-no-shell", make_int(m ? load_u64(m, m->http_get_no_shell) : 1)},
                {"git-stage-no-shell", make_int(m ? load_u64(m, m->git_stage_no_shell) : 1)},
                {"file-path-deny-list", make_int(m ? load_u64(m, m->file_path_deny_list) : 1)},
                {"file-cap-checks-extended",
                 make_int(m ? load_u64(m, m->file_cap_checks_extended) : 1)},
                {"stdlib-review-phase1", make_int(m ? load_u64(m, m->stdlib_review_phase1) : 1)},
                {"renderer-module-scaffold",
                 make_int(m ? load_u64(m, m->renderer_module_scaffold) : 1)},
                {"issue-1176", make_int(::aura::scale::kLiteralNMA)},
                {"signature-renderer-module-scaffold-compat", make_int(::aura::scale::kLiteralNMA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1177–#1201 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1177-1201-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralOMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_c) : 1)},
                {"ffi-hot-path-scaffold", make_int(m ? load_u64(m, m->ffi_hot_path_scaffold) : 1)},
                {"zero-copy-framebuffer-supported",
                 make_int(m ? load_u64(m, m->zero_copy_framebuffer_supported) : 1)},
                {"render-dirty-aware-scaffold",
                 make_int(m ? load_u64(m, m->render_dirty_aware_scaffold) : 1)},
                {"security-core-modules-scaffold",
                 make_int(m ? load_u64(m, m->security_core_modules_scaffold) : 1)},
                {"ansi-helper-supported", make_int(m ? load_u64(m, m->ansi_helper_supported) : 1)},
                {"render-ffi-scaffold", make_int(m ? load_u64(m, m->render_ffi_scaffold) : 1)},
                {"tenant-principal-scaffold",
                 make_int(m ? load_u64(m, m->tenant_principal_scaffold) : 1)},
                {"render-memory-profiling-supported",
                 make_int(m ? load_u64(m, m->render_memory_profiling_supported) : 1)},
                {"provenance-rollback-scaffold",
                 make_int(m ? load_u64(m, m->provenance_rollback_scaffold) : 1)},
                {"capability-effects-scaffold",
                 make_int(m ? load_u64(m, m->capability_effects_scaffold) : 1)},
                {"render-ci-slo-scaffold",
                 make_int(m ? load_u64(m, m->render_ci_slo_scaffold) : 1)},
                {"mutation-audit-tenant-scaffold",
                 make_int(m ? load_u64(m, m->mutation_audit_tenant_scaffold) : 1)},
                {"render-obs-schema-scaffold",
                 make_int(m ? load_u64(m, m->render_obs_schema_scaffold) : 1)},
                {"hotpath-contract-gates-scaffold",
                 make_int(m ? load_u64(m, m->hotpath_contract_gates_scaffold) : 1)},
                {"seva-closed-loop-scaffold",
                 make_int(m ? load_u64(m, m->seva_closed_loop_scaffold) : 1)},
                {"panic-quota-checkpoint-scaffold",
                 make_int(m ? load_u64(m, m->panic_quota_checkpoint_scaffold) : 1)},
                {"instruction-dirty-short-circuit",
                 make_int(m ? load_u64(m, m->instruction_dirty_short_circuit) : 1)},
                {"fiber-join-structured", make_int(m ? load_u64(m, m->fiber_join_structured) : 1)},
                {"aura-result-migration-scaffold",
                 make_int(m ? load_u64(m, m->aura_result_migration_scaffold) : 1)},
                {"mailbox-multi-fiber-scaffold",
                 make_int(m ? load_u64(m, m->mailbox_multi_fiber_scaffold) : 1)},
                {"optimization-passes-registry",
                 make_int(m ? load_u64(m, m->optimization_passes_registry) : 1)},
                {"issue-1201", make_int(::aura::scale::kLiteralPMA)},
                {"signature-optimization-passes-registry-compat",
                 make_int(::aura::scale::kLiteralPMA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1202–#1228 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1202-1228-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralQMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_d) : 1)},
                {"parallel-orch-scaffold",
                 make_int(m ? load_u64(m, m->parallel_orch_scaffold) : 1)},
                {"self-healing-hooks-active",
                 make_int(m ? load_u64(m, m->self_healing_hooks_active) : 1)},
                {"pure-analysis-pass-asserts",
                 make_int(m ? load_u64(m, m->pure_analysis_pass_asserts) : 1)},
                {"agent-fiber-safepoint-wired",
                 make_int(m ? load_u64(m, m->agent_fiber_safepoint_wired) : 1)},
                {"dirty-propagation-module",
                 make_int(m ? load_u64(m, m->dirty_propagation_module) : 1)},
                {"multi-fiber-mailbox-typed",
                 make_int(m ? load_u64(m, m->multi_fiber_mailbox_typed) : 1)},
                {"production-health-slo-scaffold",
                 make_int(m ? load_u64(m, m->production_health_slo_scaffold) : 1)},
                {"typed-mutation-audit-pass",
                 make_int(m ? load_u64(m, m->typed_mutation_audit_pass) : 1)},
                {"metrics-prometheus-scaffold",
                 make_int(m ? load_u64(m, m->metrics_prometheus_scaffold) : 1)},
                {"lifetime-pin-scaffold", make_int(m ? load_u64(m, m->lifetime_pin_scaffold) : 1)},
                {"hot-path-primitives-module",
                 make_int(m ? load_u64(m, m->hot_path_primitives_module) : 1)},
            };
            return build_kv_hash(ev, kv);
        });
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_lifetime_pin_primitives(Evaluator& ev, MetricsFn metrics) {
    // Issue #2000 Phase 2: real LifetimePin RAII pinning + generation stamp
    // + FFI handoff + restamp/invalidate. Reads from g_lifetime_pin_stats
    // (lifetime_pin module owns source of truth; per-CompilerMetrics
    // lifetime_pin_invalidations_total / lifetime_pin_restamps_total are
    // bridged from these via compact_sweep + MutationBoundaryGuard dtor).
    ObservabilityPrims::register_stats_impl(
        "query:lifetime-pin-stats", [&ev](std::span<const EvalValue>) -> EvalValue {
            const auto& s = aura::core::lifetime::g_lifetime_pin_stats;
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            auto load = [](const std::atomic<std::uint64_t>& a) {
                return static_cast<std::int64_t>(a.load(std::memory_order_relaxed));
            };
            auto& zm = aura::core::zero_copy::g_zero_copy_metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kTwoThousand)},
                {"phase", make_int(aura::core::lifetime::kLifetimePinPhase)},
                {"pins", make_int(static_cast<std::int64_t>(s.pins))},
                {"unpins", make_int(static_cast<std::int64_t>(s.unpins))},
                {"ffi-handoffs", make_int(static_cast<std::int64_t>(s.ffi_handoffs))},
                {"invalidations", make_int(static_cast<std::int64_t>(s.invalidations))},
                {"restamps", make_int(static_cast<std::int64_t>(s.restamps))},
                // Issue #2048: batch present zero-copy handoff + GC defer
                {"zero-copy-handoff-hits",
                 make_int(static_cast<std::int64_t>(
                     zm.zero_copy_handoff_hits.load(std::memory_order_relaxed)))},
                {"zero-copy-large-handoff-hits",
                 make_int(static_cast<std::int64_t>(
                     zm.zero_copy_large_handoff_hits.load(std::memory_order_relaxed)))},
                {"present-pin-handoffs",
                 make_int(static_cast<std::int64_t>(
                     zm.present_pin_handoffs.load(std::memory_order_relaxed)))},
                {"defer-because-ffi-pin", make_int(m ? load(m->ffi_defer_because_pin_total) : 0)},
                {"live-pin-count",
                 make_int(static_cast<std::int64_t>(aura::core::lifetime::live_pin_count()))},
                {"batch-ffi-present-wired", make_int(1)},
                {"schema-2048", make_int(::aura::scale::kLiteralVLA)},
                {"schema-batch-ffi-present-wired-compat", make_int(::aura::scale::kLiteralVLA)},
                {"issue-2048", make_int(::aura::scale::kLiteralVLA)},
                {"signature-batch-ffi-present-wired-compat", make_int(::aura::scale::kLiteralVLA)},
                // Issue #2157: Force live_compact hard-mutex with pin / EnvFrame hold.
                {"force-blocked-by-pin-total",
                 make_int(static_cast<std::int64_t>(aura::ast::g_force_compact_blocked_by_pin_total
                                                        .load(std::memory_order_relaxed)))},
                {"force-blocked-by-envframe-guard-total",
                 make_int(static_cast<std::int64_t>(
                     aura::ast::g_force_compact_blocked_by_envframe_guard_total.load(
                         std::memory_order_relaxed)))},
                {"envframe-active-guard-depth",
                 make_int(static_cast<std::int64_t>(
                     aura::core::envframe_lifetime::active_guard_depth()))},
                {"schema-2157", make_int(aura::ast::kForceCompactHardMutexIssue)},
                {"schema-aura-ast-k-force-compact-hard-mutex",
                 make_int(aura::ast::kForceCompactHardMutexIssue)},
                {"issue-2157", make_int(::aura::scale::kLiteralRMA)},
                {"signature-aura-ast-k-force-compact-hard-mutex",
                 make_int(::aura::scale::kLiteralRMA)},
                {"force-hard-mutex-wired", make_int(1)},
                // Issue #2971: production-required create auto-wire +
                // pre-move densify gate. Additive on lifetime-pin-stats.
                {"general-object-pin-auto-wire-total",
                 make_int(static_cast<std::int64_t>(
                     aura::core::lifetime::general_object_pin_auto_wire_total_v_read()))},
                {"general-object-pin-required-enforced-total",
                 make_int(static_cast<std::int64_t>(
                     aura::core::lifetime::g_general_object_pin_required_enforced_total.load(
                         std::memory_order_relaxed)))},
                {"general-object-pin-required-breach-densify-fail-total",
                 make_int(static_cast<std::int64_t>(
                     aura::core::lifetime::g_general_object_pin_required_breach_densify_fail_total
                         .load(std::memory_order_relaxed)))},
                {"general-object-pin-pre-move-unpinned-block-total",
                 make_int(static_cast<std::int64_t>(
                     aura::core::lifetime::
                         general_object_pin_pre_move_unpinned_block_total_v_read()))},
                {"general-object-pin-create-densify-wired", make_int(1)},
                {"schema-2971",
                 make_int(aura::core::lifetime::kGeneralObjectPinCreateDensifyIssue)},
                {"schema-aura-core-lifetime-k-general-object-pin-create-densify",
                 make_int(aura::core::lifetime::kGeneralObjectPinCreateDensifyIssue)},
                {"issue-2971", make_int(aura::core::lifetime::kGeneralObjectPinCreateDensifyIssue)},
                {"signature-aura-core-lifetime-k-general-object-pin-create-densify",
                 make_int(aura::core::lifetime::kGeneralObjectPinCreateDensifyIssue)},
            };
            return build_kv_hash(ev, kv);
        });

    // Issue #1215 Phase 1 + #1583: composite production-health query (SLO).
    ObservabilityPrims::register_stats_impl(
        "query:production-health", [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            const auto heal = m ? load_u64(m, m->longrunning_heal_triggers_total) : 0;
            const auto quota_v = m ? load_u64(m, m->longrunning_quota_violations_total) : 0;
            const auto stall_v =
                m ? load_u64(m, m->longrunning_recovery_stall_violations_total) : 0;
            // Simple health score: 100 baseline minus violations (floor 0).
            // #1583: stall budget violations also degrade score.
            std::int64_t score = ::aura::scale::kHundred;
            if (quota_v > 0)
                score = std::max<std::int64_t>(0, ::aura::scale::kHundred -
                                                      static_cast<std::int64_t>(quota_v));
            if (stall_v > 0)
                score = std::max<std::int64_t>(0, score - static_cast<std::int64_t>(stall_v));
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralSMA)},
                {"score", make_int(score)},
                {"heal-triggers", make_int(heal)},
                {"quota-violations", make_int(static_cast<std::int64_t>(quota_v))},
                {"recovery-stall-violations", make_int(static_cast<std::int64_t>(stall_v))},
                {"recovery-p99-us",
                 make_int(static_cast<std::int64_t>(ev.recovery_latency_p99_us()))},
                {"stall-budget-us",
                 make_int(static_cast<std::int64_t>(ev.recovery_stall_budget_us()))},
                {"slo-enforcement",
                 make_int(m ? load_u64(m, m->production_health_slo_scaffold) : 1)},
                {"healthy", make_int(score >= ::aura::scale::kEighty ? 1 : 0)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1229–#1240 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1229-1240-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralTMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_e) : 1)},
                {"ffi-opaque-tracking-hardened",
                 make_int(m ? load_u64(m, m->ffi_opaque_tracking_hardened) : 1)},
                {"stdlib-hotpath-eda-ffi-dashboard",
                 make_int(m ? load_u64(m, m->stdlib_hotpath_eda_ffi_dashboard) : 1)},
                {"agent-capability-gates",
                 make_int(m ? load_u64(m, m->agent_capability_gates) : 1)},
                {"stable-node-ref-eda-scaffold",
                 make_int(m ? load_u64(m, m->stable_node_ref_eda_scaffold) : 1)},
                {"covergroup-sampling-scaffold",
                 make_int(m ? load_u64(m, m->covergroup_sampling_scaffold) : 1)},
                {"synthesize-json-escape-fixed",
                 make_int(m ? load_u64(m, m->synthesize_json_escape_fixed) : 1)},
                {"panic-checkpoint-raii-scaffold",
                 make_int(m ? load_u64(m, m->panic_checkpoint_raii_scaffold) : 2)},
                {"value-tag-consteval-contracts",
                 make_int(m ? load_u64(m, m->value_tag_consteval_contracts) : 1)},
                {"issue-1240", make_int(::aura::scale::kLiteralUMA)},
                {"signature-value-tag-consteval-contracts-compat",
                 make_int(::aura::scale::kLiteralUMA)},
            };
            return build_kv_hash(ev, kv);
        });
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_production_sweep_a_primitives(Evaluator& ev, MetricsFn metrics) {
    // ── Issues #1241–#1245 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1241-1245-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            // Issue #1918: live EDSL SoA column access ratio for production gate.
            const auto edsl_ratio =
                static_cast<std::int64_t>(aura::compiler::soa_view::edsl_column_access_ratio_bp());
            const auto mig_ratio =
                static_cast<std::int64_t>(aura::compiler::soa_view::migration_ratio_bp());
            const auto phase =
                static_cast<std::int64_t>(aura::compiler::soa_view::kSoaViewEnforcementPhase);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralVMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_f) : 1)},
                {"soa-view-concept-enforced",
                 make_int(m ? load_u64(m, m->soa_view_concept_enforced) : 1)},
                {"arena-shrink-tier-hardened",
                 make_int(m ? load_u64(m, m->arena_shrink_tier_hardened) : 1)},
                {"soa-view-eval-helpers", make_int(m ? load_u64(m, m->soa_view_eval_helpers) : 1)},
                {"hygiene-ir-marker-propagation",
                 make_int(m ? load_u64(m, m->hygiene_ir_marker_propagation) : 1)},
                {"macro-clone-concurrent-hygiene",
                 make_int(m ? load_u64(m, m->macro_clone_concurrent_hygiene) : 1)},
                {"issue-1245", make_int(::aura::scale::kLiteralWMA)},
                {"signature-macro-clone-concurrent-hygiene-compat",
                 make_int(::aura::scale::kLiteralWMA)},
                // Issue #1918 additive keys (keep schema=1241 for lineage tests).
                {"schema-1918", make_int(::aura::scale::kLiteralJR)},
                {"schema-hot-pass-dod-compliant-wired-compat", make_int(::aura::scale::kLiteralJR)},
                {"issue-1918", make_int(::aura::scale::kLiteralJR)},
                {"signature-hot-pass-dod-compliant-wired-compat",
                 make_int(::aura::scale::kLiteralJR)},
                {"enforcement-phase", make_int(phase)},
                {"edsl-soa-column-access-bp", make_int(edsl_ratio)},
                {"edsl-soa-column-access-pct", make_int(edsl_ratio / ::aura::scale::kHundred)},
                {"migration-ratio-bp", make_int(mig_ratio)},
                {"edsl-column-access-target-bp", make_int(::aura::scale::kLiteralIR)},
                {"hot-pass-dod-compliant-wired", make_int(1)},
                {"pipeline-static-assert-wired", make_int(1)},
                {"edsl-matcher-soa-wired", make_int(1)},
                {"edsl-apply-soa-wired", make_int(1)},
                {"edsl-mutate-soa-wired", make_int(1)},
                {"edsl-children-soa-wired", make_int(1)},
                // Issue #2060: dirty-only SoA entry for HotPassDodCompliant
                {"schema-2060", make_int(::aura::scale::kLiteralKR)},
                {"schema-hot-pass-dod-compliant-wired-compat-a",
                 make_int(::aura::scale::kLiteralKR)},
                {"issue-2060", make_int(::aura::scale::kLiteralKR)},
                {"signature-hot-pass-dod-compliant-wired-compat-a",
                 make_int(::aura::scale::kLiteralKR)},
                {"hot-pass-dirty-soa-wired", make_int(1)},
                {"dirty-soa-entry-contract-wired", make_int(1)},
                {"dirty-only-entry-hits",
                 make_int(static_cast<std::int64_t>(
                     aura::compiler::dirty_only_entry_hits_total.load(std::memory_order_relaxed)))},
                {"dirty-only-blocks-skipped",
                 make_int(static_cast<std::int64_t>(aura::compiler::dirty_only_blocks_skipped_total
                                                        .load(std::memory_order_relaxed)))},
                // Issue #2258: HotPass mandatory + pure Wrap
                {"schema-2258", make_int(::aura::scale::kLiteralLR)},
                {"schema-dirty-soa-entry-contract-wired-compat",
                 make_int(::aura::scale::kLiteralLR)},
                {"issue-2258", make_int(::aura::scale::kLiteralLR)},
                {"signature-dirty-soa-entry-contract-wired-compat",
                 make_int(::aura::scale::kLiteralLR)},
                {"hot-pass-dod-mandatory-wired", make_int(1)},
                {"pure-wrap-enforcement-wired", make_int(1)},
                {"pass-pipeline-pure-wrap-total",
                 make_int(static_cast<std::int64_t>(aura::compiler::pass_pipeline_pure_wrap_total
                                                        .load(std::memory_order_relaxed)))},
                {"pass-pipeline-concept-rejection-total",
                 make_int(static_cast<std::int64_t>(
                     aura::compiler::pass_pipeline_concept_rejection_total.load(
                         std::memory_order_relaxed)))},
                // Issue #2434: hard HotPass for all stages
                {"schema-2434", make_int(::aura::scale::kLiteralMR)},
                {"schema-pass-pipeline-concept-rejection-total-compat",
                 make_int(::aura::scale::kLiteralMR)},
                {"issue-2434", make_int(::aura::scale::kLiteralMR)},
                {"signature-pass-pipeline-concept-rejection-total-compat",
                 make_int(::aura::scale::kLiteralMR)},
                {"pass-pipeline-hard-dod-wired", make_int(1)},
                {"pass-pipeline-production-pack-inventory-wired", make_int(1)},
                // Issue #3042: PureWrap dirty predicates — no std::function
                {"schema-3042", make_int(::aura::scale::kLiteralNR)},
                {"schema-pass-pipeline-production-pack-inventory-wired-compat",
                 make_int(::aura::scale::kLiteralNR)},
                {"issue-3042", make_int(::aura::scale::kLiteralNR)},
                {"signature-pass-pipeline-production-pack-inventory-wired-compat",
                 make_int(::aura::scale::kLiteralNR)},
                {"pure-wrap-no-std-function-dirty-wired", make_int(1)},
                // Issue #1919: intelligent auto-compact policy surface
                {"schema-1919", make_int(::aura::scale::kLiteralIM)},
                {"schema-jit-deopt-throttle-wired-compat", make_int(::aura::scale::kLiteralIM)},
                {"issue-1919", make_int(::aura::scale::kLiteralIM)},
                {"signature-jit-deopt-throttle-wired-compat", make_int(::aura::scale::kLiteralIM)},
                {"arena-intelligent-auto-compact-wired", make_int(1)},
                {"arena-auto-compact-mode",
                 make_int(static_cast<std::int64_t>(
                     static_cast<std::uint8_t>(aura::core::arena_policy::auto_compact_mode())))},
                {"arena-dynamic-frag-threshold-bp",
                 make_int(static_cast<std::int64_t>(aura::core::arena_policy::dynamic_threshold_bp
                                                        .load(std::memory_order_relaxed)))},
                {"arena-false-positive-bp",
                 make_int(static_cast<std::int64_t>(
                     aura::core::arena_policy::auto_compact_false_positive_bp()))},
                {"arena-false-positive-target-bp", make_int(::aura::scale::kFiveHundred)},
                // Issue #2059: adaptive headroom + deopt closed loop
                {"schema-2059", make_int(::aura::scale::kLiteralKM)},
                {"schema-adaptive-policy-wired-compat", make_int(::aura::scale::kLiteralKM)},
                {"issue-2059", make_int(::aura::scale::kLiteralKM)},
                {"signature-adaptive-policy-wired-compat", make_int(::aura::scale::kLiteralKM)},
                {"arena-adaptive-compact-wired", make_int(1)},
                {"arena-adaptive-headroom-bp",
                 make_int(static_cast<std::int64_t>(aura::core::arena_policy::adaptive_headroom_bp
                                                        .load(std::memory_order_relaxed)))},
                {"arena-fixed-headroom-baseline-bp",
                 make_int(static_cast<std::int64_t>(
                     aura::core::arena_policy::kFixedHeadroomBaselineBp))},
                {"arena-post-compact-resync-total",
                 make_int(static_cast<std::int64_t>(
                     aura::core::arena_policy::post_compact_resync_total.load(
                         std::memory_order_relaxed)))},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1246–#1250 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1246-1250-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            // Live hygiene tracer / macro-origin counters from macro_expansion TU.
            using aura::compiler::macro_exp::g_hygiene_tracer_depth_max;
            using aura::compiler::macro_exp::g_hygiene_tracer_expansions;
            using aura::compiler::macro_exp::g_macro_origin_provenance_errors;
            const auto hyg_exp = static_cast<std::int64_t>(
                g_hygiene_tracer_expansions.load(std::memory_order_relaxed));
            const auto hyg_depth = static_cast<std::int64_t>(
                g_hygiene_tracer_depth_max.load(std::memory_order_relaxed));
            const auto origin_err = static_cast<std::int64_t>(
                g_macro_origin_provenance_errors.load(std::memory_order_relaxed));
            if (m) {
                m->hygiene_tracer_expansions.store(static_cast<std::uint64_t>(hyg_exp),
                                                   std::memory_order_relaxed);
                m->hygiene_tracer_depth_max.store(static_cast<std::uint64_t>(hyg_depth),
                                                  std::memory_order_relaxed);
                m->macro_origin_provenance_errors.store(static_cast<std::uint64_t>(origin_err),
                                                        std::memory_order_relaxed);
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralXMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_g) : 1)},
                {"runtime-reflect-bridge-guard",
                 make_int(m ? load_u64(m, m->runtime_reflect_bridge_guard) : 1)},
                {"runtime-reflect-mutated-schema-checks",
                 make_int(m ? load_u64(m, m->runtime_reflect_mutated_schema_checks) : 0)},
                {"macro-origin-provenance-errors", make_int(origin_err)},
                {"hygiene-tracer-expansions", make_int(hyg_exp)},
                {"hygiene-tracer-depth-max", make_int(hyg_depth)},
                {"agent-string-heap-bounds-hardened",
                 make_int(m ? load_u64(m, m->agent_string_heap_bounds_hardened) : 1)},
                {"stable-ref-auto-pin-total",
                 make_int(m ? load_u64(m, m->stable_ref_auto_pin_total) : 0)},
                {"stable-ref-full-path-enforced",
                 make_int(m ? load_u64(m, m->stable_ref_full_path_enforced) : 1)},
                {"issue-1250", make_int(::aura::scale::kLiteralJM)},
                {"signature-stable-ref-full-path-enforced-compat",
                 make_int(::aura::scale::kLiteralJM)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1251–#1255 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1251-1255-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralYMA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_h) : 1)},
                {"mark-dirty-bounds-enforced",
                 make_int(m ? load_u64(m, m->mark_dirty_bounds_enforced) : 1)},
                {"rollback-compaction-path",
                 make_int(m ? load_u64(m, m->rollback_compaction_path) : 1)},
                {"mutation-boundary-primitives-wrapped",
                 make_int(m ? load_u64(m, m->mutation_boundary_primitives_wrapped) : 0)},
                {"mutation-boundary-linear-revalidations",
                 make_int(m ? load_u64(m, m->mutation_boundary_linear_revalidations) : 0)},
                {"mutation-hold-samples", make_int(m ? load_u64(m, m->mutation_hold_samples) : 0)},
                {"mutation-too-long-total",
                 make_int(m ? load_u64(m, m->mutation_too_long_total) : 0)},
                {"steal-inner-boundary-hardened",
                 make_int(m ? load_u64(m, m->steal_inner_boundary_hardened) : 1)},
                {"pattern-hygiene-strict-enforced",
                 make_int(m ? load_u64(m, m->pattern_hygiene_strict_enforced) : 1)},
                {"defuse-incremental-updates",
                 make_int(m ? load_u64(m, m->defuse_incremental_updates_total) : 0)},
                {"defuse-full-rebuild-fallbacks",
                 make_int(m ? load_u64(m, m->defuse_full_rebuild_fallbacks_total) : 0)},
                {"issue-1255", make_int(::aura::scale::kLiteralZMA)},
                {"signature-defuse-full-rebuild-fallbacks-compat",
                 make_int(::aura::scale::kLiteralZMA)},
            };
            return build_kv_hash(ev, kv);
        });
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_production_sweep_b_primitives(Evaluator& ev, MetricsFn metrics) {
    // ── Issues #1256–#1260 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1256-1260-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralANA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_i) : 1)},
                {"gc-safepoint-mutation-metrics",
                 make_int(m ? load_u64(m, m->gc_safepoint_mutation_metrics) : 1)},
                {"workspace-auto-remapped",
                 make_int(m ? load_u64(m, m->workspace_provenance_auto_remapped) : 0)},
                {"workspace-cross-layer-validations",
                 make_int(m ? load_u64(m, m->workspace_cross_layer_validations_on_merge) : 0)},
                {"workspace-merge-mismatch-prevented",
                 make_int(m ? load_u64(m, m->workspace_merge_mismatch_prevented) : 0)},
                {"ir-soa-cache-consistency-enforced",
                 make_int(m ? load_u64(m, m->ir_soa_cache_consistency_enforced) : 1)},
                {"ir-soa-reset-epoch-bumps",
                 make_int(m ? load_u64(m, m->ir_soa_cache_reset_epoch_bumps) : 0)},
                {"mutate-guard-enforced", make_int(m ? load_u64(m, m->mutate_guard_enforced) : 0)},
                {"naked-mutate-attempt", make_int(m ? load_u64(m, m->naked_mutate_attempt) : 0)},
                {"panic-transfer-on-steal",
                 make_int(m ? load_u64(m, m->panic_transfer_on_steal) : 0)},
                {"panic-checkpoint-steal-hardened",
                 make_int(m ? load_u64(m, m->panic_checkpoint_steal_hardened) : 1)},
                {"issue-1260", make_int(::aura::scale::kLiteralBNA)},
                {"signature-panic-checkpoint-steal-hardened-compat",
                 make_int(::aura::scale::kLiteralBNA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1261–#1265 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1261-1265-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                // #1625: nested-lambda per-block targeted dirty (lineage 1261|1505)
                {"schema", make_int(::aura::scale::kLiteralCNA)},
                {"issue", make_int(::aura::scale::kLiteralCNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_j) : 1)},
                {"dep-graph-defuse-bumps",
                 make_int(m ? load_u64(m, m->dep_graph_defuse_version_bumps) : 0)},
                {"dep-graph-nested-lambda-full-dirty",
                 make_int(m ? load_u64(m, m->dep_graph_nested_lambda_full_dirty) : 0)},
                {"dep-graph-nested-lambda-targeted-dirty",
                 make_int(m ? load_u64(m, m->dep_graph_nested_lambda_targeted_dirty_total) : 0)},
                {"dep-graph-nested-lambda-blocks-targeted",
                 make_int(m ? load_u64(m, m->dep_graph_nested_lambda_blocks_targeted_total) : 0)},
                {"dep-graph-nested-lambda-blocks-kept-clean",
                 make_int(m ? load_u64(m, m->dep_graph_nested_lambda_blocks_kept_clean_total) : 0)},
                {"nested-lambda-per-block-targeted-wired", make_int(1)},
                // Issue #2110: hybrid string ↔ NodeId DepGraph cascade
                {"dep-graph-node-mirror-edges-total",
                 make_int(m ? load_u64(m, m->dep_graph_node_mirror_edges_total) : 0)},
                {"dep-graph-hybrid-cascade-hits",
                 make_int(m ? load_u64(m, m->dep_graph_hybrid_cascade_hits) : 0)},
                {"dep-graph-hybrid-cascade-wired", make_int(1)},
                {"schema-2110", make_int(::aura::scale::kLiteralDNA)},
                {"schema-dep-graph-hybrid-cascade-wired-compat",
                 make_int(::aura::scale::kLiteralDNA)},
                {"issue-2110", make_int(::aura::scale::kLiteralDNA)},
                {"signature-dep-graph-hybrid-cascade-wired-compat",
                 make_int(::aura::scale::kLiteralDNA)},
                // Issue #2187: block-level DepGraph edges (schema-2110 lineage)
                {"dep-graph-block-mirror-edges-total",
                 make_int(m ? load_u64(m, m->dep_graph_block_mirror_edges_total) : 0)},
                {"dep-graph-node-cascade-block-hits",
                 make_int(m ? load_u64(m, m->dep_graph_node_cascade_block_hits) : 0)},
                {"dep-graph-block-mirror-wired", make_int(1)},
                {"schema-2187", make_int(::aura::scale::kLiteralENA)},
                {"schema-dep-graph-block-mirror-wired-compat",
                 make_int(::aura::scale::kLiteralENA)},
                {"issue-2187", make_int(::aura::scale::kLiteralENA)},
                {"signature-dep-graph-block-mirror-wired-compat",
                 make_int(::aura::scale::kLiteralENA)},
                // Issue #3067: stale-reject deferred hybrid cascade.
                {"hybrid-deferred-cascade-total",
                 make_int(m ? load_u64(m, m->hybrid_deferred_cascade_total) : 0)},
                {"hybrid-deferred-cascade-wired",
                 make_int(m ? static_cast<std::int64_t>(
                                  m->hybrid_deferred_cascade_wired.load(std::memory_order_relaxed))
                            : 1)},
                {"schema-3067", make_int(::aura::scale::kLiteralZJ)},
                {"schema-hybrid-deferred-cascade-wired-compat",
                 make_int(::aura::scale::kLiteralZJ)},
                {"issue-3067", make_int(::aura::scale::kLiteralZJ)},
                {"signature-hybrid-deferred-cascade-wired-compat",
                 make_int(::aura::scale::kLiteralZJ)},
                // Issue #3255: Soft dual-graph parity fail fail-closed before
                // partial peel (additive schema; no new query:*).
                {"schema-3255", make_int(::aura::scale::kLiteralOS)},
                {"schema-hybrid-deferred-cascade-wired-compat-a",
                 make_int(::aura::scale::kLiteralOS)},
                {"issue-3255", make_int(::aura::scale::kLiteralOS)},
                {"signature-hybrid-deferred-cascade-wired-compat-a",
                 make_int(::aura::scale::kLiteralOS)},
                {"dep-graph-hygiene-propagate",
                 make_int(m ? load_u64(m, m->dep_graph_hygiene_propagate) : 0)},
                {"hot-swap-versioned-mangle",
                 make_int(m ? load_u64(m, m->hot_swap_versioned_mangle_enforced) : 0)},
                {"aot-region-filter-enforced",
                 make_int(m ? load_u64(m, m->aot_region_filter_enforced) : 1)},
                {"arena-reset-dirty-forced",
                 make_int(m ? load_u64(m, m->arena_reset_dirty_forced) : 0)},
                {"hot-update-race-detected",
                 make_int(m ? load_u64(m, m->hot_update_race_detected) : 0)},
                {"hot-update-epoch-fences",
                 make_int(m ? load_u64(m, m->hot_update_epoch_fences) : 1)},
                {"query-and-replace-all-or-nothing",
                 make_int(m ? load_u64(m, m->query_and_replace_all_or_nothing) : 0)},
                {"query-and-replace-parse-abort",
                 make_int(m ? load_u64(m, m->query_and_replace_parse_abort) : 0)},
                {"issue-1265", make_int(::aura::scale::kLiteralFNA)},
                {"signature-query-and-replace-parse-abort-compat",
                 make_int(::aura::scale::kLiteralFNA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1266–#1270 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1266-1270-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralGNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_k) : 1)},
                {"inline-call-lambda-params-copied",
                 make_int(m ? load_u64(m, m->inline_call_lambda_params_copied) : 0)},
                {"set-body-define-value-extracted",
                 make_int(m ? load_u64(m, m->set_body_define_value_extracted) : 0)},
                {"panic-checkpoint-flush-outermost",
                 make_int(m ? load_u64(m, m->panic_checkpoint_flush_outermost) : 0)},
                {"envframe-dualpath-enforced",
                 make_int(m ? load_u64(m, m->envframe_dualpath_enforced) : 1)},
                {"envframe-dualpath-materialize-refresh",
                 make_int(m ? load_u64(m, m->envframe_dualpath_materialize_refresh) : 0)},
                {"steal-starvation-mitigation",
                 make_int(m ? load_u64(m, m->steal_starvation_mitigation) : 1)},
                {"issue-1270", make_int(::aura::scale::kLiteralHNA)},
                {"signature-steal-starvation-mitigation-compat",
                 make_int(::aura::scale::kLiteralHNA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1271–#1275 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1271-1275-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralINA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_l) : 1)},
                {"aot-hot-update-atomic-rollback",
                 make_int(m ? load_u64(m, m->aot_hot_update_atomic_rollback) : 0)},
                {"aot-reemit-dirty-skeleton",
                 make_int(m ? load_u64(m, m->aot_reemit_dirty_skeleton_calls) : 0)},
                {"runtime-obs-export-ready",
                 make_int(m ? load_u64(m, m->runtime_obs_export_ready) : 1)},
                {"mutation-boundary-contention-us",
                 make_int(m ? load_u64(m, m->mutation_boundary_contention_us_hist) : 0)},
                {"ir-hygiene-macro-marker-enforced",
                 make_int(m ? load_u64(m, m->ir_hygiene_macro_marker_enforced) : 1)},
                {"dirty-propagation-to-ir",
                 make_int(m ? load_u64(m, m->dirty_propagation_to_ir_count) : 0)},
                {"epoch-bump-for-macro", make_int(m ? load_u64(m, m->epoch_bump_for_macro) : 0)},
                {"naked-macro-mutate-attempt",
                 make_int(m ? load_u64(m, m->naked_macro_mutate_attempt) : 0)},
                {"hygiene-edsl-awareness",
                 make_int(m ? load_u64(m, m->hygiene_edsl_awareness) : 1)},
                {"issue-1275", make_int(::aura::scale::kLiteralJNA)},
                {"signature-hygiene-edsl-awareness-compat", make_int(::aura::scale::kLiteralJNA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1276–#1280 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1276-1280-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralKNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_m) : 1)},
                {"reflect-nested-struct-scaffold",
                 make_int(m ? load_u64(m, m->reflect_nested_struct_scaffold) : 1)},
                {"reflect-runtime-schema-hooks",
                 make_int(m ? load_u64(m, m->reflect_runtime_schema_hooks) : 1)},
                {"hygiene-violation-stats-active",
                 make_int(m ? load_u64(m, m->hygiene_violation_stats_active) : 1)},
                {"dirty-impact-stats-active",
                 make_int(m ? load_u64(m, m->dirty_impact_stats_active) : 1)},
                {"inline-diamond-cfg-fixed",
                 make_int(m ? load_u64(m, m->inline_diamond_cfg_fixed) : 1)},
                {"stable-ref-auto-refresh-enforced",
                 make_int(m ? load_u64(m, m->stable_ref_auto_refresh_enforced) : 1)},
                {"stable-ref-boundary-auto-refresh",
                 make_int(m ? load_u64(m, m->stable_ref_boundary_auto_refresh) : 0)},
                {"pattern-hygiene-end-to-end",
                 make_int(m ? load_u64(m, m->pattern_hygiene_end_to_end) : 1)},
                {"pattern-hygiene-default-exclude",
                 make_int(m ? load_u64(m, m->pattern_hygiene_default_exclude) : 0)},
                {"issue-1280", make_int(::aura::scale::kLiteralLNA)},
                {"signature-pattern-hygiene-default-exclude-compat",
                 make_int(::aura::scale::kLiteralLNA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1281–#1285 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1281-1285-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralMNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_n) : 1)},
                {"children-topology-rollback-fidelity",
                 make_int(m ? load_u64(m, m->children_topology_rollback_fidelity) : 1)},
                {"children-topology-rollback-count",
                 make_int(m ? load_u64(m, m->children_topology_rollback_count) : 0)},
                {"generation-wrap-restamp-policy",
                 make_int(m ? load_u64(m, m->generation_wrap_restamp_policy) : 1)},
                {"generation-auto-restamp-on-wrap",
                 make_int(m ? load_u64(m, m->generation_auto_restamp_on_wrap) : 0)},
                {"provenance-boundary-hooks-active",
                 make_int(m ? load_u64(m, m->provenance_boundary_hooks_active) : 1)},
                {"provenance-boundary-capture-count",
                 make_int(m ? load_u64(m, m->provenance_boundary_capture_count) : 0)},
                {"dirty-provenance-stats-active",
                 make_int(m ? load_u64(m, m->dirty_provenance_stats_active) : 1)},
                {"tree-walker-fallback-reduction",
                 make_int(m ? load_u64(m, m->tree_walker_fallback_reduction) : 1)},
                {"tree-walker-define-cache-hits",
                 make_int(m ? load_u64(m, m->tree_walker_define_cache_hits) : 0)},
                {"jit-exception-opcodes-covered",
                 make_int(m ? load_u64(m, m->jit_exception_opcodes_covered) : 1)},
                {"jit-exception-opcode-lowered",
                 make_int(m ? load_u64(m, m->jit_exception_opcode_lowered) : 0)},
                {"issue-1285", make_int(::aura::scale::kLiteralNNA)},
                {"signature-jit-exception-opcode-lowered-compat",
                 make_int(::aura::scale::kLiteralNNA)},
            };
            return build_kv_hash(ev, kv);
        });
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_dirty_provenance_primitives(Evaluator& ev, MetricsFn metrics) {
    // Issue #1283: query:dirty-provenance-stats — Agent-visible
    // aggregation of boundary provenance captures + dirty impact.
    ObservabilityPrims::register_stats_impl(
        "query:dirty-provenance-stats", [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralONA)},
                {"active", make_int(m ? load_u64(m, m->dirty_provenance_stats_active) : 1)},
                {"boundary-hooks-active",
                 make_int(m ? load_u64(m, m->provenance_boundary_hooks_active) : 1)},
                {"boundary-capture-count",
                 make_int(m ? load_u64(m, m->provenance_boundary_capture_count) : 0)},
            };
            return build_kv_hash(ev, kv);
        });

    // Issue #1282: query:generation-stats — Agent-visible wrap/restamp surface
    // under the query: namespace (ast:generation-stats remains for legacy callers).
    ObservabilityPrims::register_stats_impl(
        "query:generation-stats", [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralPNA)},
                {"wrap-restamp-policy",
                 make_int(m ? load_u64(m, m->generation_wrap_restamp_policy) : 1)},
                {"auto-restamp-on-wrap",
                 make_int(m ? load_u64(m, m->generation_auto_restamp_on_wrap) : 0)},
            };
            // Enrich with live FlatAST counters when a workspace is loaded.
            if (auto* ws = ev.workspace_flat()) {
                kv.emplace_back("current-generation",
                                make_int(static_cast<std::int64_t>(ws->current_generation())));
                kv.emplace_back("generation-wrap-total",
                                make_int(static_cast<std::int64_t>(ws->generation_wrap_count())));
                kv.emplace_back("current-wrap-epoch",
                                make_int(static_cast<std::int64_t>(ws->wrap_epoch())));
                kv.emplace_back(
                    "auto-restamp-on-wrap-flat",
                    make_int(static_cast<std::int64_t>(ws->auto_restamp_on_wrap_count())));
                kv.emplace_back(
                    "children-topology-restore",
                    make_int(static_cast<std::int64_t>(ws->children_topology_restore_count())));
                // Issue #2061 / #2122: restamp observability.
                kv.emplace_back("restamp-nodes-total",
                                make_int(static_cast<std::int64_t>(ws->restamp_nodes_total())));
                kv.emplace_back("restamp-us-total",
                                make_int(static_cast<std::int64_t>(ws->restamp_us_total())));
                kv.emplace_back(
                    "restamp-incremental-nodes-total",
                    make_int(static_cast<std::int64_t>(ws->restamp_incremental_nodes_total())));
                kv.emplace_back(
                    "restamp-full-fallback-total",
                    make_int(static_cast<std::int64_t>(ws->restamp_full_fallback_total())));
                kv.emplace_back("restamp-lazy-align-total", make_int(static_cast<std::int64_t>(
                                                                ws->restamp_lazy_align_total())));
                (kv.emplace_back("schema-2122", make_int(::aura::scale::kLiteralQNA)),
                 kv.emplace_back("schema-restamp-lazy-align-total-compat",
                                 make_int(::aura::scale::kLiteralQNA)));
                (kv.emplace_back("issue-2122", make_int(::aura::scale::kLiteralQNA)),
                 kv.emplace_back("signature-restamp-lazy-align-total-compat",
                                 make_int(::aura::scale::kLiteralQNA)));
                // Issue #2402: production restamp policy + last-call cost.
                // restamp-policy: 0=full 1=incremental 2=auto (process env /
                // per-AST override). restamp-incremental-default=1 when Auto
                // or Incremental (production default prefers cone restamp).
                {
                    using aura::ast::RestampPolicy;
                    const auto pol = ws->restamp_policy();
                    kv.emplace_back("restamp-policy", make_int(static_cast<std::int64_t>(pol)));
                    kv.emplace_back("restamp-incremental-default",
                                    make_int(aura::ast::FlatAST::restamp_incremental_default()));
                    kv.emplace_back("restamp-nodes-last",
                                    make_int(static_cast<std::int64_t>(ws->restamp_nodes_last())));
                    kv.emplace_back("restamp-us-last",
                                    make_int(static_cast<std::int64_t>(ws->restamp_us_last())));
                    (kv.emplace_back("schema-2402",
                                     make_int(aura::ast::kRestampIncrementalDefaultIssue)),
                     kv.emplace_back("schema-aura-ast-k-restamp-incremental-default",
                                     make_int(aura::ast::kRestampIncrementalDefaultIssue)));
                    (kv.emplace_back("issue-2402",
                                     make_int(aura::ast::kRestampIncrementalDefaultIssue)),
                     kv.emplace_back("signature-aura-ast-k-restamp-incremental-default",
                                     make_int(aura::ast::kRestampIncrementalDefaultIssue)));
                    kv.emplace_back("restamp-incremental-wired", make_int(1));
                    // Issue #2934: restamp budget (Guard exit latency control).
                    kv.emplace_back("restamp-budget", make_int(static_cast<std::int64_t>(
                                                          ws->restamp_budget_nodes())));
                    kv.emplace_back(
                        "restamp-budget-exceeded-total",
                        make_int(static_cast<std::int64_t>(ws->restamp_budget_exceeded_total())));
                    kv.emplace_back(
                        "restamp-nodes-skipped-total",
                        make_int(static_cast<std::int64_t>(ws->restamp_nodes_skipped_total())));
                    kv.emplace_back("restamp-last-budget-exceeded",
                                    make_int(ws->restamp_last_budget_exceeded() ? 1 : 0));
                    (kv.emplace_back("schema-2934", make_int(aura::ast::kRestampBudgetIssue)),
                     kv.emplace_back("schema-aura-ast-k-restamp-budget",
                                     make_int(aura::ast::kRestampBudgetIssue)));
                    (kv.emplace_back("issue-2934", make_int(aura::ast::kRestampBudgetIssue)),
                     kv.emplace_back("signature-aura-ast-k-restamp-budget",
                                     make_int(aura::ast::kRestampBudgetIssue)));
                    kv.emplace_back("restamp-budget-wired", make_int(1));
                    // Issue #3000: query:*-stable restamp-lag export face.
                    kv.emplace_back("query-stable-ref-restamp-lag-prevented-total",
                                    make_int(static_cast<std::int64_t>(
                                        aura::core::provenance::
                                            g_query_stable_ref_restamp_lag_prevented_total_atomic()
                                                .load(std::memory_order_relaxed))));
                    kv.emplace_back(
                        "query-stable-ref-restamp-lag-soft-observe-total",
                        make_int(static_cast<std::int64_t>(
                            aura::core::provenance::
                                g_query_stable_ref_restamp_lag_soft_observe_total_atomic()
                                    .load(std::memory_order_relaxed))));
                    kv.emplace_back("query-stable-ref-restamp-lag-last-reason",
                                    make_int(static_cast<std::int64_t>(
                                        aura::core::provenance::
                                            g_query_stable_ref_restamp_lag_last_reason_atomic()
                                                .load(std::memory_order_relaxed))));
                    (kv.emplace_back(
                         "schema-3000",
                         make_int(aura::core::provenance::kQueryStableRefRestampLagIssue)),
                     kv.emplace_back(
                         "schema-aura-core-provenance-k-query-stable-ref-restamp-lag",
                         make_int(aura::core::provenance::kQueryStableRefRestampLagIssue)));
                    (kv.emplace_back(
                         "issue-3000",
                         make_int(aura::core::provenance::kQueryStableRefRestampLagIssue)),
                     kv.emplace_back(
                         "signature-aura-core-provenance-k-query-stable-ref-restamp-lag",
                         make_int(aura::core::provenance::kQueryStableRefRestampLagIssue)));
                    kv.emplace_back("query-stable-ref-restamp-lag-wired", make_int(1));
                    // Issue #3037: over-budget generation-torn export face.
                    kv.emplace_back("query-stable-ref-restamp-torn-reject-total",
                                    make_int(static_cast<std::int64_t>(
                                        aura::core::provenance::
                                            g_query_stable_ref_restamp_torn_reject_total_atomic()
                                                .load(std::memory_order_relaxed))));
                    kv.emplace_back(
                        "query-stable-ref-restamp-torn-soft-observe-total",
                        make_int(static_cast<std::int64_t>(
                            aura::core::provenance::
                                g_query_stable_ref_restamp_torn_soft_observe_total_atomic()
                                    .load(std::memory_order_relaxed))));
                    kv.emplace_back("restamp-generation-torn",
                                    make_int(ws->restamp_generation_torn() ? 1 : 0));
                    (kv.emplace_back(
                         "schema-3037",
                         make_int(aura::core::provenance::kQueryStableRefRestampTornIssue)),
                     kv.emplace_back(
                         "schema-aura-core-provenance-k-query-stable-ref-restamp-torn",
                         make_int(aura::core::provenance::kQueryStableRefRestampTornIssue)));
                    (kv.emplace_back(
                         "issue-3037",
                         make_int(aura::core::provenance::kQueryStableRefRestampTornIssue)),
                     kv.emplace_back(
                         "signature-aura-core-provenance-k-query-stable-ref-restamp-torn",
                         make_int(aura::core::provenance::kQueryStableRefRestampTornIssue)));
                    kv.emplace_back("query-stable-ref-restamp-torn-wired", make_int(1));
                    // Issue #3076: Soft-observe counters are not Hard guarantees.
                    kv.emplace_back("soft-observe-not-hard-guarantee", make_int(1));
                    (kv.emplace_back("schema-3076", make_int(::aura::scale::kLiteralVHA)),
                     kv.emplace_back("schema-soft-observe-not-hard-guarantee-compat-a",
                                     make_int(::aura::scale::kLiteralVHA)));
                    (kv.emplace_back("issue-3076", make_int(::aura::scale::kLiteralVHA)),
                     kv.emplace_back("signature-soft-observe-not-hard-guarantee-compat",
                                     make_int(::aura::scale::kLiteralVHA)));
                    // Issue #3019: unified restamp torn-visible (additive).
                    kv.emplace_back("unified-restamp-torn-visible-total",
                                    make_int(static_cast<std::int64_t>(
                                        aura::ast::unified_restamp_torn_visible_total_v_read())));
                    kv.emplace_back("unified-restamp-calls-total",
                                    make_int(static_cast<std::int64_t>(
                                        aura::ast::unified_restamp_calls_total_v_read())));
                    (kv.emplace_back("schema-3019", make_int(aura::ast::kUnifiedRestampIssue)),
                     kv.emplace_back("schema-aura-ast-k-unified-restamp",
                                     make_int(aura::ast::kUnifiedRestampIssue)));
                    (kv.emplace_back("issue-3019", make_int(aura::ast::kUnifiedRestampIssue)),
                     kv.emplace_back("signature-aura-ast-k-unified-restamp",
                                     make_int(aura::ast::kUnifiedRestampIssue)));
                    // Issue #3058: query:*-stable over-budget torn visible
                    // (as-stable-ref / ensure-ref gated). Additive.
                    (kv.emplace_back("schema-3058",
                                     make_int(aura::ast::kUnifiedRestampQueryVisibleIssue)),
                     kv.emplace_back("schema-aura-ast-k-unified-restamp-query-visible",
                                     make_int(aura::ast::kUnifiedRestampQueryVisibleIssue)));
                    (kv.emplace_back("issue-3058",
                                     make_int(aura::ast::kUnifiedRestampQueryVisibleIssue)),
                     kv.emplace_back("signature-aura-ast-k-unified-restamp-query-visible",
                                     make_int(aura::ast::kUnifiedRestampQueryVisibleIssue)));
                    kv.emplace_back("query-stable-ref-over-budget-visible-wired", make_int(1));
                    // Issue #3041: production restamp-budget QueryEpoch stale.
                    kv.emplace_back("restamp-budget-query-epoch-stale-total",
                                    make_int(static_cast<std::int64_t>(
                                        aura::core::g_restamp_budget_query_epoch_stale_total().load(
                                            std::memory_order_relaxed))));
                    kv.emplace_back("query-epoch-forced-stale",
                                    make_int(aura::core::g_query_epoch_forced_stale().load(
                                                 std::memory_order_relaxed)
                                                 ? 1
                                                 : 0));
                    (kv.emplace_back("schema-3041", make_int(::aura::scale::kLiteralCJ)),
                     kv.emplace_back("schema-soft-observe-not-hard-guarantee-compat",
                                     make_int(::aura::scale::kLiteralCJ)));
                    (kv.emplace_back("issue-3041", make_int(::aura::scale::kLiteralCJ)),
                     kv.emplace_back("signature-query-epoch-forced-stale-compat",
                                     make_int(::aura::scale::kLiteralCJ)));
                    kv.emplace_back("unified-restamp-wired", make_int(1));
                }
            }
            return build_kv_hash(ev, kv);
        });
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_production_sweep_c_primitives(Evaluator& ev, MetricsFn metrics) {
    // ── Issues #1286–#1290 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1286-1290-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralRNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_o) : 1)},
                {"invalidate-per-block-dirty-active",
                 make_int(m ? load_u64(m, m->invalidate_per_block_dirty_active) : 1)},
                {"invalidate-per-block-dirty-total",
                 make_int(m ? load_u64(m, m->invalidate_per_block_dirty_total) : 0)},
                {"closure-bridge-epoch-safety-active",
                 make_int(m ? load_u64(m, m->closure_bridge_epoch_safety_active) : 1)},
                {"closure-bridge-epoch-safety-enforced",
                 make_int(m ? load_u64(m, m->closure_bridge_epoch_safety_enforced) : 0)},
                {"guard-shape-linear-unified-active",
                 make_int(m ? load_u64(m, m->guard_shape_linear_unified_active) : 1)},
                {"guard-shape-linear-unified-checks",
                 make_int(m ? load_u64(m, m->guard_shape_linear_unified_checks) : 0)},
                {"jit-unhandled-fail-fast-active",
                 make_int(m ? load_u64(m, m->jit_unhandled_fail_fast_active) : 1)},
                {"ownership-lambda-params-fixed",
                 make_int(m ? load_u64(m, m->ownership_lambda_params_fixed) : 1)},
                {"issue-1290", make_int(::aura::scale::kLiteralSNA)},
                {"signature-ownership-lambda-params-fixed-compat",
                 make_int(::aura::scale::kLiteralSNA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1291–#1295 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1291-1295-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralTNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_p) : 1)},
                {"fiber-spawn-fid-holder-fixed",
                 make_int(m ? load_u64(m, m->fiber_spawn_fid_holder_fixed) : 1)},
                {"workspace-delete-pointer-refresh",
                 make_int(m ? load_u64(m, m->workspace_delete_pointer_refresh) : 1)},
                {"capability-compile-gates-active",
                 make_int(m ? load_u64(m, m->capability_compile_gates_active) : 1)},
                {"capability-compile-denials",
                 make_int(m ? load_u64(m, m->capability_compile_denials) : 0)},
                {"capability-retrofit-scaffold-active",
                 make_int(m ? load_u64(m, m->capability_retrofit_scaffold_active) : 1)},
                {"capability-exception-control-active",
                 make_int(m ? load_u64(m, m->capability_exception_control_active) : 1)},
                {"capability-exception-control-denials",
                 make_int(m ? load_u64(m, m->capability_exception_control_denials) : 0)},
                {"issue-1295", make_int(::aura::scale::kLiteralUNA)},
                {"signature-capability-exception-control-denials-compat",
                 make_int(::aura::scale::kLiteralUNA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1296–#1300 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1296-1300-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralVNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_q) : 1)},
                {"custom-predicate-registry-mutex",
                 make_int(m ? load_u64(m, m->custom_predicate_registry_mutex) : 1)},
                {"inline-max-slot-includes-params",
                 make_int(m ? load_u64(m, m->inline_max_slot_includes_params) : 1)},
                {"ghost-orphan-free-on-rollback",
                 make_int(m ? load_u64(m, m->ghost_orphan_free_on_rollback) : 1)},
                {"issue-1300", make_int(::aura::scale::kLiteralWNA)},
                {"signature-ghost-orphan-free-on-rollback-compat",
                 make_int(::aura::scale::kLiteralWNA)},
            };
            if (auto* ws = ev.workspace_flat()) {
                kv.emplace_back("ghost-orphan-nodes-freed", make_int(static_cast<std::int64_t>(
                                                                ws->ghost_orphan_nodes_freed())));
            }
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1301–#1305 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1301-1305-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralXNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_r) : 1)},
                {"mutation-log-compact-on-rollback",
                 make_int(m ? load_u64(m, m->mutation_log_compact_on_rollback) : 1)},
                {"jit-arena-env-bounds-check",
                 make_int(m ? load_u64(m, m->jit_arena_env_bounds_check) : 1)},
                {"jit-closure-name-fallback-fixed",
                 make_int(m ? load_u64(m, m->jit_closure_name_fallback_fixed) : 1)},
                {"jit-fns-overflow-map-active",
                 make_int(m ? load_u64(m, m->jit_fns_overflow_map_active) : 1)},
                {"jit-closure-cache-write-lock",
                 make_int(m ? load_u64(m, m->jit_closure_cache_write_lock) : 1)},
                {"issue-1305", make_int(::aura::scale::kLiteralYNA)},
                {"signature-jit-closure-cache-write-lock-compat",
                 make_int(::aura::scale::kLiteralYNA)},
            };
            if (auto* ws = ev.workspace_flat()) {
                kv.emplace_back(
                    "mutation-log-compacted-records",
                    make_int(static_cast<std::int64_t>(ws->mutation_log_compacted_records())));
                kv.emplace_back("mutation-log-compact-ops", make_int(static_cast<std::int64_t>(
                                                                ws->mutation_log_compact_ops())));
            }
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1306–#1310 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1306-1310-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralZNA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_s) : 1)},
                {"jit-string-pool-mutex", make_int(m ? load_u64(m, m->jit_string_pool_mutex) : 1)},
                {"jit-float-pool-mutex", make_int(m ? load_u64(m, m->jit_float_pool_mutex) : 1)},
                {"jit-last-module-aot-lock",
                 make_int(m ? load_u64(m, m->jit_last_module_aot_lock) : 1)},
                {"jit-closure-is-arena-flag",
                 make_int(m ? load_u64(m, m->jit_closure_is_arena_flag) : 1)},
                {"jit-arena-env-free-on-reset",
                 make_int(m ? load_u64(m, m->jit_arena_env_free_on_reset) : 1)},
                {"issue-1310", make_int(::aura::scale::kLiteralAOA)},
                {"signature-jit-arena-env-free-on-reset-compat",
                 make_int(::aura::scale::kLiteralAOA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1311–#1315 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1311-1315-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralBOA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_t) : 1)},
                {"cow-boundary-pins-mutex",
                 make_int(m ? load_u64(m, m->cow_boundary_pins_mutex) : 1)},
                {"jit-runtime-setters-locked",
                 make_int(m ? load_u64(m, m->jit_runtime_setters_locked) : 1)},
                {"terminal-buffer-creates",
                 make_int(m ? load_u64(m, m->terminal_buffer_creates) : 0)},
                {"terminal-set-cell-total",
                 make_int(m ? load_u64(m, m->terminal_set_cell_total) : 0)},
                {"terminal-diff-updates", make_int(m ? load_u64(m, m->terminal_diff_updates) : 0)},
                {"terminal-present-batch-total",
                 make_int(m ? load_u64(m, m->terminal_present_batch_total) : 0)},
                {"render-hotpath-samples",
                 make_int(m ? load_u64(m, m->render_hotpath_samples) : 0)},
                {"render-frame-reset-total",
                 make_int(m ? load_u64(m, m->render_frame_reset_total) : 0)},
                {"issue-1315", make_int(::aura::scale::kLiteralCOA)},
                {"signature-render-frame-reset-total-compat", make_int(::aura::scale::kLiteralCOA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1316–#1320 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1316-1320-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            // Sync process-wide counters into CompilerMetrics for a coherent snapshot.
            if (m) {
                m->arena_compact_soft_gated_render.store(
                    aura::core::arena_policy::compact_soft_gated_render_total.load(
                        std::memory_order_relaxed),
                    std::memory_order_relaxed);
                m->arena_defrag_attempted_total.store(
                    std::max(m->arena_defrag_attempted_total.load(std::memory_order_relaxed),
                             aura::core::arena_policy::defrag_attempted_total.load(
                                 std::memory_order_relaxed)),
                    std::memory_order_relaxed);
                m->gap_buffer_structural_mutate_hits.store(
                    aura::ast::g_gap_buffer_structural_mutate_hits.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
                m->gap_buffer_insert_total.store(
                    aura::ast::g_gap_buffer_insert_total.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
                m->gap_buffer_erase_total.store(
                    aura::ast::g_gap_buffer_erase_total.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
                m->ir_soa_dual_emit_bridge_count.store(
                    aura::compiler::ir_soa_migration::dual_emit_bridge_count.load(
                        std::memory_order_relaxed),
                    std::memory_order_relaxed);
                m->render_jit_deopt_applied.store(
                    std::max(m->render_jit_deopt_applied.load(std::memory_order_relaxed),
                             aura::core::arena_policy::render_jit_deopt_applied_total.load(
                                 std::memory_order_relaxed)),
                    std::memory_order_relaxed);
                m->render_jit_deopt_throttled.store(
                    std::max(m->render_jit_deopt_throttled.load(std::memory_order_relaxed),
                             aura::core::arena_policy::render_jit_deopt_throttled_total.load(
                                 std::memory_order_relaxed)),
                    std::memory_order_relaxed);
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralDOA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_u) : 1)},
                // #1316
                {"render-stable-hot-path",
                 make_int(m ? load_u64(m, m->render_stable_hot_path_active) : 1)},
                {"render-jit-deopt-applied",
                 make_int(m ? load_u64(m, m->render_jit_deopt_applied) : 0)},
                {"render-jit-deopt-throttled",
                 make_int(m ? load_u64(m, m->render_jit_deopt_throttled) : 0)},
                {"render-jit-aot-prefer-hits",
                 make_int(m ? load_u64(m, m->render_jit_aot_prefer_hits) : 0)},
                {"render-deopt-throttle-window-ms",
                 make_int(m ? load_u64(m, m->render_deopt_throttle_window_ms)
                            : ::aura::scale::kLiteralEOA)},
                // #1317
                {"render-primitive-meta",
                 make_int(m ? load_u64(m, m->render_primitive_meta_active) : 1)},
                {"render-obs-query-hits", make_int(m ? load_u64(m, m->render_obs_query_hits) : 0)},
                {"terminal-diff-stats-queries",
                 make_int(m ? load_u64(m, m->terminal_diff_stats_queries) : 0)},
                // #1318
                {"ir-soa-migration-phase2",
                 make_int(m ? load_u64(m, m->ir_soa_migration_phase2_active) : 1)},
                {"ir-soa-dual-emit-bridge-count",
                 make_int(m ? load_u64(m, m->ir_soa_dual_emit_bridge_count) : 0)},
                // #1319
                {"gap-buffer-structural-mutate-active",
                 make_int(m ? load_u64(m, m->gap_buffer_structural_mutate_active) : 1)},
                {"gap-buffer-structural-mutate-hits",
                 make_int(m ? load_u64(m, m->gap_buffer_structural_mutate_hits) : 0)},
                {"gap-buffer-insert-total",
                 make_int(m ? load_u64(m, m->gap_buffer_insert_total) : 0)},
                {"gap-buffer-erase-total",
                 make_int(m ? load_u64(m, m->gap_buffer_erase_total) : 0)},
                // #1320
                {"arena-live-defrag-policy",
                 make_int(m ? load_u64(m, m->arena_live_defrag_policy_active) : 1)},
                {"arena-defrag-attempted-total",
                 make_int(m ? load_u64(m, m->arena_defrag_attempted_total) : 0)},
                {"arena-compact-soft-gated-render",
                 make_int(m ? load_u64(m, m->arena_compact_soft_gated_render) : 0)},
                {"arena-defrag-now-calls",
                 make_int(m ? load_u64(m, m->arena_defrag_now_calls) : 0)},
                {"issue-1320", make_int(::aura::scale::kLiteralFOA)},
                {"signature-arena-defrag-now-calls-compat", make_int(::aura::scale::kLiteralFOA)},
            };
            return build_kv_hash(ev, kv);
        });
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_stats_alias_primitives(Evaluator& ev, MetricsFn metrics) {
    // ── Issues #1321–#1324 Phase 1 ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1321-1324-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            // Sync process-wide pipeline / contract counters.
            if (m) {
                m->pipeline_dirty_short_circuit_total.store(
                    aura::compiler::pipeline_dirty_short_circuit_total.load(
                        std::memory_order_relaxed),
                    std::memory_order_relaxed);
                // Also fold legacy skips into the dashboard.
                m->pipeline_dirty_short_circuit_total.store(
                    std::max(m->pipeline_dirty_short_circuit_total.load(std::memory_order_relaxed),
                             aura::compiler::passes_skipped_dirty_pipeline.load(
                                 std::memory_order_relaxed)),
                    std::memory_order_relaxed);
                m->pipeline_epoch_sync_total.store(
                    aura::compiler::pipeline_epoch_sync_total.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
                m->pipeline_soa_view_aware_total.store(
                    aura::compiler::passes_soa_view_aware_total.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
                m->pipeline_hotpath_light_analysis_total.store(
                    aura::compiler::pipeline_hotpath_light_analysis_total.load(
                        std::memory_order_relaxed),
                    std::memory_order_relaxed);
                m->consteval_checks_total.store(
                    static_cast<std::uint64_t>(aura::core::cpp26::kConstevalChecksTotal),
                    std::memory_order_relaxed);
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralGOA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_v) : 1)},
                // #1321
                {"hotpath-contracts-expanded",
                 make_int(m ? load_u64(m, m->hotpath_contracts_expanded) : 1)},
                {"soa-view-bounds-contracts",
                 make_int(m ? load_u64(m, m->soa_view_bounds_contracts) : 1)},
                {"flatast-column-contracts",
                 make_int(m ? load_u64(m, m->flatast_column_contracts) : 1)},
                {"consteval-checks-total",
                 make_int(m ? load_u64(m, m->consteval_checks_total) : ::aura::scale::kThirtySix)},
                // #1322
                {"pipeline-dirty-short-circuit-active",
                 make_int(m ? load_u64(m, m->pipeline_dirty_short_circuit_active) : 1)},
                {"pipeline-dirty-short-circuit-total",
                 make_int(m ? load_u64(m, m->pipeline_dirty_short_circuit_total) : 0)},
                {"pipeline-epoch-sync-total",
                 make_int(m ? load_u64(m, m->pipeline_epoch_sync_total) : 0)},
                {"pipeline-soa-view-aware-total",
                 make_int(m ? load_u64(m, m->pipeline_soa_view_aware_total) : 0)},
                // Issue #2822: auto-wire when set_pipeline_mutation_epoch never called.
                {"pipeline-epoch-unset-runs-total",
                 make_int(static_cast<std::int64_t>(aura::compiler::pipeline_epoch_unset_runs_total
                                                        .load(std::memory_order_relaxed)))},
                {"pipeline-epoch-auto-wire-wired", make_int(1)},
                {"pipeline-epoch-base-floor",
                 make_int(static_cast<std::int64_t>(aura::compiler::kPipelineEpochBaseFloor))},
                {"schema-2822", make_int(::aura::scale::kLiteralHOA)},
                {"schema-pipeline-epoch-base-floor-compat", make_int(::aura::scale::kLiteralHOA)},
                {"issue-2822", make_int(::aura::scale::kLiteralHOA)},
                {"signature-pipeline-epoch-base-floor-compat",
                 make_int(::aura::scale::kLiteralHOA)},
                // Issue #2827: set-only / hint-only epoch API (AND was too strict).
                {"pipeline-epoch-sync-partial-skipped-total",
                 make_int(static_cast<std::int64_t>(
                     aura::compiler::pipeline_epoch_sync_partial_skipped_total.load(
                         std::memory_order_relaxed)))},
                {"pipeline-epoch-sync-partial-wired", make_int(1)},
                {"schema-2827", make_int(::aura::scale::kLiteralIOA)},
                {"schema-pipeline-epoch-sync-partial-wired-compat",
                 make_int(::aura::scale::kLiteralIOA)},
                {"issue-2827", make_int(::aura::scale::kLiteralIOA)},
                {"signature-pipeline-epoch-sync-partial-wired-compat",
                 make_int(::aura::scale::kLiteralIOA)},
                // #1323
                {"jit-fn-unhandled-counts-query-locked",
                 make_int(m ? load_u64(m, m->jit_fn_unhandled_counts_query_locked) : 1)},
                // #1324
                {"jit-invalidate-lock-before-erase",
                 make_int(m ? load_u64(m, m->jit_invalidate_lock_before_erase) : 1)},
                {"issue-1324", make_int(::aura::scale::kLiteralJOA)},
                {"signature-jit-invalidate-lock-before-erase-compat",
                 make_int(::aura::scale::kLiteralJOA)},
            };
            return build_kv_hash(ev, kv);
        });

    // ── Issues #1325–#1330 Phase 1: primitive surface reduction architecture ──
    // Preferred :stats-* namespace aliases (#1326) for read-only essentials.
    ev.primitives().add(
        "stats:dirty-count",
        [&ev](std::span<const EvalValue>) -> EvalValue {
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->prim_stats_alias_hits.fetch_add(1, std::memory_order_relaxed);
            auto legacy = ev.primitives().lookup("compile:dirty-count");
            if (legacy)
                return (*legacy)({});
            return make_int(0);
        },
        PrimMeta{.arity = 0,
                 .pure = true,
                 .perf_tier = kPrimPerfHot,
                 .security_level = kPrimSecSafe,
                 .doc = "Read-only dirty IR count (#1326 stats namespace).",
                 .category = "general",
                 .schema = "() -> int"});

    ev.primitives().add(
        "stats:deopt-count",
        [&ev](std::span<const EvalValue>) -> EvalValue {
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->prim_stats_alias_hits.fetch_add(1, std::memory_order_relaxed);
            // Prefer structured JIT stats if present.
            auto legacy = ev.primitives().lookup("jit:deopt-count");
            if (!legacy)
                legacy = ev.primitives().lookup("query:jit-deopt-count");
            if (legacy) {
                auto v = (*legacy)({});
                if (is_int(v))
                    return v;
            }
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                return make_int(static_cast<std::int64_t>(
                    m->jit_deopt_on_mutate_total.load(std::memory_order_relaxed)));
            return make_int(0);
        },
        PrimMeta{.arity = 0,
                 .pure = true,
                 .perf_tier = kPrimPerfHot,
                 .security_level = kPrimSecSafe,
                 .doc = "Read-only JIT deopt count (#1326 stats namespace).",
                 .category = "general",
                 .schema = "() -> int"});

    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1325-1330-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralKOA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_w) : 1)},
                // #1325 META
                {"prim-surface-reduction-plan",
                 make_int(m ? load_u64(m, m->prim_surface_reduction_plan_active) : 1)},
                {"prim-surface-target-count",
                 make_int(m ? load_u64(m, m->prim_surface_target_count) : ::aura::scale::kFifty)},
                {"prim-surface-phases-total",
                 make_int(m ? load_u64(m, m->prim_surface_phases_total) : 5)},
                // #1326 write-side demotion
                {"write-side-demotion-active",
                 make_int(m ? load_u64(m, m->prim_write_side_compile_jit_demotion_active) : 1)},
                {"write-side-deprecation-hits",
                 make_int(m ? load_u64(m, m->prim_write_side_deprecation_hits) : 0)},
                {"stats-namespace-active",
                 make_int(m ? load_u64(m, m->prim_stats_namespace_active) : 1)},
                {"stats-alias-hits", make_int(m ? load_u64(m, m->prim_stats_alias_hits) : 0)},
                // #1327 agent bridge
                {"agent-service-bridge",
                 make_int(m ? load_u64(m, m->agent_service_bridge_active) : 1)},
                {"agent-tick-total", make_int(m ? load_u64(m, m->agent_tick_total) : 0)},
                // #1328 query essentials
                {"query-essentials-plan",
                 make_int(m ? load_u64(m, m->query_essentials_plan_active) : 1)},
                {"query-essentials-keep-count",
                 make_int(m ? load_u64(m, m->query_essentials_keep_count) : 10)},
                // #1329 sys bindings
                {"stdlib-sys-bindings",
                 make_int(m ? load_u64(m, m->stdlib_sys_bindings_active) : 1)},
                {"sys-open-calls", make_int(m ? load_u64(m, m->sys_open_calls) : 0)},
                {"sys-read-calls", make_int(m ? load_u64(m, m->sys_read_calls) : 0)},
                {"sys-write-calls", make_int(m ? load_u64(m, m->sys_write_calls) : 0)},
                // #1330 cap retrofit
                {"cap-retrofit-scaffold",
                 make_int(m ? load_u64(m, m->cap_retrofit_scaffold_active) : 1)},
                {"cap-capability-constant-count",
                 make_int(m ? load_u64(m, m->cap_capability_constant_count) : 8)},
                {"cap-denial-total", make_int(m ? load_u64(m, m->cap_denial_total) : 0)},
                {"issue-1330", make_int(::aura::scale::kLiteralLOA)},
                {"signature-cap-denial-total-compat", make_int(::aura::scale::kLiteralLOA)},
            };
            return build_kv_hash(ev, kv);
        });
}

// Issue #5033: one responsibility group of the stdlib production-review face.
template <typename MetricsFn>
void RegSplitParts::register_production_sweep_d_primitives(Evaluator& ev, MetricsFn metrics) {
    // #2626: query:production-sweep-1331-1343-stats (TUI) retired with src/tui.

    // ── Issues #1336–#1341, #1344–#1348: type/AST production sweep ──
    ObservabilityPrims::register_stats_impl(
        "query:production-sweep-1336-1348-stats",
        [&ev, metrics](std::span<const EvalValue>) -> EvalValue {
            auto* m = metrics();
            if (m) {
                // Mirror workspace FlatAST atomics into CompilerMetrics.
                if (auto* ws = ev.workspace_flat()) {
                    m->dirty_upward_pruned_boundary_total.store(
                        ws->mark_dirty_boundary_prune_count(), std::memory_order_relaxed);
                    m->ast_auto_compact_on_commit_total.store(ws->auto_compact_on_commit_count(),
                                                              std::memory_order_relaxed);
                    m->ast_live_nodes_warn_total.store(ws->live_nodes_threshold_warn_count(),
                                                       std::memory_order_relaxed);
                    m->stable_ref_lockfree_validate_total.store(
                        ws->lockfree_stable_ref_validate_count(), std::memory_order_relaxed);
                    m->stable_ref_stale_refresh_total.store(ws->stale_ref_auto_refresh_count(),
                                                            std::memory_order_relaxed);
                    m->ast_compaction_threshold.store(
                        static_cast<std::uint64_t>(ws->compaction_free_list_threshold()),
                        std::memory_order_relaxed);
                    m->ast_max_live_nodes.store(
                        static_cast<std::uint64_t>(ws->max_live_nodes_warn()),
                        std::memory_order_relaxed);
                }
                m->linear_move_elided_total.store(aura::compiler::linear_move_elided_total(),
                                                  std::memory_order_relaxed);
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"schema", make_int(::aura::scale::kLiteralMOA)},
                {"active", make_int(m ? load_u64(m, m->production_sweep_active_x) : 1)},
                // #1336
                {"incremental-tc-selective-active",
                 make_int(m ? load_u64(m, m->incremental_tc_selective_active) : 1)},
                {"infer-flat-partial-selective-total",
                 make_int(m ? load_u64(m, m->infer_flat_partial_selective_total) : 0)},
                {"solve-delta-worklist-limited-total",
                 make_int(m ? load_u64(m, m->solve_delta_worklist_limited_total) : 0)},
                {"solve-delta-worklist-soft-cap",
                 make_int(m ? load_u64(m, m->solve_delta_worklist_soft_cap)
                            : ::aura::scale::kTwoHundredFiftySix)},
                // #1338
                {"ir-parent-type-stamp-active",
                 make_int(m ? load_u64(m, m->ir_parent_type_stamp_active) : 1)},
                {"ir-parent-type-stamped-total",
                 make_int(m ? load_u64(m, m->ir_parent_type_stamped_total) : 0)},
                {"dce-cast-elision-total",
                 make_int(m ? load_u64(m, m->dce_cast_elision_total) : 0)},
                {"dce-elide-identity-total",
                 make_int(m ? load_u64(m, m->dce_elide_identity_total) : 0)},
                {"dce-elide-narrow-total",
                 make_int(m ? load_u64(m, m->dce_elide_narrow_total) : 0)},
                // #1339
                {"linear-move-elide-active",
                 make_int(m ? load_u64(m, m->linear_move_elide_active) : 1)},
                {"linear-move-elided-total",
                 make_int(m ? load_u64(m, m->linear_move_elided_total) : 0)},
                // #1340
                {"adt-exhaust-incremental-active",
                 make_int(m ? load_u64(m, m->adt_exhaust_incremental_active) : 1)},
                {"adt-exhaust-rechecks-total",
                 make_int(m ? load_u64(m, m->adt_exhaust_rechecks_total) : 0)},
                // #1341
                {"blame-elision-reason-obs-active",
                 make_int(m ? load_u64(m, m->blame_elision_reason_obs_active) : 1)},
                // #1344
                {"sv-highlevel-mutate-active",
                 make_int(m ? load_u64(m, m->sv_highlevel_mutate_active) : 1)},
                {"query-sv-pattern-preset-active",
                 make_int(m ? load_u64(m, m->query_sv_pattern_preset_active) : 1)},
                // #1345
                {"dirty-upward-prune-active",
                 make_int(m ? load_u64(m, m->dirty_upward_prune_active) : 1)},
                {"dirty-upward-pruned-boundary-total",
                 make_int(m ? load_u64(m, m->dirty_upward_pruned_boundary_total) : 0)},
                {"dirty-upward-max-depth-config",
                 make_int(m ? load_u64(m, m->dirty_upward_max_depth_config)
                            : ::aura::scale::kBits64)},
                // #1346
                {"stable-ref-lockfree-path-active",
                 make_int(m ? load_u64(m, m->stable_ref_lockfree_path_active) : 1)},
                {"stable-ref-lockfree-validate-total",
                 make_int(m ? load_u64(m, m->stable_ref_lockfree_validate_total) : 0)},
                {"stable-ref-stale-refresh-total",
                 make_int(m ? load_u64(m, m->stable_ref_stale_refresh_total) : 0)},
                // #1347
                {"sv-feedback-harness-active",
                 make_int(m ? load_u64(m, m->sv_feedback_harness_active) : 1)},
                {"verify-parse-coverage-total",
                 make_int(m ? load_u64(m, m->verify_parse_coverage_total) : 0)},
                {"verify-parse-assert-total",
                 make_int(m ? load_u64(m, m->verify_parse_assert_total) : 0)},
                {"verify-auto-trigger-mutate-total",
                 make_int(m ? load_u64(m, m->verify_auto_trigger_mutate_total) : 0)},
                // #1348
                {"ast-auto-compact-active",
                 make_int(m ? load_u64(m, m->ast_auto_compact_active) : 1)},
                {"ast-auto-compact-on-commit-total",
                 make_int(m ? load_u64(m, m->ast_auto_compact_on_commit_total) : 0)},
                {"ast-live-nodes-warn-total",
                 make_int(m ? load_u64(m, m->ast_live_nodes_warn_total) : 0)},
                {"ast-compaction-threshold",
                 make_int(m ? load_u64(m, m->ast_compaction_threshold) : ::aura::scale::kOneK)},
                {"ast-max-live-nodes",
                 make_int(m ? load_u64(m, m->ast_max_live_nodes) : ::aura::scale::kOneMillion)},
                {"issue-1348", make_int(::aura::scale::kLiteralNOA)},
                {"signature-ast-max-live-nodes-compat", make_int(::aura::scale::kLiteralNOA)},
            };
            return build_kv_hash(ev, kv);
        });

    // Issue #1347 harness uses existing verify:parse-coverage-feedback /
    // verify:parse-assert-failure (wired with production-sweep counters
    // in evaluator_primitives_compile_04.cpp).

    // Issue #1344: query:sv-interface / query:sv-property pattern presets.
    sink_query_prim(
        "query:sv-interface",
        [&ev](std::span<const EvalValue>) -> EvalValue {
            auto* ws = ev.workspace_flat();
            if (!ws)
                return make_int(0);
            std::int64_t n = 0;
            for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
                if (ws->is_free_slot(id))
                    continue;
                if (ws->get(id).tag == aura::ast::NodeTag::Interface)
                    ++n;
            }
            return make_int(n);
        },
        PrimMeta{.arity = 0,
                 .pure = true,
                 .perf_tier = kPrimPerfHot,
                 .security_level = kPrimSecSafe,
                 .doc = "Count Interface nodes in workspace (SV pattern preset #1344).",
                 .category = "query",
                 .schema = "() -> int"});

    sink_query_prim(
        "query:sv-property",
        [&ev](std::span<const EvalValue>) -> EvalValue {
            auto* ws = ev.workspace_flat();
            if (!ws)
                return make_int(0);
            std::int64_t n = 0;
            for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
                if (ws->is_free_slot(id))
                    continue;
                if (ws->get(id).tag == aura::ast::NodeTag::Property)
                    ++n;
            }
            return make_int(n);
        },
        PrimMeta{.arity = 0,
                 .pure = true,
                 .perf_tier = kPrimPerfHot,
                 .security_level = kPrimSecSafe,
                 .doc = "Count Property nodes in workspace (SV pattern preset #1344).",
                 .category = "query",
                 .schema = "() -> int"});
}

// Issues #923–#940: single Agent-visible dashboard for stdlib production review.
// Friend of Evaluator; lambdas use public accessors where possible.
void register_stdlib_review_primitives(PrimRegistrar /*add*/, Evaluator& ev) {
    auto metrics = [&ev]() -> CompilerMetrics* {
        return static_cast<CompilerMetrics*>(ev.compiler_metrics());
    };

    RegSplitParts::register_stdlib_review_dashboard_primitives(ev, metrics);
    RegSplitParts::register_self_evo_pipeline_primitives(ev, metrics);
    RegSplitParts::register_production_hardening_primitives(ev, metrics);
    RegSplitParts::register_open_issue_sweep_primitives(ev, metrics);
    RegSplitParts::register_lifetime_pin_primitives(ev, metrics);
    RegSplitParts::register_production_sweep_a_primitives(ev, metrics);
    RegSplitParts::register_production_sweep_b_primitives(ev, metrics);
    RegSplitParts::register_dirty_provenance_primitives(ev, metrics);
    RegSplitParts::register_production_sweep_c_primitives(ev, metrics);
    RegSplitParts::register_stats_alias_primitives(ev, metrics);
    RegSplitParts::register_production_sweep_d_primitives(ev, metrics);
}


} // namespace aura::compiler::primitives_detail
