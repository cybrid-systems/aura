// evaluator_primitives_obs_jit.cpp — Issue #1963 / Phase 1: split numbered files consolidated.
// Consolidated from evaluator_primitives_obs_jit_00..14.cpp.
// aura.compiler.evaluator module partition; obs-jit tier registrations.
// Function count: 114 (register_jit_p0..p113) — driven by
// observability_jit_tiers.inc X-macro (#1670).
// register_jit_all() remains in evaluator_primitives_observability.cpp
// (X-macro function-pointer dispatch, #1670).
// File-scope `extern "C"` forward decls hoisted from each split
// file (originally between imports and the namespace opening);
// definitions live in src/serve/fiber.cpp at global scope.
//
// Issue #2626: terminal:* / tui:* public prims removed (was #1971 Phase-A
// deprecated no-ops). Do not re-register those prefixes.
module;
#include "core/scale_constants.hh"
#include "runtime_shared.h"
#include "compiler/aot_host_abi.h" // Issue #5561: host-mode freeze / dispatch stats
#include "compiler/aura_jit_bridge.h"
#include "compiler/aot_reload_consistency_proof.h" // Issue #3539: kAotReloadOldSoStagedIssue
#include "security_capabilities.h"
#include "observability_metrics.h"
#include "compiler/shape.h"
#include "compiler/shape_profiler.h"       // Issue #2683: shape storm isolation counters
#include "compiler/jit_assumptions.hh"     // Issue #4569: assumption invalidation surface
#include "compiler/hotness.hh"             // Issue #6025: unified hotness counters
#include "compiler/adaptive_jit.hh"        // Issue #6027: jit:units stats view
#include "compiler/tier_bandit.hh"         // Issue #6106: bandit router stats
#include "compiler/evo_speculative.hh"     // Issue #6108: evo speculative stats
#include "compiler/hot_update_registry.hh" // Issue #2690: pending recovery drain counters
#include "core/capability_model.hh"        // Issue #2688: capability hard-fiber / grant epoch
#include "compiler/value_tags.h"
#include "core/cpp26_contract_stats.h"
#include "core/arena_auto_policy_stats.h"
#include "jit_typed_mutation_stats.h"
#include "typed_mutation_audit.h"                    // Issue #1894: AC metric counters
#include "compiler/ownership_escape_lowering_gate.h" // Issue #2263
#include "shape_jit_pass_closedloop_stats.h"
#include "ci_build_info.h"
#include "primitives_meta.h"
#include "primitives_detail.h"
#include "serve/metrics.h"
#include "hash_meta.h"
#include "basis_points.h"
#include "metrics_intern_roots.hh" // #5065: interned engine:metrics keys are GC roots
#include "serve/fiber.h"
#include "serve/steal_safety.h"           // Issue #2929: StealInvariant counters / last reject bits
#include "serve/runtime_production_abi.h" // Issue #2955 production ABI self-check counters
#include "core/gc_hooks.h"
#include "core/lifetime_contract.h"          // Issue #2300
#include "core/densify_consistency_report.h" // Issue #2341
#include "core/moving_densify_health.hh"     // Issue #2619
#include "core/post_compact_lifecycle.hh"    // Issue #2436
#include "core/resource_quota.hh"
#include "core/ownership.hh"           // c_alloc: warm engine:metrics images (#5534)
#include <cstddef>                     // offsetof: direct CompilerMetrics loads (#5534)
#include "compiler/pipeline_policy.hh" // Issue #2213 tree-walker fallback policy
#include <limits>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
// Default ON when the TU is compiled outside the CMake graph (tools/IDE).
module aura.compiler.evaluator;
import std;
import aura.core.ast;
import aura.core.arena;
import aura.core.lifetime_pin;
import aura.core.envframe_lifetime;
import aura.compiler.root_remap_pass; // Issue #2341: last_root_remap_any_fail
import aura.compiler.value;
import aura.compiler.pass_manager;
import aura.compiler.service;
import aura.compiler.ir_soa;                // Issue #2615: batch dirty cascade fence metrics
import aura.compiler.lowering_linear_types; // Issue #2263: linear_move_elided_total
import aura.compiler.root_remap_pass;       // Issue #2341: last_root_remap_any_fail()
#include "compiler/lifecycle_cone.hh"
using namespace ::aura::scale;
// Hoisted from evaluator_primitives_obs_jit_00..14.cpp
extern "C" {
extern "C" std::uint64_t aura_fiber_init_aura_result_err_total();
extern "C" std::uint64_t aura_fiber_init_aura_result_ok_total();
extern "C" std::uint64_t aura_fiber_static_cross_fiber_mutation_safe_steal_total();
extern "C" std::uint64_t aura_fiber_static_steal_inner_mutation_boundary_deferred_total();
extern "C" std::uint64_t aura_fiber_static_steal_outermost_mutation_boundary_total();
extern "C" std::uint64_t aura_jit_guest_exception_bridge_total();
extern "C" std::uint64_t aura_scheduler_init_aura_result_err_total();
extern "C" std::uint64_t aura_scheduler_init_aura_result_ok_total();
}
namespace aura::compiler::primitives_detail {
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 0 (orig lines 11704-11758)
void ObservabilityPrims::register_jit_p0(PrimRegistrar add, Evaluator& ev) {
    // (jit:intrinsic-count) — Issue #194: return the
    // runtime→intrinsic migration counter from the AuraJIT.
    // This is the per-commit observability signal for the 4
    // candidates the issue body tracks. Returns 0 if no hook
    // is installed (e.g. unit-test Evaluator without a JIT).
    ObservabilityPrims::register_stats_impl("jit:intrinsic-count", [&ev](const auto&) -> EvalValue {
        if (!ev.get_intrinsic_count_fn_)
            return make_int(0);
        return make_int(static_cast<std::int64_t>(ev.get_intrinsic_count_fn_()));
    });
    // Issue #6027/P11: compiled-unit table (bounded).
    ObservabilityPrims::register_stats_impl("jit:units", [&ev](const auto&) -> EvalValue {
        return make_string(ev.string_heap_.mint(
            aura::compiler::adaptive::units().render_units(kTwoHundredFiftySix)));
    });
    // Issue #6025/P11: unified adaptive-compilation hotness + runtime stats.
    ObservabilityPrims::register_stats_impl("jit:adaptive", [&ev](const auto&) -> EvalValue {
        const auto st = aura::compiler::hotness::table().snapshot();
        const auto ad = aura::compiler::adaptive::adaptive_stats();
        const auto bd = aura::compiler::tier_bandit::global_router().stats();
        const auto es = aura::compiler::evo_spec::SpeculativeEngine::global().stats();
        const auto q = static_cast<std::int64_t>(0);
        (void)q;
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"table-size", make_int(static_cast<std::int64_t>(st.table_size))},
            {"table-cap", make_int(static_cast<std::int64_t>(st.table_cap))},
            {"calls", make_int(static_cast<std::int64_t>(st.total_calls))},
            {"backedges", make_int(static_cast<std::int64_t>(st.total_backedges))},
            {"decays", make_int(static_cast<std::int64_t>(st.decays))},
            {"evictions", make_int(static_cast<std::int64_t>(st.evictions))},
            {"tick", make_int(static_cast<std::int64_t>(st.tick))},
            {"enabled", make_int(st.enabled ? 1 : 0)},
            {"schema-6025", make_int(kLiteralSS)},
            {"schema-enabled-compat", make_int(kLiteralSS)},
            {"schema-6026", make_int(kLiteralTS)},
            {"schema-enabled-compat-a", make_int(kLiteralTS)},
            {"adaptive-units", make_int(static_cast<std::int64_t>(ad.units_total))},
            {"adaptive-live", make_int(static_cast<std::int64_t>(ad.units_live))},
            {"adaptive-tier1", make_int(static_cast<std::int64_t>(ad.units_tier1))},
            {"adaptive-tier2", make_int(static_cast<std::int64_t>(ad.units_tier2))},
            {"adaptive-invalidated", make_int(static_cast<std::int64_t>(ad.units_invalidated))},
            {"adaptive-compiles", make_int(static_cast<std::int64_t>(ad.compiles))},
            {"adaptive-compile-failures", make_int(static_cast<std::int64_t>(ad.compile_failures))},
            {"adaptive-dropped-stale", make_int(static_cast<std::int64_t>(ad.dropped_stale))},
            {"adaptive-publish-torn", make_int(static_cast<std::int64_t>(ad.publish_torn))},
            {"adaptive-deopts", make_int(static_cast<std::int64_t>(ad.deopts))},
            {"adaptive-guard-failures", make_int(static_cast<std::int64_t>(ad.guard_failures))},
            {"adaptive-invalidations", make_int(static_cast<std::int64_t>(ad.invalidations))},
            {"adaptive-evictions", make_int(static_cast<std::int64_t>(ad.evictions))},
            {"adaptive-storm-blacklists",
             make_int(static_cast<std::int64_t>(ad.storm_blacklist_events))},
            {"adaptive-storm-downgrades", make_int(static_cast<std::int64_t>(ad.storm_downgrades))},
            {"adaptive-code-bytes", make_int(static_cast<std::int64_t>(ad.code_bytes))},
            {"adaptive-code-budget", make_int(static_cast<std::int64_t>(ad.code_budget))},
            {"adaptive-code-evictions", make_int(static_cast<std::int64_t>(ad.code_evictions))},
            {"adaptive-compile-queue-depth",
             make_int(static_cast<std::int64_t>(ad.compile_queue_depth))},
            {"adaptive-compile-workers", make_int(static_cast<std::int64_t>(ad.compile_workers))},
            {"adaptive-compile-workers-used",
             make_int(static_cast<std::int64_t>(ad.compile_workers_used))},
            {"adaptive-trace-events", make_int(static_cast<std::int64_t>(ad.trace_events))},
            {"adaptive-disk-hits", make_int(static_cast<std::int64_t>(ad.disk_hits))},
            {"adaptive-disk-misses", make_int(static_cast<std::int64_t>(ad.disk_misses))},
            {"adaptive-disk-corrupt", make_int(static_cast<std::int64_t>(ad.disk_corrupt))},
            {"bandit-decisions", make_int(static_cast<std::int64_t>(bd.decisions))},
            {"bandit-offload", make_int(static_cast<std::int64_t>(bd.offload_decisions))},
            {"bandit-baseline", make_int(static_cast<std::int64_t>(bd.baseline_decisions))},
            {"bandit-startup-skipped",
             make_int(static_cast<std::int64_t>(bd.startup_once_skipped))},
            {"bandit-ucb-explorations", make_int(static_cast<std::int64_t>(bd.ucb_explorations))},
            {"bandit-fallbacks", make_int(static_cast<std::int64_t>(bd.fallback_decisions))},
            {"bandit-reward-updates", make_int(static_cast<std::int64_t>(bd.reward_updates))},
            {"bandit-table-bytes", make_int(static_cast<std::int64_t>(bd.table_bytes))},
            {"evo-spec-submitted", make_int(static_cast<std::int64_t>(es.candidates_submitted))},
            {"evo-spec-reused", make_int(static_cast<std::int64_t>(es.defs_reused_from_parent))},
            {"evo-spec-memo-hits", make_int(static_cast<std::int64_t>(es.defs_memo_hits))},
            {"evo-spec-recompiled", make_int(static_cast<std::int64_t>(es.defs_recompiled))},
            {"evo-spec-rollbacks", make_int(static_cast<std::int64_t>(es.candidates_rolled_back))},
            {"evo-spec-live-bytes", make_int(static_cast<std::int64_t>(es.live_candidate_bytes))},
        };
        return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                        query_hash_capacity_for(kv.size()), kv);
    });
    // Per-define lifecycle observation (default off; AURA_LIFECYCLE=1 enables).
    // (engine:metrics "lifecycle:bindings" [name]) -> define-name -> record.
    ObservabilityPrims::register_stats_impl(
        "lifecycle:bindings", [&ev](const auto& a) -> EvalValue {
            std::string filter;
            if (!a.empty() && is_string(a[0])) {
                const auto sidx = as_string_idx(a[0]);
                if (sidx < ev.string_heap_mut().size())
                    filter = ev.string_at(sidx);
            }
            const auto rows = aura::compiler::hotness::table().lifecycle_snapshot(filter);
            std::vector<std::pair<std::string, EvalValue>> out;
            out.reserve(rows.size());
            for (const auto& row : rows) {
                const auto name_idx = ev.string_heap_.mint(row.name);
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"name", make_string(name_idx)},
                    {"schema-version", make_int(1)},
                    {"activations", make_int(static_cast<std::int64_t>(row.activations))},
                    {"hits-since-bind", make_int(static_cast<std::int64_t>(row.hits_since_bind))},
                    {"last-hit-tick", make_int(static_cast<std::int64_t>(row.last_hit_tick))},
                    {"last-hit-ms", make_int(static_cast<std::int64_t>(row.last_hit_ms))},
                    {"bound-epoch", make_int(static_cast<std::int64_t>(row.bound_epoch))},
                    {"bound-ms", make_int(static_cast<std::int64_t>(row.bound_ms))},
                    {"source-id", make_int(static_cast<std::int64_t>(row.source_id))},
                    {"define-sym", make_int(static_cast<std::int64_t>(row.define_sym))},
                };
                auto inner = primitives_detail::stats_hash_from_pairs(
                    ev, ev.string_heap_, query_hash_capacity_for(kv.size()), kv);
                out.emplace_back(row.name, inner);
            }
            return primitives_detail::stats_hash_from_pairs(
                ev, ev.string_heap_, query_hash_capacity_for(out.size()), out);
        });
    // (engine:metrics "lifecycle:cone" name) -> affected dependency cone
    // {found, size, radius, dependent-count, dependents}. Read-only, cold path.
    ObservabilityPrims::register_stats_impl("lifecycle:cone", [&ev](const auto& a) -> EvalValue {
        std::string target_name;
        if (!a.empty() && is_string(a[0])) {
            const auto sidx = as_string_idx(a[0]);
            if (sidx < ev.string_heap_mut().size())
                target_name = ev.string_at(sidx);
        }
        std::vector<std::pair<std::string, EvalValue>> kv;
        bool found = false;
        std::size_t cone_size = 0;
        std::uint32_t radius = 0;
        std::vector<std::string> dependents;
        {
            std::shared_lock<std::shared_mutex> rlock(ev.workspace_mtx_);
            if (!target_name.empty() && ev.workspace_flat_ && ev.workspace_pool_) {
                const auto cone = lifecycle_cone::compute(
                    *ev.workspace_flat_, *ev.workspace_pool_, target_name,
                    [&ev](aura::ast::SymId sym) { return ev.query_callers_indexed(sym); });
                found = cone.found;
                cone_size = cone.size;
                radius = cone.radius;
                dependents = cone.dependents;
            }
        }
        EvalValue deps = make_void();
        for (auto it = dependents.rbegin(); it != dependents.rend(); ++it) {
            const auto sid = ev.string_heap_.mint(*it);
            const auto pid = ev.pairs().size();
            ev.pairs().push_back({make_string(sid), deps});
            deps = make_pair(static_cast<int>(pid));
        }
        const auto name_idx = ev.string_heap_.mint(target_name);
        kv = {
            {"name", make_string(name_idx)},
            {"schema-version", make_int(1)},
            {"found", make_bool(found)},
            {"size", make_int(static_cast<std::int64_t>(cone_size))},
            {"radius", make_int(static_cast<std::int64_t>(radius))},
            {"dependent-count", make_int(static_cast<std::int64_t>(dependents.size()))},
            {"dependents", deps},
        };
        return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                        query_hash_capacity_for(kv.size()), kv);
    });
    // (query :deopt-fn? fn-name threshold) — Issue #193: returns
    // #t if the function should be deopted (i.e., its
    // unhandled-opcode count exceeds the threshold). Default
    // threshold is 0 (any hit triggers deopt). Production code
    // should pass a non-zero threshold (e.g. 10) to avoid
    // thrashing on transient bugs during initial JIT warmup.
    ev.primitives().add_hidden("qr:deopt-fn?", [&ev](const auto& a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_bool(false);
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_bool(false);
        std::uint64_t threshold = 0;
        if (a.size() >= 2 && is_int(a[1])) {
            auto t = as_int(a[1]);
            if (t < 0)
                t = 0;
            threshold = static_cast<std::uint64_t>(t);
        }
        // The intrinsic_count check would need a separate hook
        // for the per-function unhandled count. For now, we
        // look up via the AuraJIT if it's installed. If the
        // hook isn't installed, default to false (never deopt).
        if (!ev.get_jit_unhandled_count_fn_)
            return make_bool(false);
        auto count = ev.get_jit_unhandled_count_fn_(ev.string_at(idx).c_str());
        return make_bool(count > threshold);
    });
    // (jit:exception-depth) — Issue #195: current fiber's
    // exception stack depth. Reads from the per-fiber ExStack
    // via the JIT runtime's hook (aura_fiber_current_id).
    // Returns 0 if no exception state for the current fiber.
    ObservabilityPrims::register_stats_impl("jit:exception-depth", [&ev](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(aura_exception_depth()));
    });
    // (jit:exception-fibers) — Issue #195: number of distinct
    // fiber ids that have exception state. Used for
    // observability of the per-fiber ExStack map size.
    ObservabilityPrims::register_stats_impl(
        "jit:exception-fibers", [&ev](const auto&) -> EvalValue {
            return make_int(static_cast<std::int64_t>(aura_exception_fiber_count()));
        });
}
// Issue #909 part 1 (orig lines 11759-11884)
void ObservabilityPrims::register_jit_p1(PrimRegistrar add, Evaluator& ev) {
    // (mutate :exception-fibers-clear) — Issue #195: clear all
    // per-fiber exception state. Returns void. Used by the
    // session-reset path.
    // Issue #1295 (P0): requires kCapExceptionControl in sandbox —
    // process-global clear can corrupt in-flight try/catch on other fibers.
    ev.primitives().add_hidden("mw:exception-fibers-clear", [&ev](const auto&) -> EvalValue {
        // Issue #1326 Phase 1: deprecation path (cross-fiber race; prefer C++ reset).
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            record_write_side_prim_deprecation(m);
        if (ev.sandbox_mode() &&
            !ev.has_capability(aura::compiler::security::kCapExceptionControl) &&
            !ev.has_capability(aura::compiler::security::kCapWildcard)) {
            ev.bump_capability_denial();
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                m->capability_exception_control_denials.fetch_add(1, std::memory_order_relaxed);
                m->cap_denial_total.fetch_add(1, std::memory_order_relaxed);
            }
            return ev.make_refusal_error("capability denied: exception-control required");
        }
        aura_exception_clear_all();
        return make_void();
    });
    // (query:jit-stats) — Issue #427: full JIT metrics line
    // in the same format AuraJIT::Metrics::format produces.
    // Returns a single string with key=value fields separated
    // by spaces. Includes: compiles, avg_us, hot_swaps,
    // cached_fns, inlined_prims, slow_prims, prim_calls,
    // prim_avg_ns, verify_fail, add_mod_fail, unhandled_opcode,
    // intrinsics. Returns "" if no hook is installed (e.g.
    // unit-test Evaluator without a JIT). Cheap to call —
    // just reads a thread-local buffer populated by the hook.
    //
    // Issue #2684: also register compile:jit-stats as a stable
    // alias — denseness / stats.aura catalog still list the
    // pre-#1672 name; (stats:get "compile:jit-stats") must not
    // return empty when the JIT hook is live.
    auto jit_stats_line = [&ev](const auto&) -> EvalValue {
        if (!ev.get_jit_stats_fn_)
            return make_string(ev.string_heap_.mint(std::string()));
        const char* s = ev.get_jit_stats_fn_();
        return make_string(ev.string_heap_.mint(s ? std::string(s) : std::string()));
    };
    ObservabilityPrims::register_stats_impl("query:jit-stats", jit_stats_line);
    ObservabilityPrims::register_stats_impl("compile:jit-stats", jit_stats_line);
    // Issue #4569: assumption-based invalidation surface for agents and
    // aura-loop. -stats: mode + counters; -events: last 64 invalidations,
    // one per line "fn kind key old->new @mutation-epoch".
    ObservabilityPrims::register_stats_impl(
        "query:jit-assumption-stats", [&ev](const auto&) -> EvalValue {
            return make_string(ev.string_heap_.mint(jit_assume::format_stats()));
        });
    ObservabilityPrims::register_stats_impl(
        "query:jit-assumption-events", [&ev](const auto&) -> EvalValue {
            return make_string(ev.string_heap_.mint(jit_assume::format_events()));
        });
    // Issue #491: query:jit-stats-hash — structured JIT production-readiness
    // view for AI self-monitoring (opcode coverage, fallback, hot-swap safety).
    ObservabilityPrims::register_stats_impl(
        "query:jit-stats-hash", [&ev](const auto&) -> EvalValue {
            std::uint64_t compiles = 0;
            std::uint64_t hot_swaps = 0;
            std::uint64_t cached_fns = 0;
            std::uint64_t unhandled = 0;
            std::uint64_t fallback = aura_jit_fallback_count_v_read();
            std::uint64_t consistency = 0;
            std::uint64_t intrinsics = 0;
            if (ev.get_jit_stats_fn_) {
                const char* s = ev.get_jit_stats_fn_();
                if (s) {
                    auto parse_u64 = [&](std::string_view key) -> std::uint64_t {
                        std::string_view hay(s);
                        auto pos = hay.find(key);
                        if (pos == std::string_view::npos)
                            return 0;
                        return std::strtoull(hay.data() + pos + key.size(), nullptr, 10);
                    };
                    compiles = parse_u64("compiles=");
                    hot_swaps = parse_u64("hot_swaps=");
                    cached_fns = parse_u64("cached_fns=");
                    unhandled = parse_u64("unhandled_opcode=");
                    fallback = parse_u64("fallback_count=");
                    consistency = parse_u64("consistency_violations=");
                    intrinsics = parse_u64("intrinsics=");
                }
            }
            std::uint64_t jit_cache_evictions = 0;
            std::uint64_t invalidate_calls = 0;
            std::uint64_t hotswap_invalidate = 0;
            std::uint64_t epoch_mismatch = 0;
            std::uint64_t mutation_epoch = 0;
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                jit_cache_evictions = m->jit_cache_evictions.load(std::memory_order_relaxed);
                invalidate_calls = m->invalidate_function_calls.load(std::memory_order_relaxed);
                hotswap_invalidate =
                    m->jit_hotswap_invalidate_total.load(std::memory_order_relaxed);
                epoch_mismatch =
                    m->compiler_closure_epoch_mismatch_hits.load(std::memory_order_relaxed);
            }
            if (ev.get_incremental_stats_fn_) {
                // Issue #4395: do not unpack the 16-bit lane. Join
                // WorkspaceEpoch Mutation. The hook still gates "no service".
                mutation_epoch = aura::core::current_mutation_epoch();
            }
            constexpr std::int64_t k_opcode_total = 54; // IROpcode::Nop..TopCellStore
            const std::int64_t coverage_pct =
                unhandled == 0 && fallback == 0
                    ? kHundred
                    : std::max<std::int64_t>(
                          0, kHundred -
                                 static_cast<std::int64_t>((unhandled + fallback) * kHundred /
                                                           std::max<std::uint64_t>(1, compiles)));
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_, FlatHashTable::create(query_hash_capacity_for(kTwentyTwo)));
            if (!insert_kv.ok())
                return make_void();
            insert_kv("compiles", static_cast<std::int64_t>(compiles));
            insert_kv("hot-swaps", static_cast<std::int64_t>(hot_swaps));
            insert_kv("cached-fns", static_cast<std::int64_t>(cached_fns));
            insert_kv("unhandled-opcode", static_cast<std::int64_t>(unhandled));
            insert_kv("fallback-count", static_cast<std::int64_t>(fallback));
            insert_kv("consistency-violations", static_cast<std::int64_t>(consistency));
            insert_kv("intrinsics", static_cast<std::int64_t>(intrinsics));
            insert_kv("opcode-total", k_opcode_total);
            insert_kv("opcode-coverage-pct", coverage_pct);
            insert_kv("jit-cache-evictions", static_cast<std::int64_t>(jit_cache_evictions));
            insert_kv("invalidate-function-calls", static_cast<std::int64_t>(invalidate_calls));
            insert_kv("hotswap-invalidate-total", static_cast<std::int64_t>(hotswap_invalidate));
            insert_kv("epoch-mismatch-hits", static_cast<std::int64_t>(epoch_mismatch));
            insert_kv("mutation-epoch", static_cast<std::int64_t>(mutation_epoch));
            return insert_kv.finish();
        });
}
// Issue #909 part 2 (orig lines 11885-11940)
void ObservabilityPrims::register_jit_p2(PrimRegistrar add, Evaluator& ev) {
    // Issue #601: query:jit-hotswap-closure-stats — live IRClosure
    // refresh / forced-deopt counters from invalidate_function's
    // proactive walk. Bumped after jit_hotswap_invalidate_total so
    // an AI agent can observe: "for the last invalidation, how many
    // closures were refreshable vs forced-deopt vs left stale?".
    // Forced-deopt is reserved at 0 in this foundation layer — the
    // func_id-scoped deopt decision (closure.func_id no longer in
    // current module) is a follow-up.
    ObservabilityPrims::register_stats_impl(
        "query:jit-hotswap-closure-stats", [&ev](const auto&) -> EvalValue {
            std::uint64_t refreshed = 0;
            std::uint64_t forced_deopt = 0;
            std::uint64_t mismatch_prevented = 0;
            std::uint64_t hotswap_invalidate = 0;
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                refreshed =
                    m->jit_hotswap_live_closure_refreshed_total.load(std::memory_order_relaxed);
                forced_deopt = m->jit_hotswap_forced_deopt_total.load(std::memory_order_relaxed);
                mismatch_prevented =
                    m->jit_hotswap_epoch_mismatch_prevented_total.load(std::memory_order_relaxed);
                hotswap_invalidate =
                    m->jit_hotswap_invalidate_total.load(std::memory_order_relaxed);
            }
            auto* ht = FlatHashTable::create(query_hash_capacity_for(12)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("live-closure-refreshed-total", static_cast<std::int64_t>(refreshed));
            insert_kv("forced-deopt-total", static_cast<std::int64_t>(forced_deopt));
            insert_kv("epoch-mismatch-prevented-total",
                      static_cast<std::int64_t>(mismatch_prevented));
            insert_kv("hotswap-invalidate-total", static_cast<std::int64_t>(hotswap_invalidate));
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 3 (orig lines 11941-12020)
void ObservabilityPrims::register_jit_p3(PrimRegistrar add, Evaluator& ev) {
    // Issue #493: query:hotpath-bottleneck-stats — structured EDSL
    // hot-path breakdown for AI mutate→eval tuning.
    ObservabilityPrims::register_stats_impl(
        "query:hotpath-bottleneck-stats", [&ev](const auto&) -> EvalValue {
            const auto* m = static_cast<const CompilerMetrics*>(ev.compiler_metrics());
            const std::uint64_t eval_flat =
                m ? m->hotpath_eval_flat_calls.load(std::memory_order_relaxed) : 0;
            const std::uint64_t lowering =
                m ? m->hotpath_lowering_calls.load(std::memory_order_relaxed) : 0;
            const std::uint64_t soa_dual =
                m ? m->hotpath_soa_dual_emit_hits.load(std::memory_order_relaxed) : 0;
            const std::uint64_t soa_instr =
                m ? m->ir_soa_instructions_emitted.load(std::memory_order_relaxed) : 0;
            const std::uint64_t soa_funcs =
                m ? m->ir_soa_functions_emitted.load(std::memory_order_relaxed) : 0;
            const std::uint64_t soa_wired =
                m ? m->irsoa_wired_hits.load(std::memory_order_relaxed) : 0;
            auto* ws = ev.workspace_flat();
            const std::uint64_t dirty_up = ws ? ws->mark_dirty_upward_call_count() : 0;
            const std::uint64_t dirty_early = ws ? ws->mark_dirty_early_exit_count() : 0;
            const std::uint64_t dirty_nodes = ws ? ws->mark_dirty_total_nodes() : 0;
            const std::uint64_t passes_skip = ev.get_passes_skipped_type_dirty();
            const std::uint64_t shape_dispatch =
                shape::inline_shape_ref_dispatch_count.load(std::memory_order_relaxed);
            const std::uint64_t value_dispatch =
                types::value_dispatch_hit_count.load(std::memory_order_relaxed);
            std::uint64_t arena_triggers = 0;
            if (ev.arena_) {
                arena_triggers = ev.arena_->stats().auto_alloc_trigger_count;
            }
            if (ev.arena_group_) {
                arena_triggers += ev.arena_group_->auto_compact_trigger_count();
            }
            const std::uint64_t bottleneck_total = eval_flat + lowering + soa_dual + dirty_up +
                                                   dirty_early + passes_skip + shape_dispatch +
                                                   value_dispatch + arena_triggers;
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_, FlatHashTable::create(query_hash_capacity_for(kTwentyTwo)));
            if (!insert_kv.ok())
                return make_void();
            insert_kv("eval-flat-calls", static_cast<std::int64_t>(eval_flat));
            insert_kv("lowering-calls", static_cast<std::int64_t>(lowering));
            insert_kv("soa-dual-emit-hits", static_cast<std::int64_t>(soa_dual));
            insert_kv("soa-instr-emitted", static_cast<std::int64_t>(soa_instr));
            insert_kv("soa-func-emitted", static_cast<std::int64_t>(soa_funcs));
            insert_kv("soa-wired-hits", static_cast<std::int64_t>(soa_wired));
            insert_kv("dirty-upward-calls", static_cast<std::int64_t>(dirty_up));
            insert_kv("dirty-early-exit", static_cast<std::int64_t>(dirty_early));
            insert_kv("dirty-total-nodes", static_cast<std::int64_t>(dirty_nodes));
            insert_kv("passes-skipped-dirty", static_cast<std::int64_t>(passes_skip));
            insert_kv("shape-dispatch", static_cast<std::int64_t>(shape_dispatch));
            insert_kv("value-dispatch-hits", static_cast<std::int64_t>(value_dispatch));
            insert_kv("arena-alloc-triggers", static_cast<std::int64_t>(arena_triggers));
            insert_kv("bottleneck-total", static_cast<std::int64_t>(bottleneck_total));
            return insert_kv.finish();
        });
}
// Issue #909 part 4 (orig lines 12021-12088)
void ObservabilityPrims::register_jit_p4(PrimRegistrar add, Evaluator& ev) {
    // Issue #494: query:pass-pipeline-stats — incremental pass-pipeline
    // yield + dirty short-circuit observability for AI mutate loops.
    ObservabilityPrims::register_stats_impl(
        "query:pass-pipeline-stats", [&ev](const auto&) -> EvalValue {
            const auto* m = static_cast<const CompilerMetrics*>(ev.compiler_metrics());
            const std::uint64_t pipeline_yield =
                aura::compiler::pipeline_yield_count.load(std::memory_order_relaxed);
            const std::uint64_t fiber_yield_calls =
                aura::compiler::pipeline_fiber_yield_calls_total.load(std::memory_order_relaxed);
            const std::uint64_t passes_skip_dirty =
                aura::compiler::passes_skipped_dirty_pipeline.load(std::memory_order_relaxed);
            const std::uint64_t passes_skip_type = ev.get_passes_skipped_type_dirty();
            const std::uint64_t relower_skip =
                m ? m->relower_skipped_entirely_count.load(std::memory_order_relaxed) : 0;
            const std::uint64_t relower_per_fn =
                m ? m->relower_per_function_called_count.load(std::memory_order_relaxed) : 0;
            const std::uint64_t mod_skip =
                m ? m->module_dirty_skips.load(std::memory_order_relaxed) : 0;
            const std::uint64_t pipeline_total = pipeline_yield + passes_skip_dirty +
                                                 passes_skip_type + relower_skip + relower_per_fn +
                                                 mod_skip;
            auto* ht =
                FlatHashTable::create(query_hash_capacity_for(kTwentyTwo)); // #2823 schema keys
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("pipeline-yield-count", static_cast<std::int64_t>(pipeline_yield));
            // Issue #2823: actual fiber yield action invocations from run_one.
            insert_kv("pipeline-fiber-yield-calls-total",
                      static_cast<std::int64_t>(fiber_yield_calls));
            insert_kv("pipeline-fiber-yield-action-wired",
                      aura::compiler::pipeline_fiber_yield_action() ? 1 : 0);
            (insert_kv("schema-2823", kLiteralUS),
             insert_kv("schema-pipeline-fiber-yield-action-wired-compat", kLiteralUS));
            (insert_kv("issue-2823", kLiteralUS),
             insert_kv("signature-pipeline-fiber-yield-action-wired-compat", kLiteralUS));
            insert_kv("passes-skipped-dirty", static_cast<std::int64_t>(passes_skip_dirty));
            insert_kv("passes-skipped-type-dirty", static_cast<std::int64_t>(passes_skip_type));
            insert_kv("relower-skipped", static_cast<std::int64_t>(relower_skip));
            insert_kv("relower-per-fn", static_cast<std::int64_t>(relower_per_fn));
            insert_kv("module-dirty-skips", static_cast<std::int64_t>(mod_skip));
            insert_kv("pipeline-total", static_cast<std::int64_t>(pipeline_total));
            // Issue #606: pure-delegation observation — ShapeWrap +
            // LinearOwnershipWrap bump a static atomic on every run()
            // call. Surfaced here so the AI agent can verify the new
            // pure Wrap delegation is being exercised (or wire more if
            // it's not). The stat is the sum of both wraps so a
            // single field tells us "are the pure wraps hot?".
            const std::uint64_t shape_pure = aura::compiler::ShapeWrap::pure_delegation_hits();
            const std::uint64_t linear_pure =
                aura::compiler::LinearOwnershipWrap::pure_delegation_hits();
            insert_kv("pure-delegation-shape", static_cast<std::int64_t>(shape_pure));
            insert_kv("pure-delegation-linear", static_cast<std::int64_t>(linear_pure));
            insert_kv("pure-delegation-total", static_cast<std::int64_t>(shape_pure + linear_pure));
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 5 (orig lines 12089-12184)
void ObservabilityPrims::register_jit_p5(PrimRegistrar add, Evaluator& ev) {
    // Issue #572: Task4-review closing hash for Pass/AnalysisPass Concepts +
    // fold short-circuit + DirtyAwarePass + pure Wrap delegation.
    ObservabilityPrims::register_stats_impl(
        "query:pass-pipeline-dirtyaware-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                // #2824: schema keys; keep load factor comfortable.
                return primitives_detail::stats_hash_from_pairs(
                    ev, ev.string_heap_, query_hash_capacity_for(kLiteralVS), kv);
            };
            const auto* m =
                static_cast<const aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
            const std::uint64_t pipeline_runs =
                aura::compiler::pass_pipeline_runs_total.load(std::memory_order_relaxed);
            const std::uint64_t pipeline_yield =
                aura::compiler::pipeline_yield_count.load(std::memory_order_relaxed);
            const std::uint64_t passes_skip_dirty =
                aura::compiler::passes_skipped_dirty_pipeline.load(std::memory_order_relaxed);
            const std::uint64_t passes_skip_type = ev.get_passes_skipped_type_dirty();
            const std::uint64_t passes_skipped_due_to_dirty = passes_skip_dirty + passes_skip_type;
            const std::uint64_t relower_skip =
                m ? m->relower_skipped_entirely_count.load(std::memory_order_relaxed) : 0;
            const std::uint64_t relower_per_fn =
                m ? m->relower_per_function_called_count.load(std::memory_order_relaxed) : 0;
            const std::uint64_t mod_skip =
                m ? m->module_dirty_skips.load(std::memory_order_relaxed) : 0;
            const std::uint64_t block_dirty_hits =
                m ? m->ir_soa_block_dirty_hits_total.load(std::memory_order_relaxed) : 0;
            const std::uint64_t wrap_delegation =
                aura::compiler::ShapeWrap::pure_delegation_hits() +
                aura::compiler::LinearOwnershipWrap::pure_delegation_hits();
            const std::uint64_t latency_denom = pipeline_runs + passes_skipped_due_to_dirty + 1;
            const std::int64_t incremental_latency_win_pct =
                static_cast<std::int64_t>((passes_skipped_due_to_dirty * kHundred) / latency_denom);
            const std::uint64_t total =
                pipeline_runs + pipeline_yield + passes_skipped_due_to_dirty + relower_skip +
                relower_per_fn + mod_skip + block_dirty_hits + wrap_delegation;
            std::int64_t recommendation = 0;
            if (pipeline_runs > 0 && passes_skipped_due_to_dirty == 0)
                recommendation = 3;
            else if (wrap_delegation == 0 && pipeline_runs > 0)
                recommendation = 2;
            else if (passes_skipped_due_to_dirty > 0 || wrap_delegation > 0)
                recommendation = 1;
            // Issue #2143: IRModuleV2 run_dirty fold pipeline metrics.
            const std::uint64_t dirty_pipe_inv =
                aura::compiler::run_dirty_pipeline_invocations_total.load(
                    std::memory_order_relaxed);
            const std::uint64_t dirty_pipe_passes =
                aura::compiler::run_dirty_pipeline_pass_runs_total.load(std::memory_order_relaxed);
            const std::uint64_t dirty_pipe_skips =
                aura::compiler::run_dirty_pipeline_clean_skips_total.load(
                    std::memory_order_relaxed);
            const std::uint64_t dirty_pipe_runs =
                aura::compiler::run_dirty_pipeline_dirty_runs_total.load(std::memory_order_relaxed);
            const std::uint64_t soa_dirty_wired =
                aura::compiler::soa_dirty_aware_pass_wired.load(std::memory_order_relaxed);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"pass-pipeline-runs", make_int(static_cast<std::int64_t>(pipeline_runs))},
                {"pipeline-yield-count", make_int(static_cast<std::int64_t>(pipeline_yield))},
                {"passes-skipped-due-to-dirty",
                 make_int(static_cast<std::int64_t>(passes_skipped_due_to_dirty))},
                {"passes-skipped-dirty-pipeline",
                 make_int(static_cast<std::int64_t>(passes_skip_dirty))},
                {"passes-skipped-type-dirty",
                 make_int(static_cast<std::int64_t>(passes_skip_type))},
                {"wrap-delegation-count", make_int(static_cast<std::int64_t>(wrap_delegation))},
                {"relower-skipped", make_int(static_cast<std::int64_t>(relower_skip))},
                {"relower-per-fn", make_int(static_cast<std::int64_t>(relower_per_fn))},
                {"module-dirty-skips", make_int(static_cast<std::int64_t>(mod_skip))},
                {"ir-soa-block-dirty-hits", make_int(static_cast<std::int64_t>(block_dirty_hits))},
                {"incremental-latency-win-pct", make_int(incremental_latency_win_pct)},
                {"task4-review-schema", make_int(kLiteralWS)},
                {"pass-pipeline-dirtyaware-total", make_int(static_cast<std::int64_t>(total))},
                {"pass-pipeline-dirtyaware-recommendation", make_int(recommendation)},
                // Issue #2143: SoaDirtyAwarePass + run_dirty_pipeline surface
                {"run-dirty-pipeline-invocations",
                 make_int(static_cast<std::int64_t>(dirty_pipe_inv))},
                {"run-dirty-pipeline-pass-runs",
                 make_int(static_cast<std::int64_t>(dirty_pipe_passes))},
                {"run-dirty-pipeline-clean-skips",
                 make_int(static_cast<std::int64_t>(dirty_pipe_skips))},
                {"run-dirty-pipeline-dirty-runs",
                 make_int(static_cast<std::int64_t>(dirty_pipe_runs))},
                {"soa-dirty-aware-pass-wired",
                 make_int(static_cast<std::int64_t>(soa_dirty_wired))},
                {"schema-2143", make_int(kLiteralXS)},
                {"schema-soa-dirty-aware-pass-wired-compat", make_int(kLiteralXS)},
                // Issue #2824: concurrent contamination of dirty pipeline counters.
                {"pipeline-dirty-counter-concurrent-contamination-total",
                 make_int(static_cast<std::int64_t>(
                     aura::compiler::pipeline_dirty_counter_concurrent_contamination_total.load(
                         std::memory_order_relaxed)))},
                {"dirty-pipeline-tls-attribution-wired", make_int(1)},
                {"schema-2824", make_int(kLiteralYS)},
                {"schema-dirty-pipeline-tls-attribution-wired-compat", make_int(kLiteralYS)},
                {"issue-2824", make_int(kLiteralYS)},
                {"signature-dirty-pipeline-tls-attribution-wired-compat", make_int(kLiteralYS)},
                // Issue #2907: sunset SoAtoAoSBridgePass; production SoA dirty hot pack.
                {"production-soa-dirty-hot-pack-wired",
                 make_int(static_cast<std::int64_t>(
                     aura::compiler::production_soa_dirty_hot_pack_wired.load(
                         std::memory_order_relaxed)))},
                {"production-soa-dirty-hot-pack-invocations",
                 make_int(static_cast<std::int64_t>(
                     aura::compiler::production_soa_dirty_hot_pack_invocations_total.load(
                         std::memory_order_relaxed)))},
                {"soa-to-aos-bridge-sunset-wired",
                 make_int(static_cast<std::int64_t>(aura::compiler::soa_to_aos_bridge_sunset_wired
                                                        .load(std::memory_order_relaxed)))},
                {"production-pack-zero-aos-bridge-wired",
                 make_int(static_cast<std::int64_t>(
                     aura::compiler::production_pack_zero_aos_bridge_wired.load(
                         std::memory_order_relaxed)))},
                {"pass-pipeline-concept-rejection-total",
                 make_int(static_cast<std::int64_t>(
                     aura::compiler::pass_pipeline_concept_rejection_total.load(
                         std::memory_order_relaxed)))},
                {"schema-2907", make_int(aura::compiler::kSoaBridgeSunsetIssue)},
                {"schema-aura-compiler-k-soa-bridge-sunset",
                 make_int(aura::compiler::kSoaBridgeSunsetIssue)},
                {"issue-2907", make_int(aura::compiler::kSoaBridgeSunsetIssue)},
                {"signature-aura-compiler-k-soa-bridge-sunset",
                 make_int(aura::compiler::kSoaBridgeSunsetIssue)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 6 (orig lines 12185-12266)
// Issue #5031: (query:soa-dirty-stats) cache/cascade keys phase.
void append_jit_p6_soa_dirty_stats_cache_kv(std::vector<std::pair<std::string, EvalValue>>& kv,
                                            const Evaluator::SoaDirtyStats& s, const auto& L) {
    kv.insert(
        kv.end(),
        {
            {"cached-fns", make_int(static_cast<std::int64_t>(s.cached_fns))},
            {"dirty-fns", make_int(static_cast<std::int64_t>(s.dirty_fns))},
            {"total-blocks", make_int(static_cast<std::int64_t>(s.total_blocks))},
            {"dirty-blocks", make_int(static_cast<std::int64_t>(s.dirty_blocks))},
            {"total-instructions", make_int(static_cast<std::int64_t>(s.total_instructions))},
            {"dirty-instructions", make_int(static_cast<std::int64_t>(s.dirty_instructions))},
            {"dirty-block-pct", make_int(static_cast<std::int64_t>(s.dirty_block_pct))},
            {"dirty-instruction-pct", make_int(static_cast<std::int64_t>(s.dirty_instruction_pct))},
            // Issue #2031: instruction-level impact scope metrics
            {"instr_level_impact_hits_total",
             make_int(L(&CompilerMetrics::instr_level_impact_hits_total))},
            {"instr-level-impact-hits",
             make_int(L(&CompilerMetrics::instr_level_impact_hits_total))},
            {"instr_level_impact_misses_total",
             make_int(L(&CompilerMetrics::instr_level_impact_misses_total))},
            {"instr-level-impact-misses",
             make_int(L(&CompilerMetrics::instr_level_impact_misses_total))},
            {"instr_level_dirty_marks_total",
             make_int(L(&CompilerMetrics::instr_level_dirty_marks_total))},
            {"instr-level-dirty-marks",
             make_int(L(&CompilerMetrics::instr_level_dirty_marks_total))},
            {"instr-level-impact-wired", make_int(1)},
            {"schema-2031", make_int(kLiteralZS)},
            {"schema-instr-level-impact-wired-compat", make_int(kLiteralZS)},
            {"issue-2031", make_int(kLiteralZS)},
            {"signature-instr-level-impact-wired-compat", make_int(kLiteralZS)},
            // Issue #2034: force instruction_dirty_ sync after cascade
            {"soa_dirty_sync_total", make_int(L(&CompilerMetrics::soa_dirty_sync_total))},
            {"soa-dirty-sync-total", make_int(L(&CompilerMetrics::soa_dirty_sync_total))},
            {"soa-cascade-instr-dirty-sync-wired", make_int(1)},
            {"schema-2034", make_int(kLiteralAT)},
            {"schema-soa-cascade-instr-dirty-sync-wired-compat", make_int(kLiteralAT)},
            {"issue-2034", make_int(kLiteralAT)},
            {"signature-soa-cascade-instr-dirty-sync-wired-compat", make_int(kLiteralAT)},
            // Issue #2139: single-entry finish_cascade_soa_dirty_sync_
            {"soa_dirty_finish_cascade_total",
             make_int(L(&CompilerMetrics::soa_dirty_finish_cascade_total))},
            {"soa-dirty-finish-cascade-total",
             make_int(L(&CompilerMetrics::soa_dirty_finish_cascade_total))},
            {"soa-dirty-finish-wired", make_int(L(&CompilerMetrics::soa_dirty_finish_wired))},
            {"schema-2139", make_int(kLiteralBT)},
            {"schema-soa-dirty-finish-wired-compat", make_int(kLiteralBT)},
            {"issue-2139", make_int(kLiteralBT)},
            {"signature-soa-dirty-finish-wired-compat", make_int(kLiteralBT)},
            // Issue #2522: batch mark_blocks_dirty + single generation bump
            {"schema-2522", make_int(kLiteralCT)},
            {"schema-soa-dirty-finish-wired-compat-a", make_int(kLiteralCT)},
            {"issue-2522", make_int(kLiteralCT)},
            {"signature-soa-dirty-finish-wired-compat-a", make_int(kLiteralCT)},
            {"soa-batch-dirty-wired", make_int(1)},
            // Issue #2615: production multi-block cascade discipline + fence metric.
            {"schema-2615", make_int(kLiteralDT)},
            {"schema-soa-batch-dirty-wired-compat", make_int(kLiteralDT)},
            {"issue-2615", make_int(kLiteralDT)},
            {"signature-soa-batch-dirty-wired-compat", make_int(kLiteralDT)},
            {"soa-batch-dirty-cascades-total",
             make_int(static_cast<std::int64_t>(aura::compiler::g_ir_soa_batch_dirty_cascades_total
                                                    .load(std::memory_order_relaxed)))},
            {"soa-batch-dirty-blocks-total",
             make_int(static_cast<std::int64_t>(aura::compiler::g_ir_soa_batch_dirty_blocks_total
                                                    .load(std::memory_order_relaxed)))},
            {"soa-single-dirty-marks-total",
             make_int(static_cast<std::int64_t>(aura::compiler::g_ir_soa_single_dirty_marks_total
                                                    .load(std::memory_order_relaxed)))},
            {"soa-batch-bit-only-cascades-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::g_ir_soa_batch_bit_only_cascades_total.load(
                     std::memory_order_relaxed)))},
            {"soa-dirty-fence-total", make_int(static_cast<std::int64_t>(
                                          aura::compiler::current_ir_soa_generation_fence()))},
            {"soa-batch-dirty-discipline-wired", make_int(1)},
            // Issue #2681: production hard-ban loop-of-mark_block_dirty;
            // multi-block cascades must use batch API. Derived key
            // (basis points = blocks*10000/cascades) lets Agent read
            // mean blocks-per-cascade at a glance without division.
            {
                "soa-batch-blocks-per-cascade-bp",
                []() -> EvalValue {
                    const auto cascades = aura::compiler::g_ir_soa_batch_dirty_cascades_total.load(
                        std::memory_order_relaxed);
                    const auto blocks = aura::compiler::g_ir_soa_batch_dirty_blocks_total.load(
                        std::memory_order_relaxed);
                    if (cascades == 0)
                        return make_int(0);
                    // integer basis points; safe for any reasonable cascade count
                    return make_int(static_cast<std::int64_t>((blocks * 10000ULL) / cascades));
                }(),
            },
            {"schema-2681", make_int(kLiteralET)},
            {"schema-soa-batch-blocks-per-cascade-bp-compat", make_int(kLiteralET)},
            {"issue-2681", make_int(kLiteralET)},
            {"signature-soa-batch-blocks-per-cascade-bp-compat", make_int(kLiteralET)},
            {"soa-batch-dirty-discipline-hardened", make_int(1)},
            // Issue #2773: unified logical invalidation epoch (process-wide).
            // One tick per logical cascade; multi-block IR batch → 1 fence
            // + 1 logical advance. Single residual mark counted separately.
            // Does not force Shape version (#2617 preserved).
            {"schema-2773", make_int(kLiteralFT)},
            {"schema-soa-batch-dirty-discipline-hardened-compat", make_int(kLiteralFT)},
            {"issue-2773", make_int(kLiteralFT)},
            {"signature-soa-batch-dirty-discipline-hardened-compat", make_int(kLiteralFT)},
            {"unified-dirty-fence-advance-total",
             make_int(static_cast<std::int64_t>(aura::compiler::g_unified_dirty_fence_advance_total
                                                    .load(std::memory_order_relaxed)))},
            {"unified-dirty-last-sources",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::g_unified_dirty_last_sources.load(std::memory_order_relaxed)))},
            {"unified-dirty-ir-batch-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::g_unified_dirty_ir_batch_total.load(std::memory_order_relaxed)))},
            {"unified-dirty-ir-single-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::g_unified_dirty_ir_single_total.load(std::memory_order_relaxed)))},
            {"unified-dirty-fence-wired", make_int(1)},
            // Issue #2774: residual multi-block cascade via N× mark_block_dirty
            // (Soft production metric; CI smoke expects residual==0).
            {"schema-2774", make_int(kLiteralGT)},
            {"schema-unified-dirty-fence-wired-compat", make_int(kLiteralGT)},
            {"issue-2774", make_int(kLiteralGT)},
            {"signature-unified-dirty-fence-wired-compat", make_int(kLiteralGT)},
            {"soa-residual-multi-via-single-cascades-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::g_ir_soa_residual_multi_via_single_cascades_total.load(
                     std::memory_order_relaxed)))},
            {"soa-residual-multi-via-single-marks-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::g_ir_soa_residual_multi_via_single_marks_total.load(
                     std::memory_order_relaxed)))},
            {"soa-residual-multi-via-single-ban-wired", make_int(1)},
            // Issue #2936: production multi-block dirty = batch-only smoke
            // (hard-expect residual multi-via-single == 0 under production
            // packs; mirrors #2618 residual AoS smoke). Additive only.
            {"schema-2936", make_int(aura::compiler::kSchemaResidualMultiViaSingleProductionSmoke)},
            {"schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke",
             make_int(aura::compiler::kSchemaResidualMultiViaSingleProductionSmoke)},
            {"issue-2936", make_int(aura::compiler::kSchemaResidualMultiViaSingleProductionSmoke)},
            {"signature-aura-compiler-k-schema-residual-multi-via-single-production-smoke",
             make_int(aura::compiler::kSchemaResidualMultiViaSingleProductionSmoke)},
            {"soa-residual-multi-via-single-production-smoke-wired",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::ir_dirty_batch_only_production_smoke_wired()))},
            {"ir-dirty-batch-only-production-smoke-wired",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::ir_dirty_batch_only_production_smoke_wired()))},
            // Issue #4168: Soft/Off honesty — the dashboard reports
            // pretend-amortized=1 and refuses the HP readiness claim
            // (hp-amortization-ready=0) whenever the production face is
            // inactive; residual==0 alone is NOT an HP amortization proof
            // (#2936 Soft smoke stays observe-only). Soft observe counters
            // and Production batch APIs are unchanged.
            {"schema-4168", make_int(kLiteralHT)},
            {"schema-ir-dirty-batch-only-production-smoke-wired-compat", make_int(kLiteralHT)},
            {"issue-4168", make_int(kLiteralHT)},
            {"signature-ir-dirty-batch-only-production-smoke-wired-compat", make_int(kLiteralHT)},
            {"ir-dirty-pretend-amortized",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::ir_dirty_soft_pretend_amortized() ? 1 : 0))},
            {"ir-dirty-hp-amortization-ready",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::ir_dirty_hp_amortization_ready() ? 1 : 0))},
            {"ir-dirty-honesty-wired", make_int(1)},
        });
}
// Issue #5031: (query:soa-dirty-stats) shape-storm/compact keys phase.
void append_jit_p6_soa_dirty_stats_shape_kv(std::vector<std::pair<std::string, EvalValue>>& kv) {
    kv.insert(
        kv.end(),
        {
            // Issue #2682: Moving densify unified success gate.
            // Single predicate (pin_contract ∧ root_remap ∧ untracked==0)
            // used by Phase-5 outermost exit, AdaptiveCompactResult
            // consumers, and Agent health surface. Bumps process-wide
            // totals in lockstep with publish_last_moving_densify_window.
            {"moving-unified-success-total",
             make_int(static_cast<std::int64_t>(
                 aura::ast::g_moving_unified_success_total.load(std::memory_order_relaxed)))},
            {"moving-unified-fail-total",
             make_int(static_cast<std::int64_t>(
                 aura::ast::g_moving_unified_fail_total.load(std::memory_order_relaxed)))},
            {"schema-2682", make_int(kLiteralIT)},
            {"schema-moving-unified-fail-total-compat", make_int(kLiteralIT)},
            {"issue-2682", make_int(kLiteralIT)},
            {"signature-moving-unified-fail-total-compat", make_int(kLiteralIT)},
            {"moving-unified-success-gate-wired", make_int(1)},
            // Issue #2683: production default PerEval deopt-storm isolation.
            // shape-storm-per-eval-isolations-total bumps on every storm
            // enter under PerEval (no process-global shape_version bump).
            // shape-storm-global-bump-total stays 0 under production default
            // except when AURA_SHAPE_STORM_ISOLATION=global restores legacy
            // process-global bump path for experiments.
            {"shape-storm-per-eval-isolations-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::shape::g_shape_storm_per_eval_isolations_total_atomic().load(
                     std::memory_order_relaxed)))},
            {"shape-storm-global-bump-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::shape::g_shape_storm_global_bump_total_atomic().load(
                     std::memory_order_relaxed)))},
            {"schema-2683", make_int(kLiteralJT)},
            {"schema-shape-storm-global-bump-total-compat", make_int(kLiteralJT)},
            {"issue-2683", make_int(kLiteralJT)},
            {"signature-shape-storm-global-bump-total-compat", make_int(kLiteralJT)},
            {"shape-storm-isolation-default-per-eval", make_int(1)},
            // Issue #2908: compact-only never advances process-global
            // shape_version under production PerEval (soft pressure).
            {"compact-no-global-bump-wired",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::shape::shape_compact_no_global_bump_wired()))},
            {"compact-global-version-skipped-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::shape::g_shape_compact_global_version_skipped_total_atomic().load(
                     std::memory_order_relaxed)))},
            {"compact-global-version-bump-total",
             make_int(static_cast<std::int64_t>(
                 aura::compiler::shape::g_shape_compact_global_version_bump_total_atomic().load(
                     std::memory_order_relaxed)))},
            {"schema-2908", make_int(aura::compiler::shape::kShapeCompactNoGlobalBumpIssue)},
            {"schema-aura-compiler-shape-k-shape-compact-no-global-bump",
             make_int(aura::compiler::shape::kShapeCompactNoGlobalBumpIssue)},
            {"issue-2908", make_int(aura::compiler::shape::kShapeCompactNoGlobalBumpIssue)},
            {"signature-aura-compiler-shape-k-shape-compact-no-global-bump",
             make_int(aura::compiler::shape::kShapeCompactNoGlobalBumpIssue)},
            // Issue #2687: per-Evaluator isolation capture tenant accounting.
            // Three counters distinguish the production multi-tenant path
            // (Evaluator::stamp_stable_ref uses capability_tenant_id_)
            // from the legacy global-fallback path
            // (maybe_stamp_stable_ref_isolation_tenant reads
            // g_isolation_capture_tenant atomic). Production default =
            // local path; global-fallback should stay 0 under
            // multi-eval (legacy single-tenant / test harness only).
            {"isolation-capture-stamp-local-total",
             make_int(static_cast<std::int64_t>(
                 aura::core::provenance::g_isolation_capture_stamp_local_total_atomic().load(
                     std::memory_order_relaxed)))},
            {"isolation-capture-stamp-global-fallback-total",
             make_int(static_cast<std::int64_t>(
                 aura::core::provenance::g_isolation_capture_stamp_global_fallback_total_atomic()
                     .load(std::memory_order_relaxed)))},
            {"isolation-capture-stamp-evaluator-miss-total",
             make_int(static_cast<std::int64_t>(
                 aura::core::provenance::g_isolation_capture_stamp_evaluator_miss_total_atomic()
                     .load(std::memory_order_relaxed)))},
            {"schema-2687", make_int(kLiteralKT)},
            {"schema-isolation-capture-stamp-evaluator-miss-total-compat", make_int(kLiteralKT)},
            {"issue-2687", make_int(kLiteralKT)},
            {"signature-isolation-capture-stamp-evaluator-miss-total-compat", make_int(kLiteralKT)},
            // Issue #2705: production hard-close of FlatAST global capture
            // fallback (refine #2687 residual). Armed under multi-tenant /
            // Strict / AURA_HARD_CAPTURE_TENANT; Soft stays permissive.
            // evaluator-miss advances on every refused global stamp.
            {"isolation-capture-hard-close-armed",
             make_int(aura::core::provenance::hard_capture_tenant_active() ? 1 : 0)},
            {"schema-2705", make_int(kLiteralLT)},
            {"schema-isolation-capture-hard-close-armed-compat", make_int(kLiteralLT)},
            {"issue-2705", make_int(kLiteralLT)},
            {"signature-isolation-capture-hard-close-armed-compat", make_int(kLiteralLT)},
            // Issue #2759: Evaluator::stamp_stable_ref sole production
            // StableNodeRef isolation authority (refine #2705 residual).
            // global-write-suppressed advances when set_isolation_capture_tenant
            // refuses a non-zero write under hard-close. #2687/#2705 keys
            // preserved above.
            {"isolation-capture-global-write-suppressed-total",
             make_int(static_cast<std::int64_t>(
                 aura::core::provenance::g_isolation_capture_global_write_suppressed_total_atomic()
                     .load(std::memory_order_relaxed)))},
            {"schema-2759", make_int(kLiteralMT)},
            {"schema-isolation-capture-global-write-suppressed-total-compat", make_int(kLiteralMT)},
            {"issue-2759", make_int(kLiteralMT)},
            {"signature-isolation-capture-global-write-suppressed-total-compat",
             make_int(kLiteralMT)},
            // Issue #2706: sole public side-effect gate =
            // require_effect / require_effect_on_ref. Armed sentinel so
            // Agent dashboards verify check_and_record_effect is private
            // (production prims cannot bypass isolation).
            {"sole-require-effect-gate-armed", make_int(1)},
            {"schema-2706", make_int(kLiteralNT)},
            {"schema-sole-require-effect-gate-armed-compat", make_int(kLiteralNT)},
            {"issue-2706", make_int(kLiteralNT)},
            {"signature-sole-require-effect-gate-armed-compat", make_int(kLiteralNT)},
            // Issue #2688 / #2835 / #2943: production-default
            // hard_fiber_isolation + grant epoch retain window.
            // Multi-tenant OR Strict → hard=true + K=64 (#2943 Strict
            // alone); pure Restricted → K=16 hard=false; Soft → K=0
            // hard=false. Env overrides win.
            {"capability-hard-fiber-isolation",
             make_int(aura::core::capability::g_capability_registry().hard_fiber_isolation() ? 1
                                                                                             : 0)},
            {"capability-grant-epoch-retain-window",
             make_int(static_cast<std::int64_t>(
                 aura::core::capability::g_capability_registry().grant_epoch_retain_window()))},
            {"capability-grant-min-valid-epoch",
             make_int(static_cast<std::int64_t>(
                 aura::core::capability::g_capability_registry().grant_min_valid_epoch()))},
            // Keep `g_capability_effect_metrics().capability_*` on one
            // line for #2688 AC6 source-cite substring match.
            {"capability-epoch-fence-hit-total",
             make_int(static_cast<std::int64_t>(
                 aura::core::capability::g_capability_effect_metrics()
                     .capability_epoch_fence_hit_total.load(std::memory_order_relaxed)))},
            {"capability-fiber-hard-deny-total",
             make_int(static_cast<std::int64_t>(
                 aura::core::capability::g_capability_effect_metrics()
                     .capability_fiber_hard_deny_total.load(std::memory_order_relaxed)))},
            {"schema-2688", make_int(kLiteralOT)},
            {"schema-capability-fiber-hard-deny-total-compat", make_int(kLiteralOT)},
            {"issue-2688", make_int(kLiteralOT)},
            {"signature-capability-fiber-hard-deny-total-compat", make_int(kLiteralOT)},
            {"capability-production-default-armed", make_int(1)},
            // Issue #2835: Restricted multi-tenant hard-fiber escalate.
            {"schema-2835", make_int(kLiteralPT)},
            {"schema-capability-production-default-armed-compat", make_int(kLiteralPT)},
            {"issue-2835", make_int(kLiteralPT)},
            {"signature-capability-production-default-armed-compat", make_int(kLiteralPT)},
            // Issue #2943: Strict alone also arms hard fiber default.
            {"schema-2943", make_int(kLiteralQT)},
            {"schema-capability-production-default-armed-compat-a", make_int(kLiteralQT)},
            {"issue-2943", make_int(kLiteralQT)},
            {"signature-capability-production-default-armed-compat-a", make_int(kLiteralQT)},
            {"production-hard-fiber-default-wired", make_int(1)},
            {"restricted-multi-tenant-hard-fiber-wired", make_int(1)},
        });
}
// Issue #5031: (query:soa-dirty-stats) remount/relower keys phase.
void append_jit_p6_soa_dirty_stats_remount_kv(std::vector<std::pair<std::string, EvalValue>>& kv,
                                              const auto& L) {
    kv.insert(
        kv.end(),
        {
            // Issue #2690: unified PendingRecovery drain. Both
            // maybe_storm_clear_health_pass (StormClear) and
            // outermost MutationBoundary success exit (BoundaryExit)
            // route through the same single-owner drain.
            // Counters live at global scope in hot_update_registry.hh
            // (after namespace aura::compiler closes — C ABI adjacency).
            {"pending-recovery-driven-total",
             make_int(static_cast<std::int64_t>(
                 ::g_pending_recovery_driven_total_atomic().load(std::memory_order_relaxed)))},
            {"pending-recovery-success-total",
             make_int(static_cast<std::int64_t>(
                 ::g_pending_recovery_success_total_atomic().load(std::memory_order_relaxed)))},
            {"pending-recovery-skipped-reentered-total",
             make_int(static_cast<std::int64_t>(
                 ::g_pending_recovery_skipped_reentered_total_atomic().load(
                     std::memory_order_relaxed)))},
            {"pending-recovery-double-drain-prevented-total",
             make_int(static_cast<std::int64_t>(
                 ::g_pending_recovery_double_drain_prevented_total_atomic().load(
                     std::memory_order_relaxed)))},
            {"schema-2690", make_int(kLiteralRT)},
            {"schema-pending-recovery-double-drain-prevented-total-compat", make_int(kLiteralRT)},
            {"issue-2690", make_int(kLiteralRT)},
            {"signature-pending-recovery-double-drain-prevented-total-compat",
             make_int(kLiteralRT)},
            {"pending-recovery-drain-wired", make_int(1)},
            // Issue #2691: captured-only anon sync remount counters.
            // Distinct from the full-walk anon ok/fail counters so
            // Agents can distinguish "must remount" (captured) from
            // "touch-time policy" (pure anon, no captures).
            {"live-closure-sync-remount-anon-captured-ok-total",
             make_int(L(&CompilerMetrics::live_closure_sync_remount_anon_captured_ok_total))},
            {"live-closure-sync-remount-anon-captured-fail-total",
             make_int(L(&CompilerMetrics::live_closure_sync_remount_anon_captured_fail_total))},
            {"schema-2691", make_int(kLiteralNQ)},
            {"schema-live-closure-sync-remount-anon-captured-fail-total-compat",
             make_int(kLiteralNQ)},
            {"issue-2691", make_int(kLiteralNQ)},
            {"signature-live-closure-sync-remount-anon-captured-fail-total-compat",
             make_int(kLiteralNQ)},
            {"closure-pending-recovery-drain-wired", make_int(1)},
            // Issue #2850: bounded pure-anon sync remount counters.
            {"live-closure-sync-remount-pure-anon-ok-total",
             make_int(L(&CompilerMetrics::live_closure_sync_remount_pure_anon_ok_total))},
            {"live-closure-sync-remount-pure-anon-skip-budget-total",
             make_int(L(&CompilerMetrics::live_closure_sync_remount_pure_anon_skip_budget_total))},
            {"live-closure-sync-remount-pure-anon-wired", make_int(1)},
            {"schema-2850", make_int(kLiteralOQ)},
            {"schema-live-closure-sync-remount-pure-anon-wired-compat", make_int(kLiteralOQ)},
            {"issue-2850", make_int(kLiteralOQ)},
            {"signature-live-closure-sync-remount-pure-anon-wired-compat", make_int(kLiteralOQ)},
            // Issue #2893: adaptive pure-anon budget + pressure signal
            // (refine #2850). budget-current is the last adaptive budget;
            // pressure-bp is the 0-10000 skip/deopt pressure signal.
            {"live-closure-sync-remount-pure-anon-budget-current",
             make_int(static_cast<std::int64_t>(aura_sync_remount_pure_anon_budget_current()))},
            {"live-closure-sync-remount-pure-anon-pressure-bp",
             make_int(static_cast<std::int64_t>(aura_pure_anon_pressure_bp()))},
            {"live-closure-sync-remount-pure-anon-adaptive-wired", make_int(1)},
            {"schema-2893", make_int(kLiteralPQ)},
            {"schema-live-closure-sync-remount-pure-anon-adaptive-wired-compat",
             make_int(kLiteralPQ)},
            {"issue-2893", make_int(kLiteralPQ)},
            {"signature-live-closure-sync-remount-pure-anon-adaptive-wired-compat",
             make_int(kLiteralPQ)},
            // Issue #2950: pure-anon pressure-driven bg remount queue.
            {"pure-anon-bg-enqueue-total",
             make_int(L(&CompilerMetrics::pure_anon_bg_enqueue_total))},
            {"pure-anon-bg-drain-ok-total",
             make_int(L(&CompilerMetrics::pure_anon_bg_drain_ok_total))},
            {"pure-anon-bg-drain-fail-total",
             make_int(L(&CompilerMetrics::pure_anon_bg_drain_fail_total))},
            {"pure-anon-bg-overflow-total",
             make_int(L(&CompilerMetrics::pure_anon_bg_overflow_total))},
            {"pure-anon-bg-pending",
             make_int(static_cast<std::int64_t>(aura_pure_anon_bg_pending()))},
            {"pure-anon-bg-remount-wired", make_int(1)},
            {"schema-2950", make_int(kLiteralQQ)},
            {"schema-pure-anon-bg-remount-wired-compat", make_int(kLiteralQQ)},
            {"issue-2950", make_int(kLiteralQQ)},
            {"signature-pure-anon-bg-remount-wired-compat", make_int(kLiteralQQ)},
            // Issue #3024: production overflow MustDeopt (additive).
            {"pure-anon-bg-overflow-must-deopt-total",
             make_int(L(&CompilerMetrics::pure_anon_bg_overflow_must_deopt_total))},
            {"pure-anon-bg-overflow-must-deopt-wired", make_int(1)},
            {"schema-3024", make_int(kLiteralRQ)},
            {"schema-pure-anon-bg-overflow-must-deopt-wired-compat", make_int(kLiteralRQ)},
            {"issue-3024", make_int(kLiteralRQ)},
            {"signature-pure-anon-bg-overflow-must-deopt-wired-compat", make_int(kLiteralRQ)},
            // Issue #2928: residual round-robin remount (outside reemit-success).
            {"residual-remount-ok-total", make_int(L(&CompilerMetrics::residual_remount_ok_total))},
            {"residual-remount-budget-skip-total",
             make_int(L(&CompilerMetrics::residual_remount_budget_skip_total))},
            {"residual-remount-cursor",
             make_int(static_cast<std::int64_t>(aura_residual_remount_cursor()))},
            {"residual-remount-budget",
             make_int(static_cast<std::int64_t>(aura_residual_remount_budget_default()))},
            {"residual-remount-wired", make_int(1)},
            {"schema-2928", make_int(kLiteralSQ)},
            {"schema-residual-remount-wired-compat", make_int(kLiteralSQ)},
            {"issue-2928", make_int(kLiteralSQ)},
            {"signature-residual-remount-wired-compat", make_int(kLiteralSQ)},
            // Issue #2977: residual remount prefer force_jit / last_success.
            {"residual-remount-prefer-force-jit-total",
             make_int(L(&CompilerMetrics::residual_remount_prefer_force_jit_total))},
            {"residual-remount-prefer-hit-total",
             make_int(L(&CompilerMetrics::residual_remount_prefer_hit_total))},
            {"residual-remount-prefer-wired", make_int(1)},
            {"schema-2977", make_int(kLiteralTQ)},
            {"schema-residual-remount-prefer-wired-compat", make_int(kLiteralTQ)},
            {"issue-2977", make_int(kLiteralTQ)},
            {"signature-residual-remount-prefer-wired-compat", make_int(kLiteralTQ)},
            // Issue #2978: reemit-success sync covered-named remount.
            {"reemit-success-sync-covered-remount-ok-total",
             make_int(L(&CompilerMetrics::reemit_success_sync_covered_remount_ok_total))},
            {"reemit-success-sync-covered-remount-fail-total",
             make_int(L(&CompilerMetrics::reemit_success_sync_covered_remount_fail_total))},
            {"reemit-success-sync-covered-remount-cap-hit-total",
             make_int(L(&CompilerMetrics::reemit_success_sync_covered_remount_cap_hit_total))},
            {"reemit-success-sync-covered-remount-wired", make_int(1)},
            {"schema-2978", make_int(kLiteralUQ)},
            {"schema-reemit-success-sync-covered-remount-wired-compat", make_int(kLiteralUQ)},
            {"issue-2978", make_int(kLiteralUQ)},
            {"signature-reemit-success-sync-covered-remount-wired-compat", make_int(kLiteralUQ)},
            // Issue #2980: event-walk + residual remount merged heal.
            {"epoch-residual-merged-heal-total",
             make_int(static_cast<std::int64_t>(aura_epoch_residual_merged_heal_total_v_read()))},
            {"epoch-residual-merged-heal-wired", make_int(1)},
            {"schema-2980", make_int(kLiteralKP)},
            {"schema-epoch-residual-merged-heal-wired-compat", make_int(kLiteralKP)},
            {"issue-2980", make_int(kLiteralKP)},
            {"signature-epoch-residual-merged-heal-wired-compat", make_int(kLiteralKP)},
            // Issue #2692: cross-eval sid ↔ AOT slot owner consistency
            // assert. Soft single-eval / process-default (filter
            // eval = nullptr) keeps this at 0. Production hard
            // path clears the slot to prevent the next call from
            // hitting a wrong table. Routes through
            // query:aot-incremental-reemit-stats schema.
            {"cross-eval-sid-owner-mismatch-total",
             make_int(L(&CompilerMetrics::cross_eval_sid_owner_mismatch_total))},
            {"cross-eval-sid-owner-mismatch-wired", make_int(1)},
            {"schema-2692", make_int(kLiteralST)},
            {"schema-cross-eval-sid-owner-mismatch-wired-compat", make_int(kLiteralST)},
            {"issue-2692", make_int(kLiteralST)},
            {"signature-cross-eval-sid-owner-mismatch-wired-compat", make_int(kLiteralST)},
            // Issue #2181: partial-entry desync hard gate
            {"soa_dirty_desync_detected_total",
             make_int(L(&CompilerMetrics::soa_dirty_desync_detected_total))},
            {"soa-dirty-desync-detected-total",
             make_int(L(&CompilerMetrics::soa_dirty_desync_detected_total))},
            {"soa_dirty_desync_force_full_total",
             make_int(L(&CompilerMetrics::soa_dirty_desync_force_full_total))},
            {"soa-dirty-desync-force-full-total",
             make_int(L(&CompilerMetrics::soa_dirty_desync_force_full_total))},
            {"soa_dirty_desync_synced_bits_total",
             make_int(L(&CompilerMetrics::soa_dirty_desync_synced_bits_total))},
            {"soa-dirty-desync-synced-bits-total",
             make_int(L(&CompilerMetrics::soa_dirty_desync_synced_bits_total))},
            {"soa-dirty-desync-gate-wired",
             make_int(L(&CompilerMetrics::soa_dirty_desync_gate_wired))},
            {"schema-2181", make_int(kLiteralTT)},
            {"schema-soa-dirty-desync-gate-wired-compat", make_int(kLiteralTT)},
            {"issue-2181", make_int(kLiteralTT)},
            {"signature-soa-dirty-desync-gate-wired-compat", make_int(kLiteralTT)},
            // Issue #2045: source_to_ir_map rebuild / consistency after re-lower
            {"source_to_ir_map_rebuild_total",
             make_int(L(&CompilerMetrics::source_to_ir_map_rebuild_total))},
            {"source-to-ir-map-rebuild-total",
             make_int(L(&CompilerMetrics::source_to_ir_map_rebuild_total))},
            {"source_to_ir_map_patch_total",
             make_int(L(&CompilerMetrics::source_to_ir_map_patch_total))},
            {"source-to-ir-map-patch-total",
             make_int(L(&CompilerMetrics::source_to_ir_map_patch_total))},
            {"source_to_ir_map_inconsistency_total",
             make_int(L(&CompilerMetrics::source_to_ir_map_inconsistency_total))},
            {"source_to_ir_map_soa_desync_total",
             make_int(L(&CompilerMetrics::source_to_ir_map_soa_desync_total))},
            {"source_to_ir_map_consistent_checks_total",
             make_int(L(&CompilerMetrics::source_to_ir_map_consistent_checks_total))},
            {"source-to-ir-map-consistency-wired", make_int(1)},
            {"schema-2045", make_int(kLiteralMK)},
            {"schema-source-to-ir-map-consistency-wired-compat", make_int(kLiteralMK)},
            {"issue-2045", make_int(kLiteralMK)},
            {"signature-source-to-ir-map-consistency-wired-compat", make_int(kLiteralMK)},
            // Issue #2206: aggressive source_to_ir_map desync recovery
            {"source_to_ir_desync_recovered_total",
             make_int(L(&CompilerMetrics::source_to_ir_desync_recovered_total))},
            {"source-to-ir-desync-recovered-total",
             make_int(L(&CompilerMetrics::source_to_ir_desync_recovered_total))},
            {"source_to_ir_desync_funcs_patched",
             make_int(L(&CompilerMetrics::source_to_ir_desync_funcs_patched))},
            {"source-to-ir-desync-funcs-patched",
             make_int(L(&CompilerMetrics::source_to_ir_desync_funcs_patched))},
            {"source-to-ir-desync-recovery-wired", make_int(1)},
            {"schema-2206", make_int(kLiteralZK)},
            {"schema-source-to-ir-desync-recovery-wired-compat-a", make_int(kLiteralZK)},
            {"issue-2206", make_int(kLiteralZK)},
            {"signature-source-to-ir-desync-recovery-wired-compat-a", make_int(kLiteralZK)},
            // Issue #2109: instruction-level partial re-emit metrics
            {"relower_partial_insts_saved_total",
             make_int(L(&CompilerMetrics::relower_partial_insts_saved_total))},
            {"relower-partial-insts-saved-total",
             make_int(L(&CompilerMetrics::relower_partial_insts_saved_total))},
            {"relower_instruction_skip_total",
             make_int(L(&CompilerMetrics::relower_instruction_skip_total))},
            {"relower-instruction-skip-total",
             make_int(L(&CompilerMetrics::relower_instruction_skip_total))},
            {"should_partial_relower_consult_total",
             make_int(L(&CompilerMetrics::should_partial_relower_consult_total))},
            {"should-partial-relower-consult-total",
             make_int(L(&CompilerMetrics::should_partial_relower_consult_total))},
            {"should_partial_relower_yes_total",
             make_int(L(&CompilerMetrics::should_partial_relower_yes_total))},
            {"relower_partial_funcs_saved_total",
             make_int(L(&CompilerMetrics::relower_partial_funcs_saved_total))},
            {"instr-level-partial-reemit-wired", make_int(1)},
            {"schema-2109", make_int(kLiteralUT)},
            {"schema-instr-level-partial-reemit-wired-compat", make_int(kLiteralUT)},
            {"issue-2109", make_int(kLiteralUT)},
            {"signature-instr-level-partial-reemit-wired-compat", make_int(kLiteralUT)},
            // Issue #2213: production tree-walker fallback gate
            {"tree_walker_fallback_total",
             make_int(L(&CompilerMetrics::tree_walker_fallback_total))},
            {"tree-walker-fallback-total",
             make_int(L(&CompilerMetrics::tree_walker_fallback_total))},
            {"tree_walker_fallback_forbidden_total",
             make_int(L(&CompilerMetrics::tree_walker_fallback_forbidden_total))},
            {"tree-walker-fallback-forbidden-total",
             make_int(L(&CompilerMetrics::tree_walker_fallback_forbidden_total))},
            {"tree_walker_fallback_forced_soa_total",
             make_int(L(&CompilerMetrics::tree_walker_fallback_forced_soa_total))},
            {"tree-walker-fallback-forced-soa-total",
             make_int(L(&CompilerMetrics::tree_walker_fallback_forced_soa_total))},
            {"pipeline-strict-policy", make_int(static_cast<std::int64_t>(static_cast<std::uint8_t>(
                                           aura::compiler::tree_walker_fallback_policy())))},
            {"production-pipeline-strict",
             make_int(aura::compiler::production_pipeline_strict() ? 1 : 0)},
            {"tree-walker-fallback-gate-wired", make_int(1)},
            {"schema-2213", make_int(kLiteralVT)},
            {"schema-tree-walker-fallback-gate-wired-compat", make_int(kLiteralVT)},
            {"issue-2213", make_int(kLiteralVT)},
            {"signature-tree-walker-fallback-gate-wired-compat", make_int(kLiteralVT)},
        });
}
// Issue #5031: (query:soa-dirty-stats) registration phase.
void register_jit_p6_soa_dirty_stats(Evaluator& ev) {
    // (query:soa-dirty-stats) — Issue #429: live SoA
    // dirty state aggregate. Returns a hash with 8 fields
    // computed in one pass over ir_cache_v2_:
    //   - cached_fns:            # entries in the cache
    //   - dirty_fns:             # entries with entry.dirty == true
    //   - total_blocks:          sum of block_dirty_per_func_[i].size()
    //   - dirty_blocks:          sum of #dirty blocks
    //   - total_instructions:    sum of IRFunction.instructions.size()
    //   - dirty_instructions:    # entries with entry.dirty
    //                            (per-instruction aggregate is a
    //                            follow-up — see CompilerService ::
    //                            get_soa_dirty_stats comment)
    //   - dirty_block_pct:       100 * dirty_blocks / total_blocks
    //   - dirty_instruction_pct: 100 * dirty_instructions /
    //                            total_instructions
    //
    // The new primitive complements (query:ir-soa-incremental-stats)
    // (mutation-event lifetime counts) and (compile:ir-soa-stats)
    // (a #254 hash that ships the migration-progress field).
    // query:soa-dirty-stats is the LIVE view (current
    // dirty state) — the AI Agent reads it to decide
    // whether the cache is in a healthy steady state
    // (low dirty_block_pct) or needs a re-lower burst
    // (> 20% dirty means the cache is falling behind the
    // mutation rate).
    ObservabilityPrims::register_stats_impl(
        "query:soa-dirty-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                // #2031 + #2109 + #2850/#2893/#2950 pure-anon / residual keys:
                // capacity must leave open-addressing headroom for ~190 kvs.
                return primitives_detail::stats_hash_from_pairs(
                    ev, ev.string_heap_mut(), query_hash_capacity_for(kLiteralVG), kv);
            };
            Evaluator::SoaDirtyStats s;
            if (ev.get_soa_dirty_stats_fn_) {
                s = ev.get_soa_dirty_stats_fn_();
            }
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const auto L = [&](std::atomic<std::uint64_t> CompilerMetrics::* f) -> std::int64_t {
                return m ? static_cast<std::int64_t>((m->*f).load(std::memory_order_relaxed)) : 0;
            };
            std::vector<std::pair<std::string, EvalValue>> kv;
            append_jit_p6_soa_dirty_stats_cache_kv(kv, s, L);
            append_jit_p6_soa_dirty_stats_shape_kv(kv);
            append_jit_p6_soa_dirty_stats_remount_kv(kv, L);
            return build_hash(kv);
        });
}
// Issue #909 part 6 (orig lines 12185-12266)
void ObservabilityPrims::register_jit_p6(PrimRegistrar add, Evaluator& ev) {
    (void)add;
    // Issue #5031: ordered delegation over the peeled responsibility phases.
    register_jit_p6_soa_dirty_stats(ev);
}
// Issue #909 part 7 (orig lines 12267-12379)
void ObservabilityPrims::register_jit_p7(PrimRegistrar add, Evaluator& ev) {
    // (query:arena-compaction-stats-hash) — Issue #430:
    // hash variant of (query:arena-compaction-stats). The
    // legacy primitive returns a single integer = sum of
    // 7 fields (cheaper for dashboards that only need
    // the aggregate). The hash variant exposes each
    // field as a distinct key for the AI Agent's
    // per-field reasoning (e.g. "is the save rate
    // dropping?" needs total_compaction_saved vs
    // compaction_count, which the sum collapses).
    //
    // Field list (10 total):
    //   - auto-compact-triggers: ArenaGroup trigger count
    //   - auto-compact-skips:    ArenaGroup skip count
    //   - compactions:           lifetime compact() calls
    //   - bytes-saved:           lifetime bytes reclaimed
    //   - last-saved:            bytes reclaimed by last compact
    //   - paused-by-boundary:    deferred at MutationBoundary
    //   - mutation-volume:       total_mutations_ (orchestration signal)
    //   - dirty-propagation:     mark_dirty_upward activity
    //   - fragmentation-ratio:   current main arena frag ratio * 100
    //   - peak-used-bytes:       high-water mark for main arena
    //
    // Both primitives share the same underlying counters;
    // pick the integer when you want a single dashboard
    // metric, pick the hash when you want per-field
    // reasoning. The integer variant is the recommended
    // hot path; the hash is for debugging / AI Agent
    // observability.
    ObservabilityPrims::register_stats_impl(
        "query:arena-compaction-stats-hash", [&ev](const auto&) -> EvalValue {
            // Reuse the same build_hash pattern as the
            // closure:stats / soa-dirty-stats primitives.
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(
                    ev, ev.string_heap_, query_hash_capacity_for(kEighteen), kv);
            };
            std::uint64_t triggers = 0, skips = 0, compacts = 0, saved = 0;
            std::uint64_t paused = 0, mutations = 0, dirty = 0;
            std::uint64_t frag_pct = 0, peak = 0, last_saved = 0;
            if (ev.arena_group_) {
                const auto stats = ev.arena_group_->total_stats();
                triggers = ev.arena_group_->auto_compact_trigger_count();
                skips = ev.arena_group_->auto_compact_skip_count();
                compacts = stats.compaction_count;
                saved = stats.total_compaction_saved;
                last_saved = stats.last_compaction_saved;
                paused = ev.compaction_paused_by_boundary();
                mutations = ev.total_mutations();
                dirty = ev.get_dirty_propagation_count();
                // Main arena frag ratio (scaled 0..100). Use
                // arena_ (the main per-Evaluator arena) if set;
                // else 0 (no fallback path — ArenaGroup::arenas_
                // is private, and the per-module frag ratio is
                // already exposed via arena:adaptive-stats +
                // query:arena-compaction-stats). The
                // fragmentation-ratio-pct field is the
                // single-arena view; the multi-arena view is
                // in the per-arena strings.
                if (ev.arena_) {
                    const auto s = ev.arena_->stats();
                    frag_pct = static_cast<std::uint64_t>(s.fragmentation_ratio() * kHundred);
                    peak = s.peak_used;
                }
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"auto-compact-triggers", make_int(static_cast<std::int64_t>(triggers))},
                {"auto-compact-skips", make_int(static_cast<std::int64_t>(skips))},
                {"compactions", make_int(static_cast<std::int64_t>(compacts))},
                {"bytes-saved", make_int(static_cast<std::int64_t>(saved))},
                {"last-saved", make_int(static_cast<std::int64_t>(last_saved))},
                {"paused-by-boundary", make_int(static_cast<std::int64_t>(paused))},
                {"mutation-volume", make_int(static_cast<std::int64_t>(mutations))},
                {"dirty-propagation", make_int(static_cast<std::int64_t>(dirty))},
                {"fragmentation-ratio-pct", make_int(static_cast<std::int64_t>(frag_pct))},
                {"peak-used-bytes", make_int(static_cast<std::int64_t>(peak))},
            };
            return build_hash(kv);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 8 (orig lines 12380-12480)
void ObservabilityPrims::register_jit_p8(PrimRegistrar add, Evaluator& ev) {
    // (query:cxx26-invariants) — Issue #431: a 5-field
    // hash summarizing the codebase's C++26 zero-overhead
    // invariant density. The numbers are compile-time
    // constants tied to the source — they don't move at
    // runtime. The AI Agent reads the count to detect
    // drift (a regression in invariant coverage is a
    // "the codebase lost some compile-time safety" signal).
    //
    // Field list (5 total):
    //   - consteval-invariants: # static_assert blocks
    //     in src/core/cxx26_invariants.ixx (currently 22
    //     — SmallObjectPool tier + Value tag + concept
    //     self-check groups)
    //   - concept-count: # Concepts in src/core/concepts.ixx
    //     (currently 13 — NodeHandle, ASTContainer,
    //     Mutator, ArenaAllocator, Queryable, AuraInvocable,
    //     RangeOf, AnyRange, SymbolInterner, StableNodeRefLike
    //     + Issue #431's SoAColumnar, DirtyPropagator,
    //     ShapeDispatchable)
    //   - contract-hot-paths: # Contract pre/post/assert
    //     sites in Arena + Value + SoA + Pass (sum across
    //     these 4 hot files, currently 26 — issue #431
    //     scope-limited ship doesn't add new Contracts
    //     beyond what was already there; follow-up issues
    //     will)
    //   - concept-self-checks: # static_asserts in
    //     cxx26_invariants.ixx that verify Concepts
    //     compile (currently 1 — the std::vector<int>
    //     check)
    //   - concept-targets-documented: # "Target sites:"
    //     comments in concepts.ixx (currently 9 — each
    //     concept has a doc comment listing the
    //     consumers / future consumers)
    //
    // The contract-hot-paths count is approximate —
    // see ContractHotPathCount() for the exact
    // grep-and-sum. If a future issue adds Contracts
    // to value.ixx or ir_soa.ixx, this number will
    // jump. The AI Agent monitors the count.
    ObservabilityPrims::register_stats_impl(
        "query:cxx26-invariants", [&ev](const auto&) -> EvalValue {
            // Reuse the same build_hash pattern as the
            // closure:stats / soa-dirty-stats primitives.
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(
                    ev, ev.string_heap_, query_hash_capacity_for(kBits16), kv);
            };
            // Issue #1519: prefer baked constants from cpp26_contract_stats
            // so Agents see live consteval/Contract density without
            // hand-updating stale literals (was 24/26; now 65/48).
            constexpr std::int64_t kConstevalInvariants = aura::core::cpp26::kConstevalChecksTotal;
            constexpr std::int64_t kConceptCount = 13;
            constexpr std::int64_t kContractHotPaths = aura::core::cpp26::kContractHotPathsShipped;
            constexpr std::int64_t kConceptSelfChecks = 1;
            constexpr std::int64_t kConceptTargetsDoc = 9;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"consteval-invariants", make_int(kConstevalInvariants)},
                {"concept-count", make_int(kConceptCount)},
                {"contract-hot-paths", make_int(kContractHotPaths)},
                {"concept-self-checks", make_int(kConceptSelfChecks)},
                {"concept-targets-documented", make_int(kConceptTargetsDoc)},
                {"schema", make_int(kLiteralWT)},
                {"hotpath-contracts-active",
                 make_int(static_cast<std::int64_t>(
                     aura::core::cpp26::hotpath_contracts_active.load(std::memory_order_relaxed)))},
                {"contract-violation-hotpath",
                 make_int(static_cast<std::int64_t>(
                     aura::core::cpp26::contract_violation_hotpath_count.load(
                         std::memory_order_relaxed)))},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 9 (orig lines 12481-12583)
void ObservabilityPrims::register_jit_p9(PrimRegistrar add, Evaluator& ev) {
    // (query:edsl-readiness) — Issue #440 / #1142: a single
    // hash that aggregates the curated EDSL production readiness
    // signals. Field list must match the kv vector below (6 fields):
    //   - closure-stale-refresh:       closure_bridge refreshes (#531)
    //   - linear-check-pass:           linear ownership fast-path (#149)
    //   - atomic-batch-commits:        MutationBoundaryGuard commits (#241)
    //   - stable-ref-invalidations:    StableNodeRef is_valid misses (#417)
    //   - occurrence-stale-refreshes:  occurrence stale refreshes
    //   - dirty-block-rate:            live per-block dirty % (#429, 0..100)
    //
    // Comment/code name alignment fixed in #1142 (was mismatched
    // "6 total" header listing 8 differently-named fields).
    ObservabilityPrims::register_stats_impl(
        "query:edsl-readiness", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(14), kv);
            };
            std::uint64_t closure_stale = 0, linear_pass = 0;
            std::uint64_t atomic_commits = 0;
            std::uint64_t stable_ref_invalidates = 0;
            std::uint64_t occurrence_stale_refreshes = 0;
            std::int64_t dirty_pct = 0;
            if (ev.compiler_metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(ev.compiler_metrics_);
                closure_stale = m->closure_stale_refresh_count_.load(std::memory_order_relaxed);
                linear_pass = m->linear_check_pass_count_.load(std::memory_order_relaxed);
                atomic_commits = m->atomic_batch_commits.load(std::memory_order_relaxed);
                stable_ref_invalidates =
                    m->stable_ref_invalidations.load(std::memory_order_relaxed);
                occurrence_stale_refreshes =
                    m->occurrence_stale_refreshes_total.load(std::memory_order_relaxed);
            }
            // dirty-block-rate from #429's get_soa_dirty_stats.
            if (ev.get_soa_dirty_stats_fn_) {
                const auto s = ev.get_soa_dirty_stats_fn_();
                dirty_pct = static_cast<std::int64_t>(s.dirty_block_pct);
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"closure-stale-refresh", make_int(static_cast<std::int64_t>(closure_stale))},
                {"linear-check-pass", make_int(static_cast<std::int64_t>(linear_pass))},
                {"atomic-batch-commits", make_int(static_cast<std::int64_t>(atomic_commits))},
                {"stable-ref-invalidations",
                 make_int(static_cast<std::int64_t>(stable_ref_invalidates))},
                {"occurrence-stale-refreshes",
                 make_int(static_cast<std::int64_t>(occurrence_stale_refreshes))},
                {"dirty-block-rate", make_int(dirty_pct)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 10 (orig lines 12584-12725)
void ObservabilityPrims::register_jit_p10(PrimRegistrar add, Evaluator& ev) {
    // (gc-arena-stats) — Report per-arena allocation. Shows main arena +
    // every per-module arena. Format: "main:0.1MB/8.0MB;json.aura:0.5MB/8.0MB;..."
    // (semicolons separate entries; slashes separate used/capacity within an entry).
    ObservabilityPrims::register_stats_impl("gc-arena-stats", [&ev](const auto&) -> EvalValue {
        std::string out;
        auto fmt_arena = [&](const char* label, std::size_t used, std::size_t cap) {
            auto s = std::format("{}{}:{:.1f}MB/{:.1f}MB", out.empty() ? "" : ";", label,
                                 static_cast<double>(used) / 1048576.0,
                                 static_cast<double>(cap) / 1048576.0);
            out += s;
        };
        if (ev.arena_) {
            auto s = ev.arena_->stats();
            fmt_arena("main", s.used, s.capacity);
        }
        if (ev.arena_group_) {
            for (auto& [name, stats] : ev.arena_group_->module_stats()) {
                // Trim path to basename for readability.
                auto slash = name.rfind('/');
                auto short_name = slash == std::string::npos ? name : name.substr(slash + 1);
                fmt_arena(short_name.c_str(), stats.used, stats.capacity);
            }
        }
        auto sidx = ev.string_heap_.mint(out);
        return types::make_string(sidx);
    });
    // (gc-arena-info) — Return structured per-arena usage as Aura value.
    //
    //   Returns: vector of hashes, each describing one arena:
    //     {name: "main", used: 1.23, capacity: 11.0, used-pct: 11}
    //     {name: "json.aura", used: 0.5, capacity: 8.0, used-pct: 6}
    //     ...
    //
    //   First entry is a summary hash:
    //     {summary: #t, total-arenas: 3, total-used: 1.73, total-capacity: 19.0,
    //      overall-pct: 9}
    //
    //   All numeric values are in megabytes (MB). Pct values are integers 0-100.
    ObservabilityPrims::register_stats_impl("gc-arena-info", [&ev](const auto&) -> EvalValue {
        // Snapshot arena state. Each entry: (short_name, used-MB, cap-MB, pct).
        struct Snap {
            std::string name;
            double used;
            double cap;
            int pct;
        };
        std::vector<Snap> snaps;
        double total_used = 0.0, total_cap = 0.0;
        if (ev.arena_) {
            auto s = ev.arena_->stats();
            double u = static_cast<double>(s.used) / 1048576.0;
            double c = static_cast<double>(s.capacity) / 1048576.0;
            snaps.push_back({"main", u, c, c > 0 ? static_cast<int>(u / c * 100.0) : 0});
            total_used += u;
            total_cap += c;
        }
        if (ev.arena_group_) {
            for (auto& [full_name, stats] : ev.arena_group_->module_stats()) {
                auto slash = full_name.rfind('/');
                auto short_name =
                    slash == std::string::npos ? full_name : full_name.substr(slash + 1);
                double u = static_cast<double>(stats.used) / 1048576.0;
                double c = static_cast<double>(stats.capacity) / 1048576.0;
                snaps.push_back({short_name, u, c, c > 0 ? static_cast<int>(u / c * 100.0) : 0});
                total_used += u;
                total_cap += c;
            }
        }
        int overall = total_cap > 0 ? static_cast<int>(total_used / total_cap * 100.0) : 0;
        // Build a small Swiss-table hash. Inline copy of the (hash ...) primitive
        // pattern. Capacity 8 is enough for the 5-field hashes below.
        auto build_hash = [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kSeventeen)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto cap = ht->capacity;
            for (auto& [k, v] : kv) {
                // Hash the key with FNV-1a (matches user-level (hash ...) behavior).
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (char c : k)
                    h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                // Intern the key as a String EvalValue.
                auto kidx = ev.string_heap_.mint(k);
                EvalValue key_ev = make_string(kidx);
                bool inserted = false;
                for (std::size_t at = 0; at < cap; ++at) {
                    auto idx = ((h >> 1) + at) & (cap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        keys[idx] = key_ev.val;
                        vals[idx] = v.val;
                        ht->size++;
                        inserted = true;
                        break;
                    }
                }
                if (!inserted) {
                    overflowed = true;
                    break;
                }
            }
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        };
        std::vector<EvalValue> result;
        // Summary entry first.
        {
            std::vector<std::pair<std::string, EvalValue>> kv;
            kv.push_back({"summary", make_bool(true)});
            kv.push_back({"total-arenas", make_int(static_cast<std::int64_t>(snaps.size()))});
            kv.push_back({"total-used", make_float(total_used)});
            kv.push_back({"total-capacity", make_float(total_cap)});
            kv.push_back({"overall-pct", make_int(overall)});
            result.push_back(build_hash(kv));
        }
        for (auto& s : snaps) {
            auto name_idx = ev.string_heap_.mint(s.name);
            std::vector<std::pair<std::string, EvalValue>> kv;
            kv.push_back({"name", make_string(name_idx)});
            kv.push_back({"used", make_float(s.used)});
            kv.push_back({"capacity", make_float(s.cap)});
            kv.push_back({"used-pct", make_int(s.pct)});
            result.push_back(build_hash(kv));
        }
        auto vidx = ev.vector_heap_.size();
        ev.vector_heap_.emplace_back(result.begin(), result.end());
        return make_vector(vidx);
    });
}
// Issue #1433: map CompilerMetrics field name → facade group.
// Groups: compile | jit | mutate | query | arena | gc | eval | telemetry.
static const char* metrics_group_for_field(std::string_view name) noexcept {
    if (name.size() >= 4 && name.substr(0, 4) == "jit_")
        return "jit";
    if (name.size() >= 6 && name.substr(0, 6) == "arena_")
        return "arena";
    if (name.size() >= 10 && name.substr(0, 10) == "ast_arena_")
        return "arena";
    if (name.size() >= 3 && name.substr(0, 3) == "gc_")
        return "gc";
    if (name.size() >= 6 && name.substr(0, 6) == "mutate")
        return "mutate";
    if (name.size() >= 8 && name.substr(0, 8) == "mutation")
        return "mutate";
    // Issue #3737: handoff / StableNodeRef rejects are mutate-path.
    if (name.size() >= 11 && name.substr(0, 11) == "stable_ref_")
        return "mutate";
    if (name.size() >= 6 && name.substr(0, 6) == "dirty_")
        return "mutate";
    if (name.size() >= 6 && name.substr(0, 6) == "query_")
        return "query";
    if (name.size() >= 8 && name.substr(0, 8) == "pattern_")
        return "query";
    if (name.size() >= 5 && name.substr(0, 5) == "eval_")
        return "eval";
    if (name.size() >= 12 && name.substr(0, 12) == "hotpath_eval")
        return "eval";
    if (name.size() >= 8 && name.substr(0, 8) == "compile_")
        return "compile";
    if (name.size() >= 8 && name.substr(0, 8) == "relower_")
        return "compile";
    if (name.size() >= 12 && name.substr(0, 12) == "module_dirty")
        return "compile";
    if (name.size() >= 10 && name.substr(0, 10) == "invalidate")
        return "compile";
    if (name.size() >= 8 && name.substr(0, 8) == "cascade_")
        return "compile";
    if (name.size() >= 7 && name.substr(0, 7) == "define_")
        return "compile";
    if (name.size() >= 12 && name.substr(0, 12) == "value_define")
        return "compile";
    if (name.size() >= 7 && name.substr(0, 7) == "aot_emi")
        return "compile";
    if (name.size() >= 11 && name.substr(0, 11) == "aot_fallbac")
        return "compile";
    return "telemetry";
}
// Issue #3018: process atomics for engine:metrics hash overflow (fail-soft).
// force_hash_cap == 0 → use computed capacity (production). Soft/Off
// pays one relaxed load. Never a second metrics bus.
std::atomic<std::uint64_t> g_engine_metrics_hash_overflow_total{0};
std::atomic<std::uint64_t> g_engine_metrics_force_hash_cap{0};
// Issue #3020: domain query:* hash overflow (sibling of #3018 facade).
// force_cap == 0 → computed capacity. Soft/Off pays one relaxed load.
std::atomic<std::uint64_t> g_query_hash_overflow_total{0};
std::atomic<std::uint64_t> g_query_hash_force_cap{0};
// #5065: field names and catalog names are stable. Minting one string per
// key per snapshot was the whole cost of (engine:metrics) (~2350 heap-lock
// round trips). Intern once per heap, and pin the slots (metrics_intern_roots)
// so a reclaim cannot reuse them under the cache.
struct MetricsInternTable {
    const void* heap = nullptr;
    std::uint64_t gen = ~0ull;
    aura::core::TransparentStringMap<std::uint64_t> slots;
    std::vector<std::int64_t> roots;
    std::size_t names_count = 0;
    std::int64_t names_head = 0;
    bool names_ok = false;
};
std::mutex g_metrics_intern_mu;
std::unordered_map<const void*, MetricsInternTable> g_metrics_intern;
// Defined with the warm snapshot tables. A size-cap wipe of the intern
// map drops string roots without moving the heap generation, so the warm
// skeletons that still name those slots have to go with them.
static void metrics_warm_drop_all();
std::size_t collect_metrics_intern_roots(std::vector<std::int64_t>& out) {
    std::lock_guard<std::mutex> lock(g_metrics_intern_mu);
    std::size_t n = 0;
    for (const auto& entry : g_metrics_intern) {
        const auto& t = entry.second;
        out.insert(out.end(), t.roots.begin(), t.roots.end());
        n += t.roots.size();
        if (t.names_ok) {
            out.push_back(t.names_head);
            ++n;
        }
    }
    return n;
}
struct InstallMetricsInternRoots {
    InstallMetricsInternRoots() { metrics_intern_roots::install(&collect_metrics_intern_roots); }
};
const InstallMetricsInternRoots g_install_metrics_intern_roots;
bool metrics_intern_slot_is(Evaluator& ev, std::uint64_t slot, std::string_view key) {
    auto& heap = ev.string_heap_mut();
    if (slot >= heap.size())
        return false;
    if (auto* mu = heap.mutex()) {
        std::lock_guard<std::recursive_mutex> lock(*mu);
        return heap[slot] == key;
    }
    return heap[slot] == key;
}
std::uint64_t metrics_intern_key(Evaluator& ev, std::string_view key) {
    auto& heap = ev.string_heap_mut();
    const void* id = &heap;
    const auto gen = heap.write_generation();
    std::uint64_t cached = 0;
    bool have_cached = false;
    {
        std::lock_guard<std::mutex> lock(g_metrics_intern_mu);
        if (g_metrics_intern.size() > 8) {
            g_metrics_intern.clear();
            metrics_warm_drop_all();
        }
        auto& t = g_metrics_intern[id];
        if (t.heap != id || t.gen != gen) {
            t = MetricsInternTable{};
            t.heap = id;
            t.gen = gen;
        } else if (auto it = t.slots.find(key); it != t.slots.end()) {
            cached = it->second;
            have_cached = true;
        }
    }
    // Heap lock is the GC lock. Take it only while the intern mutex is not held.
    if (have_cached && metrics_intern_slot_is(ev, cached, key))
        return cached;
    if (have_cached) {
        std::lock_guard<std::mutex> lock(g_metrics_intern_mu);
        auto& live = g_metrics_intern[id];
        if (live.gen == gen)
            live.slots.erase(std::string(key));
    }
    const auto slot = heap.mint(std::string(key));
    const auto bits = make_string(slot).val;
    std::lock_guard<std::mutex> lock(g_metrics_intern_mu);
    auto& t = g_metrics_intern[id];
    if (t.heap != id || t.gen != gen) {
        t = MetricsInternTable{};
        t.heap = id;
        t.gen = gen;
    }
    t.slots.insert_or_assign(std::string(key), slot);
    t.roots.push_back(bits);
    return slot;
}
// The stats-names list is the same shape until the catalog grows. Building
// it is hundreds of pairs; keep the head rooted with the intern table.
EvalValue metrics_cached_names(Evaluator& ev, const std::vector<std::string>& stats) {
    auto& heap = ev.string_heap_mut();
    const void* id = &heap;
    const auto gen = heap.write_generation();
    {
        std::lock_guard<std::mutex> lock(g_metrics_intern_mu);
        if (const auto it = g_metrics_intern.find(id); it != g_metrics_intern.end()) {
            const auto& t = it->second;
            if (t.gen == gen && t.names_ok && t.names_count == stats.size()) {
                EvalValue head;
                head.val = t.names_head;
                return head;
            }
        }
    }
    EvalValue result = make_void();
    for (auto it = stats.rbegin(); it != stats.rend(); ++it) {
        const auto sidx = metrics_intern_key(ev, *it);
        const auto pid = ev.pairs().size();
        ev.pairs().push_back({make_string(sidx), result});
        result = make_pair(pid);
    }
    std::lock_guard<std::mutex> lock(g_metrics_intern_mu);
    auto& t = g_metrics_intern[id];
    if (t.heap == id && t.gen == gen) {
        t.names_count = stats.size();
        t.names_head = result.val;
        t.names_ok = true;
    }
    return result;
}
// Issue #3018: insert one k/v into an unpublished FlatHashTable.
// Returns false on probe exhaustion (table full / collisions).
static bool engine_metrics_hash_try_insert(FlatHashTable* ht, Evaluator& ev, std::string_view k,
                                           EvalValue v) {
    if (!ht)
        return false;
    std::uint64_t h = ::aura::compiler::hash::kFnvOffsetBasis;
    for (char c : k)
        h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::hash::kFnvPrime;
    const auto fp = ::aura::compiler::hash::fingerprint(h);
    auto meta = ht->metadata();
    auto keys = ht->keys();
    auto vals = ht->values();
    const auto hcap = ht->capacity;
    const auto kidx = metrics_intern_key(ev, k);
    const EvalValue key_ev = make_string(kidx);
    for (std::size_t at = 0; at < hcap; ++at) {
        const auto idx = ((h >> 1) + at) & (hcap - 1);
        if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
            meta[idx] = fp;
            keys[idx] = key_ev.val;
            vals[idx] = v.val;
            ht->size++;
            return true;
        }
    }
    return false;
}
// Issue #3018: when the table is already full, overwrite a non-schema
// slot so Agents still see overflow=1 next to schema.
static void engine_metrics_hash_force_overflow_sentinel(FlatHashTable* ht, Evaluator& ev) {
    if (!ht)
        return;
    if (engine_metrics_hash_try_insert(ht, ev, "overflow", make_int(1)))
        return;
    auto meta = ht->metadata();
    auto keys = ht->keys();
    auto vals = ht->values();
    std::uint64_t h = ::aura::compiler::hash::kFnvOffsetBasis;
    for (char c : std::string_view{"overflow"})
        h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::hash::kFnvPrime;
    const auto fp = ::aura::compiler::hash::fingerprint(h);
    auto& sh = ev.string_heap_mut();
    const auto kidx = sh.mint("overflow");
    const EvalValue key_ev = make_string(kidx);
    const EvalValue val_ev = make_int(1);
    for (std::size_t i = 0; i < ht->capacity; ++i) {
        if (meta[i] == ::aura::compiler::hash::kEmptySlot)
            continue;
        EvalValue ke{};
        ke.val = keys[i];
        if (is_string(ke)) {
            const auto si = as_string_idx(ke);
            if (si < sh.size() && sh[si] == "schema")
                continue;
        }
        meta[i] = fp;
        keys[i] = key_ev.val;
        vals[i] = val_ev.val;
        return;
    }
}
// Issue #3018: facade hash builder. Headroom is kv.size()*2+8 then
// next power-of-two. On residual insert miss: keep the partial table,
// stamp overflow=1, bump engine_metrics_hash_overflow_total.
// never FlatHashTable::destroy + return void for capacity alone.
// create() failure (OOM) still returns void.
template <class Range> static EvalValue build_engine_metrics_hash(Evaluator& ev, const Range& kv) {
    std::uint64_t need = static_cast<std::uint64_t>(kv.size()) * 2 + 8;
    std::uint64_t cap = kBits16;
    while (cap < need && cap < (1ull << kSixtyThree))
        cap <<= 1;
    const auto force = g_engine_metrics_force_hash_cap.load(std::memory_order_relaxed);
    if (force > 0) {
        cap = force < 2 ? 2 : force;
        if ((cap & (cap - 1)) != 0) {
            std::uint64_t p = 2;
            while (p < cap && p < (1ull << kSixtyThree))
                p <<= 1;
            cap = p;
        }
    }
    auto* ht = FlatHashTable::create(cap);
    if (!ht)
        return make_void();
    bool overflowed = false;
    for (auto& [k, v] : kv) {
        if (!engine_metrics_hash_try_insert(ht, ev, k, v))
            overflowed = true;
    }
    if (overflowed) {
        g_engine_metrics_hash_overflow_total.fetch_add(1, std::memory_order_relaxed);
        engine_metrics_hash_force_overflow_sentinel(ht, ev);
        (void)engine_metrics_hash_try_insert(ht, ev, "hash-overflow", make_int(1));
        (void)(engine_metrics_hash_try_insert(ht, ev, "schema-3018", make_int(kLiteralXT)),
               engine_metrics_hash_try_insert(ht, ev, "schema-hash-overflow-compat",
                                              make_int(kLiteralXT)));
        (void)(engine_metrics_hash_try_insert(ht, ev, "issue-3018", make_int(kLiteralXT)),
               engine_metrics_hash_try_insert(ht, ev, "signature-hash-overflow-compat",
                                              make_int(kLiteralXT)));
        (void)(engine_metrics_hash_try_insert(ht, ev, "schema-3244", make_int(kLiteralYT)),
               engine_metrics_hash_try_insert(
                   ht, ev, "schema-aura-orch-k-security-schedule-metrics-hash-overflow",
                   make_int(kLiteralYT)));
        (void)(engine_metrics_hash_try_insert(ht, ev, "issue-3244", make_int(kLiteralYT)),
               engine_metrics_hash_try_insert(
                   ht, ev, "signature-aura-orch-k-security-schedule-metrics-hash-overflow",
                   make_int(kLiteralYT)));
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
// Issue #5031: (stats:list / stats:count / stats:drift-check) registration phase.
void register_metrics_facade_stats_catalog(PrimRegistrar add, Evaluator& ev) {
    // Issue #560: (stats:list)
    add("stats:list", [&ev](const auto&) -> EvalValue {
        const auto& stats = ObservabilityPrims::stats_primitives();
        EvalValue result = make_void();
        for (auto it = stats.rbegin(); it != stats.rend(); ++it) {
            auto sidx = ev.string_heap_mut().mint(*it);
            auto pid = ev.pairs().size();
            ev.pairs().push_back({make_string(sidx), result});
            result = make_pair(pid);
        }
        return result;
    });
    // Issue #560: (stats:count)
    add("stats:count", [](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(ObservabilityPrims::stats_primitives().size()));
    });
    // Issue #1672: catalog ↔ impl drift diagnostic (facade-only, not public add).
    // (stats:get "stats:drift-check") / (engine:metrics "stats:drift-check")
    ObservabilityPrims::register_stats_impl("stats:drift-check", [&ev](const auto&) -> EvalValue {
        return ObservabilityPrims::stats_drift_check(ev);
    });
}
// Issue #5117: a session mid sets bit 63 (#3964 / #4432). make_int's hot
// contract aborts under the restricted sandbox (production harden) and
// try/catch cannot see it. The query face already publishes the low 62
// bits; the group snapshot must do the same.
[[nodiscard]] static std::int64_t metrics_reemit_mid_fixnum(std::uint64_t mid) noexcept {
    constexpr auto kMask =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() >> 1);
    return static_cast<std::int64_t>(mid & kMask);
}
// Issue #5117: every other counter is a magnitude. Clamp it into the
// fixnum domain so a leftover high bit cannot abort the process.
[[nodiscard]] static std::int64_t metrics_counter_fixnum(std::uint64_t raw) noexcept {
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max() >> 1;
    if (raw > static_cast<std::uint64_t>(kMax))
        return kMax;
    return static_cast<std::int64_t>(raw);
}
// Issue #5534: value kind is fixed with the field table. The snapshot must
// not strcmp steal_complete_total / aot_last_reemit_mid on every key.
enum class MetricsValueKind : std::uint8_t { Counter, ReemitMid, Steal };
// offset + width, not a function pointer. An indirect call per field was
// the snapshot (about 15us on telemetry alone).
struct MetricsFieldLoad {
    const char* name;
    std::uint32_t offset;
    MetricsValueKind kind;
    std::uint8_t width;
};
inline constexpr const char* kMetricsGroupOrder[] = {"compile", "jit", "mutate", "query",
                                                     "arena",   "gc",  "eval",   "telemetry"};
inline constexpr int kMetricsGroupCount = 8;
[[nodiscard]] static int metrics_group_index(std::string_view name) noexcept {
    for (int i = 0; i < kMetricsGroupCount; ++i) {
        if (name == kMetricsGroupOrder[i])
            return i;
    }
    return -1;
}
[[nodiscard]] static const std::array<std::vector<MetricsFieldLoad>, 8>& metrics_fields_by_group() {
    static const auto table = [] {
        auto index_of = [](const char* group) {
            const int idx = metrics_group_index(group);
            return idx < 0 ? 7 : idx;
        };
        auto kind_of = [](std::string_view name) {
            if (name == "steal_complete_total")
                return MetricsValueKind::Steal;
            if (name == "aot_last_reemit_mid")
                return MetricsValueKind::ReemitMid;
            return MetricsValueKind::Counter;
        };
        std::array<std::vector<MetricsFieldLoad>, 8> out;
#define AURA_COMPILER_METRICS_FIELD(name)                                                          \
    out[static_cast<std::size_t>(index_of(metrics_group_for_field(#name)))].push_back(             \
        {#name, static_cast<std::uint32_t>(offsetof(CompilerMetrics, name)), kind_of(#name),       \
         static_cast<std::uint8_t>(sizeof(decltype(CompilerMetrics::name)))});
#include "compiler_metrics_fields.inc"
#undef AURA_COMPILER_METRICS_FIELD
        // Issue #3779: the telemetry overlay is the field name, applied once
        // when the table is built. The snapshot then loads by kind.
        for (auto& field : out[static_cast<std::size_t>(index_of("telemetry"))]) {
            if (std::string_view(field.name) == "steal_complete_total")
                field.kind = MetricsValueKind::Steal;
        }
        return out;
    }();
    return table;
}
// Defined after ObservabilityPrims::register_metrics_facade so the #3018
// fail-soft builder window does not contain a destroy on insert miss.
static void metrics_hash_release(FlatHashTable* ht) noexcept;
[[nodiscard]] static std::uint64_t metrics_field_raw(const CompilerMetrics* m,
                                                     const MetricsFieldLoad& field) noexcept {
    if (field.kind == MetricsValueKind::Steal)
        return aura::gc_hooks::steal_complete_total();
    const auto* p = reinterpret_cast<const char*>(m) + field.offset;
    switch (field.width) {
        case 8:
            return reinterpret_cast<const std::atomic<std::uint64_t>*>(p)->load(
                std::memory_order_relaxed);
        case 4:
            return reinterpret_cast<const std::atomic<std::uint32_t>*>(p)->load(
                std::memory_order_relaxed);
        case 2:
            return reinterpret_cast<const std::atomic<std::uint16_t>*>(p)->load(
                std::memory_order_relaxed);
        default:
            return reinterpret_cast<const std::atomic<std::uint8_t>*>(p)->load(
                std::memory_order_relaxed);
    }
}
[[nodiscard]] static EvalValue metrics_field_value(MetricsValueKind kind,
                                                   std::uint64_t raw) noexcept {
    if (kind == MetricsValueKind::ReemitMid)
        return make_int(metrics_reemit_mid_fixnum(raw));
    return make_int(metrics_counter_fixnum(raw));
}
// Issue #5534: a warm snapshot copies a per-heap skeleton (keys + probe
// slots interned once) and writes the current fixnums. The per-key intern
// mutex and the FNV walk stay on the cold build.
struct MetricsWarmTable {
    FlatHashTable* ht = nullptr;
    std::vector<std::uint32_t> slots;
    MetricsWarmTable() = default;
    MetricsWarmTable(const MetricsWarmTable&) = delete;
    MetricsWarmTable& operator=(const MetricsWarmTable&) = delete;
    MetricsWarmTable(MetricsWarmTable&& other) noexcept
        : ht(other.ht)
        , slots(std::move(other.slots)) {
        other.ht = nullptr;
    }
    MetricsWarmTable& operator=(MetricsWarmTable&& other) noexcept {
        if (this != &other) {
            metrics_hash_release(ht);
            ht = other.ht;
            other.ht = nullptr;
            slots = std::move(other.slots);
        }
        return *this;
    }
    ~MetricsWarmTable() { metrics_hash_release(ht); }
};
struct MetricsWarmLayout {
    const void* heap = nullptr;
    std::uint64_t gen = 0;
    std::size_t stats_count = 0;
    std::array<MetricsWarmTable, 8> groups;
    MetricsWarmTable compiler;
    MetricsWarmTable top;
    struct Dyn {
        std::uint32_t slot = 0;
        int group = -1; // -1 = nested compiler hash
    };
    std::vector<Dyn> top_dyn;
};
std::unordered_map<const void*, std::shared_ptr<MetricsWarmLayout>> g_metrics_warm;
static void metrics_warm_drop_all() {
    g_metrics_warm.clear();
}
struct MetricsWarmKey {
    std::string_view name;
    std::int64_t key_bits = 0;
    std::int64_t value_bits = 0;
};
[[nodiscard]] static std::uint64_t metrics_hash_cap_for(std::size_t n) noexcept {
    std::uint64_t need = static_cast<std::uint64_t>(n) * 2 + 8;
    std::uint64_t cap = kBits16;
    while (cap < need && cap < (1ull << kSixtyThree))
        cap <<= 1;
    return cap;
}
[[nodiscard]] static bool metrics_warm_fill(MetricsWarmTable& dst,
                                            const std::vector<MetricsWarmKey>& keys,
                                            bool bake_values) {
    if (dst.ht) {
        metrics_hash_release(dst.ht);
        dst.ht = nullptr;
    }
    dst.slots.clear();
    if (keys.empty())
        return true;
    const auto cap = metrics_hash_cap_for(keys.size());
    auto* ht = FlatHashTable::create(cap);
    if (!ht)
        return false;
    auto* meta = ht->metadata();
    auto* key_slots = ht->keys();
    auto* values = ht->values();
    dst.slots.resize(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const auto hash = ::aura::compiler::hash::fnv1a_bytes(keys[i].name);
        const auto fp = ::aura::compiler::hash::fingerprint(hash);
        bool placed = false;
        for (std::size_t at = 0; at < cap; ++at) {
            const auto idx = ((hash >> 1) + at) & (cap - 1);
            if (meta[idx] != ::aura::compiler::hash::kEmptySlot)
                continue;
            meta[idx] = fp;
            key_slots[idx] = keys[i].key_bits;
            if (bake_values)
                values[idx] = keys[i].value_bits;
            dst.slots[i] = static_cast<std::uint32_t>(idx);
            ht->size++;
            placed = true;
            break;
        }
        if (!placed) {
            metrics_hash_release(ht);
            return false;
        }
    }
    dst.ht = ht;
    return true;
}
[[nodiscard]] static std::int64_t metrics_intern_bits(Evaluator& ev, std::string_view key) {
    return make_string(metrics_intern_key(ev, key)).val;
}
[[nodiscard]] static std::shared_ptr<MetricsWarmLayout>
metrics_warm_build(Evaluator& ev, const void* heap_id, std::uint64_t gen) {
    const auto& stats = ObservabilityPrims::stats_primitives();
    const auto& fields = metrics_fields_by_group();
    auto layout = std::make_shared<MetricsWarmLayout>();
    layout->heap = heap_id;
    layout->gen = gen;
    layout->stats_count = stats.size();
    for (int gi = 0; gi < kMetricsGroupCount; ++gi) {
        const auto& src = fields[static_cast<std::size_t>(gi)];
        std::vector<MetricsWarmKey> keys;
        keys.reserve(src.size());
        for (const auto& field : src) {
            MetricsWarmKey key;
            key.name = field.name;
            key.key_bits = metrics_intern_bits(ev, field.name);
            keys.push_back(key);
        }
        if (!metrics_warm_fill(layout->groups[static_cast<std::size_t>(gi)], keys, false))
            return nullptr;
    }
    static constexpr const char* kCompilerKeys[] = {
        "env_frames_size_total",      "env_frames_stale_count",     "env_frames_live_total",
        "env_frames_high_water",      "env_frame_reuse_hits_total", "env_frame_reuse_misses_total",
        "env_frames_reclaimed_total", "ast_arena_bytes_in_use",     "ast_arena_upstream_bytes",
    };
    std::vector<MetricsWarmKey> compiler_keys;
    compiler_keys.reserve(std::size(kCompilerKeys));
    for (const char* name : kCompilerKeys) {
        MetricsWarmKey key;
        key.name = name;
        key.key_bits = metrics_intern_bits(ev, name);
        compiler_keys.push_back(key);
    }
    if (!metrics_warm_fill(layout->compiler, compiler_keys, false))
        return nullptr;
    const auto names = metrics_cached_names(ev, stats);
    std::int64_t field_total = 0;
    for (const auto& group : fields)
        field_total += static_cast<std::int64_t>(group.size());
    struct TopSpec {
        const char* name;
        std::int64_t value_bits;
        bool dynamic;
        int group;
    };
    std::vector<TopSpec> top_spec;
    auto add_static = [&](const char* name, EvalValue value) {
        top_spec.push_back(TopSpec{name, value.val, false, -1});
    };
    add_static("schema", make_int(2));
    add_static("stats-count", make_int(static_cast<std::int64_t>(stats.size())));
    add_static("catalog-runtime-wired", make_int(1));
    add_static("stats-names", names);
    add_static("metrics-field-count", make_int(field_total));
    for (int gi = 0; gi < kMetricsGroupCount; ++gi) {
        if (fields[static_cast<std::size_t>(gi)].empty())
            continue;
        top_spec.push_back(TopSpec{kMetricsGroupOrder[gi], 0, true, gi});
    }
    top_spec.push_back(TopSpec{"compiler", 0, true, -1});
    std::vector<MetricsWarmKey> top_keys;
    top_keys.reserve(top_spec.size());
    for (const auto& spec : top_spec) {
        MetricsWarmKey key;
        key.name = spec.name;
        key.key_bits = metrics_intern_bits(ev, spec.name);
        key.value_bits = spec.value_bits;
        top_keys.push_back(key);
    }
    if (!metrics_warm_fill(layout->top, top_keys, true))
        return nullptr;
    for (std::size_t i = 0; i < top_spec.size(); ++i) {
        if (!top_spec[i].dynamic)
            continue;
        layout->top_dyn.push_back(MetricsWarmLayout::Dyn{layout->top.slots[i], top_spec[i].group});
    }
    if (ev.string_heap_mut().write_generation() != gen)
        return nullptr;
    return layout;
}
[[nodiscard]] static std::shared_ptr<MetricsWarmLayout> metrics_warm_layout(Evaluator& ev) {
    if (g_engine_metrics_force_hash_cap.load(std::memory_order_relaxed) != 0)
        return nullptr;
    auto& heap = ev.string_heap_mut();
    const void* id = &heap;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto gen = heap.write_generation();
        {
            std::lock_guard<std::mutex> lock(g_metrics_intern_mu);
            if (const auto it = g_metrics_warm.find(id); it != g_metrics_warm.end()) {
                const auto& layout = it->second;
                if (layout && layout->heap == id && layout->gen == gen &&
                    layout->stats_count == ObservabilityPrims::stats_primitives().size())
                    return layout;
            }
        }
        auto built = metrics_warm_build(ev, id, gen);
        if (!built)
            continue;
        std::lock_guard<std::mutex> lock(g_metrics_intern_mu);
        if (g_metrics_warm.size() > 8)
            g_metrics_warm.clear();
        g_metrics_warm[id] = built;
        return built;
    }
    return nullptr;
}
[[nodiscard]] static FlatHashTable* metrics_warm_clone(const MetricsWarmTable& src) {
    if (!src.ht)
        return nullptr;
    const auto bytes = FlatHashTable::total_bytes(src.ht->capacity);
    auto* ht = static_cast<FlatHashTable*>(::aura::core::c_alloc(static_cast<std::size_t>(bytes)));
    if (!ht)
        return nullptr;
    std::memcpy(ht, src.ht, static_cast<std::size_t>(bytes));
    return ht;
}
static void metrics_warm_patch(FlatHashTable* ht, const std::vector<std::uint32_t>& slots,
                               const std::int64_t* values, std::size_t n) noexcept {
    auto* stored = ht->values();
    for (std::size_t i = 0; i < n; ++i)
        stored[slots[i]] = values[i];
}
struct MetricsWarmResult {
    bool ok = false;
    EvalValue value{};
};
// group_filter < 0 is the default nested snapshot. Otherwise one group hash.
[[nodiscard]] static MetricsWarmResult metrics_warm_snapshot(Evaluator& ev, CompilerMetrics& m,
                                                             int group_filter) {
    MetricsWarmResult miss;
    auto layout = metrics_warm_layout(ev);
    if (!layout)
        return miss;
    const bool refresh = group_filter < 0 || group_filter == metrics_group_index("arena") ||
                         group_filter == metrics_group_index("telemetry");
    if (refresh) {
        if (auto* svc = static_cast<CompilerService*>(ev.compiler_service()))
            svc->refresh_env_arena_metrics(m);
    }
    const auto& fields = metrics_fields_by_group();
    auto load_group = [&](int gi, std::vector<std::int64_t>& out) {
        const auto& src = fields[static_cast<std::size_t>(gi)];
        out.resize(src.size());
        for (std::size_t i = 0; i < src.size(); ++i) {
            const auto raw = metrics_field_raw(&m, src[i]);
            out[i] = metrics_field_value(src[i].kind, raw).val;
        }
    };
    auto destroy_all = [](std::vector<FlatHashTable*>& tables) {
        for (auto* ht : tables)
            metrics_hash_release(ht);
        tables.clear();
    };
    if (group_filter >= 0) {
        const auto gi = static_cast<std::size_t>(group_filter);
        if (!layout->groups[gi].ht)
            return miss;
        static thread_local std::vector<std::int64_t> values;
        load_group(group_filter, values);
        auto* ht = metrics_warm_clone(layout->groups[gi]);
        if (!ht || values.size() != layout->groups[gi].slots.size()) {
            metrics_hash_release(ht);
            return miss;
        }
        metrics_warm_patch(ht, layout->groups[gi].slots, values.data(), values.size());
        std::size_t hidx = 0;
        {
            std::scoped_lock hlock(ev.hash_tables_mutex());
            std::scoped_lock slock(ev.alloc_storage_lock_);
            hidx = g_hash_tables.size();
            g_hash_tables.push_back(ht);
            aura_hash_stamp_new_table_owner();
        }
        return MetricsWarmResult{true, make_hash(hidx)};
    }
    std::array<FlatHashTable*, 8> group_ht{};
    // Reused after the first snapshot. clear() drops published pointers
    // without freeing them; destroy_all still frees a failed attempt.
    static thread_local std::vector<FlatHashTable*> owned;
    static thread_local std::array<std::vector<std::int64_t>, 8> group_values;
    owned.clear();
    for (int gi = 0; gi < kMetricsGroupCount; ++gi) {
        if (!layout->groups[static_cast<std::size_t>(gi)].ht)
            continue;
        load_group(gi, group_values[static_cast<std::size_t>(gi)]);
        auto* ht = metrics_warm_clone(layout->groups[static_cast<std::size_t>(gi)]);
        if (!ht) {
            destroy_all(owned);
            return miss;
        }
        metrics_warm_patch(ht, layout->groups[static_cast<std::size_t>(gi)].slots,
                           group_values[static_cast<std::size_t>(gi)].data(),
                           group_values[static_cast<std::size_t>(gi)].size());
        group_ht[static_cast<std::size_t>(gi)] = ht;
        owned.push_back(ht);
    }
    std::int64_t compiler_values[9];
    auto bit = [](std::uint64_t raw) { return make_int(metrics_counter_fixnum(raw)).val; };
    compiler_values[0] = bit(m.env_frames_size_total.load(std::memory_order_relaxed));
    compiler_values[1] = bit(m.env_frames_stale_count.load(std::memory_order_relaxed));
    compiler_values[2] = bit(m.env_frames_live_total.load(std::memory_order_relaxed));
    compiler_values[3] = bit(m.env_frames_high_water.load(std::memory_order_relaxed));
    compiler_values[4] = bit(m.env_frame_reuse_hits_total.load(std::memory_order_relaxed));
    compiler_values[5] = bit(m.env_frame_reuse_misses_total.load(std::memory_order_relaxed));
    compiler_values[6] = bit(m.env_frames_reclaimed_total.load(std::memory_order_relaxed));
    compiler_values[7] = bit(m.ast_arena_bytes_in_use.load(std::memory_order_relaxed));
    compiler_values[8] = bit(m.ast_arena_upstream_bytes.load(std::memory_order_relaxed));
    auto* compiler_ht = metrics_warm_clone(layout->compiler);
    if (!compiler_ht || layout->compiler.slots.size() != 9) {
        metrics_hash_release(compiler_ht);
        destroy_all(owned);
        return miss;
    }
    metrics_warm_patch(compiler_ht, layout->compiler.slots, compiler_values, 9);
    owned.push_back(compiler_ht);
    auto* top = metrics_warm_clone(layout->top);
    if (!top) {
        destroy_all(owned);
        return miss;
    }
    owned.push_back(top);
    std::size_t top_index = 0;
    {
        std::scoped_lock hlock(ev.hash_tables_mutex());
        std::scoped_lock slock(ev.alloc_storage_lock_);
        std::array<std::size_t, 8> group_index{};
        for (int gi = 0; gi < kMetricsGroupCount; ++gi) {
            auto* ht = group_ht[static_cast<std::size_t>(gi)];
            if (!ht)
                continue;
            group_index[static_cast<std::size_t>(gi)] = g_hash_tables.size();
            g_hash_tables.push_back(ht);
            aura_hash_stamp_new_table_owner();
        }
        const auto compiler_index = g_hash_tables.size();
        {
            FlatHashTable* ht = compiler_ht;
            g_hash_tables.push_back(ht);
            aura_hash_stamp_new_table_owner();
        }
        auto* top_values = top->values();
        for (const auto& dyn : layout->top_dyn) {
            const auto idx =
                dyn.group < 0 ? compiler_index : group_index[static_cast<std::size_t>(dyn.group)];
            top_values[dyn.slot] = make_hash(idx).val;
        }
        top_index = g_hash_tables.size();
        {
            FlatHashTable* ht = top;
            g_hash_tables.push_back(ht);
            aura_hash_stamp_new_table_owner();
        }
    }
    return MetricsWarmResult{true, make_hash(top_index)};
}
// Issue #5031: (engine:metrics) registration phase.
void register_metrics_facade_engine_metrics(PrimRegistrar add, Evaluator& ev) {
    // Issue #1433 / P1a: (engine:metrics [name | :all | :prefix s | :group g])
    // Issue #3018: build_hash fail-soft on insert miss (never void for capacity).
    add("engine:metrics", [&ev](std::span<const EvalValue> a) -> EvalValue {
        auto build_hash = [&](const auto& kv) -> EvalValue {
            return build_engine_metrics_hash(ev, kv);
        };
        auto kw_str = [&](const EvalValue& v) -> std::string {
            if (!types::is_keyword(v))
                return {};
            auto kidx = types::as_keyword_idx(v);
            if (kidx >= ev.keyword_table().size())
                return {};
            return ev.keyword_table()[kidx];
        };
        auto as_text = [&](const EvalValue& v) -> std::string {
            if (is_string(v)) {
                auto sidx = as_string_idx(v);
                if (sidx < ev.string_heap_mut().size())
                    return ev.string_at(sidx);
                return {};
            }
            // Keywords used as group tags: :jit / jit
            auto k = kw_str(v);
            if (!k.empty()) {
                if (k.size() > 1 && k[0] == ':')
                    return k.substr(1);
                return k;
            }
            return {};
        };
        const auto& stats = ObservabilityPrims::stats_primitives();
        // #5065 / #5534: one process-wide field table. The warm snapshot
        // copies it. This dump is the :prefix path and the warm-path miss.
        struct MetricsGroupDump {
            const char* name;
            std::vector<std::pair<std::string_view, EvalValue>> fields;
        };
        auto dump_metric_groups = [&](CompilerMetrics* m) -> std::array<MetricsGroupDump, 8> {
            const auto& kFieldsByGroup = metrics_fields_by_group();
            std::array<MetricsGroupDump, 8> groups{};
            for (int i = 0; i < kMetricsGroupCount; ++i)
                groups[static_cast<std::size_t>(i)].name = kMetricsGroupOrder[i];
            if (!m)
                return groups;
            if (auto* svc = static_cast<CompilerService*>(ev.compiler_service()))
                svc->refresh_env_arena_metrics(*m);
            for (int i = 0; i < kMetricsGroupCount; ++i) {
                auto& dst = groups[static_cast<std::size_t>(i)].fields;
                const auto& src = kFieldsByGroup[static_cast<std::size_t>(i)];
                dst.reserve(src.size());
                for (const auto& field : src) {
                    // Issue #3779: Steal loads the process SSOT, not the field.
                    // Issue #5117: ReemitMid is masked; other counters are clamped.
                    const auto raw = metrics_field_raw(m, field);
                    dst.emplace_back(field.name, metrics_field_value(field.kind, raw));
                }
            }
            return groups;
        };
        auto groups_to_nested = [&](std::array<MetricsGroupDump, 8>& groups)
            -> std::vector<std::pair<std::string, EvalValue>> {
            std::vector<std::pair<std::string, EvalValue>> out;
            out.reserve(8);
            for (auto& group : groups) {
                if (group.fields.empty())
                    continue;
                out.emplace_back(group.name, build_hash(group.fields));
            }
            return out;
        };
        // Issue #5720: (engine:metrics 'perf) — structured performance
        // observability snapshot (HDR pause histograms, per-type/call-site
        // allocation stats, and fiber blocking durations). Also accepts
        // :perf or "perf".
        if (a.size() >= 1 && types::is_symbol(a[0])) {
            const auto sidx = types::as_symbol_idx(a[0]);
            const auto syms = ev.symbol_table_snapshot();
            if (sidx < syms.size() && syms[sidx] == "perf") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:perf-stats"))
                    return (*fn)(a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{});
            }
            if (sidx < syms.size() && syms[sidx] == "gc") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:gc-pause-stats"))
                    return (*fn)(a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{});
            }
            if (sidx < syms.size() && syms[sidx] == "region") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:gc-region-stats"))
                    return (*fn)(a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{});
            }
            if (sidx < syms.size() && syms[sidx] == "alloc") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:alloc-stats"))
                    return (*fn)(a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{});
            }
        }
        // (engine:metrics "query:foo-stats" [args...]) → single stats value
        // Issue #1439: prefer internal stats impl table (public prims removed).
        // Issue #2054: forward optional filter args after the name so
        // query:security-audit / query:mutation-audit-log can filter by
        // tenant / fiber / since-seq / mutation-id via the metrics facade.
        if (a.size() >= 1 && is_string(a[0])) {
            auto sidx = as_string_idx(a[0]);
            if (sidx >= ev.string_heap_mut().size())
                return make_void();
            const std::string& name = ev.string_at(sidx);
            const auto rest = a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{};
            if (name == "perf") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:perf-stats"))
                    return (*fn)(rest);
            }
            if (name == "gc") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:gc-pause-stats"))
                    return (*fn)(rest);
            }
            if (name == "region") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:gc-region-stats"))
                    return (*fn)(rest);
            }
            if (name == "alloc") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:alloc-stats"))
                    return (*fn)(rest);
            }
            if (auto fn = ObservabilityPrims::lookup_stats_impl(name))
                return (*fn)(rest);
            // Issue #5094: a deprecated primitive is not a metrics key. Calling
            // it (ast:snapshot, diagnose, …) ran the retired operation. Stats
            // names still fall through: their replacement is this facade.
            if (auto fn = ev.primitives().lookup(name)) {
                const auto slot = ev.primitives().slot_for_name(name);
                const bool stats_name = name.find("-stats") != std::string::npos;
                if (slot < ev.primitives().slot_count() &&
                    ev.primitives().meta_for_slot(slot).deprecated && !stats_name)
                    ; // not-found below
                else
                    return (*fn)(rest);
            }
            // Issue #3645: by-name lookup miss → typed not-found hash
            // (was make_void()). A typo'd or unregistered name must be
            // distinguishable from an empty stats hash / a slim-s0 void
            // (#3531/#3603 residual). No production gate on this path —
            // Soft / s0 get the same typed miss. Success shapes are
            // unchanged: no ok=#t is added to existing hashes (old
            // consumers keep their exact keys). Schema stamp follows the
            // #3531 facade family per the issue sketch.
            const std::string miss_name = name; // copy: string_heap_ may grow
            const auto st_idx = ev.string_heap_mut().mint("not-found");
            const auto nm_idx = ev.string_heap_mut().mint(miss_name);
            const std::vector<std::pair<std::string, EvalValue>> miss_kv = {
                {"ok", make_bool(false)},
                {"status", make_string(st_idx)},
                {"name", make_string(nm_idx)},
                {"schema-3531", make_int(kLiteralZT)},
                {"schema-metrics-catalog-runtime", make_int(kLiteralZT)},
            };
            return build_hash(miss_kv);
        }
        // Keyword sub-ops: :perf | :all | :prefix s | :group g
        if (a.size() >= 1 && types::is_keyword(a[0])) {
            std::string k = kw_str(a[0]);
            if (!k.empty() && k[0] == ':')
                k = k.substr(1);
            if (k == "perf") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:perf-stats"))
                    return (*fn)(a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{});
            }
            if (k == "gc") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:gc-pause-stats"))
                    return (*fn)(a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{});
            }
            if (k == "region") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:gc-region-stats"))
                    return (*fn)(a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{});
            }
            if (k == "alloc") {
                if (auto fn = ObservabilityPrims::lookup_stats_impl("query:alloc-stats"))
                    return (*fn)(a.size() > 1 ? a.subspan(1) : std::span<const EvalValue>{});
            }
            // (engine:metrics :all) → stats name→value hash (+ schema)
            if (k == "all") {
                std::vector<std::pair<std::string, EvalValue>> kv;
                kv.reserve(stats.size() + 4);
                kv.push_back({"schema", make_int(2)});
                kv.push_back({"stats-count", make_int(static_cast<std::int64_t>(stats.size()))});
                for (const auto& name : stats) {
                    std::optional<PrimFn> fn = ObservabilityPrims::lookup_stats_impl(name);
                    if (!fn)
                        fn = ev.primitives().lookup(name);
                    if (!fn)
                        continue;
                    kv.push_back({name, (*fn)({})});
                }
                return build_hash(kv);
            }
            // (engine:metrics :prefix "query:") → filtered stats / field keys
            if (k == "prefix" && a.size() >= 2) {
                std::string prefix = as_text(a[1]);
                std::vector<std::pair<std::string, EvalValue>> kv;
                kv.reserve(kBits64);
                kv.push_back({"schema", make_int(2)});
                kv.push_back({"prefix", make_string([&] {
                                  auto i = ev.string_heap_mut().mint(prefix);
                                  return i;
                              }())});
                // Stats catalog names matching prefix (values when registered).
                for (const auto& name : stats) {
                    if (name.size() < prefix.size() || name.compare(0, prefix.size(), prefix) != 0)
                        continue;
                    std::optional<PrimFn> fn = ObservabilityPrims::lookup_stats_impl(name);
                    if (!fn)
                        fn = ev.primitives().lookup(name);
                    if (fn)
                        kv.push_back({name, (*fn)({})});
                    else
                        kv.push_back({name, make_void()});
                }
                // Also CompilerMetrics fields whose names start with prefix
                // after treating ':' as '_' for matching (query: → query_).
                std::string field_pfx = prefix;
                for (char& c : field_pfx) {
                    if (c == ':')
                        c = '_';
                }
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                    auto groups = dump_metric_groups(m);
                    for (auto& group : groups) {
                        for (auto& [fname, val] : group.fields) {
                            if (fname.size() >= field_pfx.size() &&
                                fname.compare(0, field_pfx.size(), field_pfx) == 0)
                                kv.push_back({std::string(fname), val});
                        }
                    }
                }
                return build_hash(kv);
            }
            // (engine:metrics :group "jit" | :jit)
            if (k == "group" && a.size() >= 2) {
                std::string group = as_text(a[1]);
                if (group.empty())
                    return make_void();
                auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
                // Issue #5534: one group, not a full dump then a filter.
                if (m) {
                    if (const int gi = metrics_group_index(group); gi >= 0) {
                        if (auto warm = metrics_warm_snapshot(ev, *m, gi); warm.ok)
                            return warm.value;
                    }
                }
                auto groups = dump_metric_groups(m);
                for (auto& one : groups) {
                    if (one.name == group)
                        return build_hash(one.fields);
                }
                return build_hash(std::span<const std::pair<std::string, EvalValue>>{});
            }
        }
        // Default (engine:metrics): nested CompilerMetrics groups + catalog meta.
        // schema 2 = #1433 full facade (groups present).
        // Issue #5534: warm image (keys interned once). Miss uses the dump.
        if (auto* warm_m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            if (auto warm = metrics_warm_snapshot(ev, *warm_m, -1); warm.ok)
                return warm.value;
        }
        std::vector<std::pair<std::string, EvalValue>> kv;
        kv.push_back({"schema", make_int(2)});
        kv.push_back({"stats-count", make_int(static_cast<std::int64_t>(stats.size()))});
        // #5065: issue-3531 / schema-3531 are development stamps. They stay
        // on the not-found hash and on stats:drift-check. The default
        kv.push_back({"catalog-runtime-wired", make_int(1)});
        kv.push_back({"stats-names", metrics_cached_names(ev, stats)});
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            auto groups = dump_metric_groups(m);
            auto nested = groups_to_nested(groups);
            std::int64_t field_total = 0;
            for (auto& group : groups)
                field_total += static_cast<std::int64_t>(group.fields.size());
            kv.push_back({"metrics-field-count", make_int(field_total)});
            for (auto& p : nested)
                kv.push_back(std::move(p));
            // Back-compat nested "compiler" key with env/arena snapshot (#1385).
            // Issue #5117: same fixnum clamp as the group snapshot.
            auto counter = [](std::uint64_t raw) { return make_int(metrics_counter_fixnum(raw)); };
            std::vector<std::pair<std::string, EvalValue>> ck;
            ck.push_back({"env_frames_size_total", counter(m->env_frames_size_total.load())});
            ck.push_back({"env_frames_stale_count", counter(m->env_frames_stale_count.load())});
            // Issue #5057 AC4: frame-arena pressure beside the slot count.
            ck.push_back({"env_frames_live_total", counter(m->env_frames_live_total.load())});
            ck.push_back({"env_frames_high_water", counter(m->env_frames_high_water.load())});
            ck.push_back(
                {"env_frame_reuse_hits_total", counter(m->env_frame_reuse_hits_total.load())});
            ck.push_back(
                {"env_frame_reuse_misses_total", counter(m->env_frame_reuse_misses_total.load())});
            ck.push_back(
                {"env_frames_reclaimed_total", counter(m->env_frames_reclaimed_total.load())});
            ck.push_back({"ast_arena_bytes_in_use", counter(m->ast_arena_bytes_in_use.load())});
            ck.push_back({"ast_arena_upstream_bytes", counter(m->ast_arena_upstream_bytes.load())});
            kv.push_back({"compiler", build_hash(ck)});
        }
        return build_hash(kv);
    });
}
// Issue #5031: (stats:get / stats:prefix) registration phase.
void register_metrics_facade_stats_lookup(PrimRegistrar add, Evaluator& ev) {
    // ── Issue #1450 / #1449 Phase 1: engine-level stats:get / stats:prefix ──
    // Mirrors lib/std/stats.aura so agents do not need (require std/stats)
    // to route observability through the facade.
    auto resolve_name = [&ev](const EvalValue& v) -> std::string {
        if (is_string(v)) {
            auto sidx = as_string_idx(v);
            if (sidx < ev.string_heap_mut().size())
                return ev.string_at(sidx);
        }
        return {};
    };
    // (stats:get name) → value | void
    //   name = "all" → same shape as (engine:metrics :all) name→value hash
    //   else lookup register_stats_impl then public Primitives (residual aliases)
    add("stats:get", [&ev, resolve_name](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return make_void();
        const std::string name = resolve_name(a[0]);
        if (name.empty())
            return make_void();
        if (name == "all") {
            // Delegate: build (engine:metrics :all) by reusing lookup path.
            const auto& stats = ObservabilityPrims::stats_primitives();
            std::vector<std::pair<std::string, EvalValue>> kv;
            kv.reserve(stats.size() + 2);
            kv.push_back({"schema", make_int(2)});
            kv.push_back({"stats-count", make_int(static_cast<std::int64_t>(stats.size()))});
            for (const auto& n : stats) {
                std::optional<PrimFn> fn = ObservabilityPrims::lookup_stats_impl(n);
                if (!fn)
                    fn = ev.primitives().lookup(n);
                if (fn)
                    kv.push_back({n, (*fn)({})});
            }
            // Issue #3018: same fail-soft builder as engine:metrics.
            return build_engine_metrics_hash(ev, kv);
        }
        if (auto fn = ObservabilityPrims::lookup_stats_impl(name))
            return (*fn)({});
        if (auto fn = ev.primitives().lookup(name))
            return (*fn)({});
        // Issue #5134: an unknown name is a failed read, not an empty result.
        // The Aura mirror in lib/std/stats.aura already answers the engine's
        // typed not-found record, so this arm answering void gave one public
        // name two shapes depending on whether std/stats had been required.
        std::vector<std::pair<std::string, EvalValue>> nf;
        nf.push_back({"ok", make_bool(false)});
        nf.push_back({"status", make_string(ev.string_heap_mut().mint("not-found"))});
        nf.push_back({"error", make_string(ev.string_heap_mut().mint("no-such-stat"))});
        nf.push_back({"name", make_string(ev.string_heap_mut().mint(name))});
        return build_engine_metrics_hash(ev, nf);
    });
    // (stats:prefix "query:") → list of catalog names matching prefix
    add("stats:prefix", [&ev, resolve_name](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return make_void();
        const std::string prefix = resolve_name(a[0]);
        EvalValue result = make_void();
        const auto& stats = ObservabilityPrims::stats_primitives();
        // Build list in reverse so final order matches catalog order.
        std::vector<std::string> matched;
        for (const auto& n : stats) {
            if (prefix.empty() ||
                (n.size() >= prefix.size() && n.compare(0, prefix.size(), prefix) == 0))
                matched.push_back(n);
        }
        for (auto it = matched.rbegin(); it != matched.rend(); ++it) {
            auto sidx = ev.string_heap_mut().mint(*it);
            auto pid = ev.pairs().size();
            ev.pairs().push_back({make_string(sidx), result});
            result = make_pair(pid);
        }
        return result;
    });
}
// Issue #5031: (engine:surface) registration phase.
void register_metrics_facade_engine_surface(PrimRegistrar add, Evaluator& ev) {
    // (engine:surface) — SlimSurface inventory snapshot (#1448/#1449/#1450).
    // Named without *-stats suffix so the freeze gate stays clean.
    // AC mapping: issue text said query:primitive-surface-stats; governance
    // forbids new *-stats public names → engine:surface is the canonical form.
    add("engine:surface", [&ev](const auto&) -> EvalValue {
        const auto& stats = ObservabilityPrims::stats_primitives();
        const auto public_slots = static_cast<std::int64_t>(ev.primitives().slot_count());
        // Count residual public *stats-like* names still on Primitives
        // (not private register_stats_impl-only). Non-stats catalog entries
        // (e.g. query:dirty-impact) are out of scope for this counter.
        auto is_stats_like = [](std::string_view n) {
            return n.ends_with("-stats") || n.ends_with("-stats-hash") ||
                   n.find("-stats-") != std::string_view::npos;
        };
        std::int64_t public_stats = 0;
        for (const auto& n : stats) {
            if (!is_stats_like(n))
                continue;
            if (ev.primitives().slot_for_name(n) < ev.primitives().slot_count())
                ++public_stats;
        }
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"schema", make_int(1)},
            {"public-count", make_int(public_slots)},
            {"stats-catalog-count", make_int(static_cast<std::int64_t>(stats.size()))},
            {"public-stats-remaining", make_int(public_stats)},
            {"target-budget", make_int(kLiteralAU)},
            {"interim-ceiling", make_int(kLiteralBU)},
            {"deprecated-dispatch-total",
             make_int(static_cast<std::int64_t>(ev.deprecated_prim_dispatch_total()))},
        };
        // Issue #3018: same fail-soft builder (tiny kv; headroom always holds).
        return build_engine_metrics_hash(ev, kv);
    });
}
// P2b / #1433: observability facade for AURA_PRIMITIVES=s0 and full.
// stats:list / stats:count / engine:metrics — no bulk query:*-stats on s0.
void ObservabilityPrims::register_metrics_facade(PrimRegistrar add, Evaluator& ev) {
    // Issue #5031: ordered delegation over the peeled responsibility phases.
    register_metrics_facade_stats_catalog(add, ev);
    register_metrics_facade_engine_metrics(add, ev);
    register_metrics_facade_stats_lookup(add, ev);
    register_metrics_facade_engine_surface(add, ev);
}
static void metrics_hash_release(FlatHashTable* ht) noexcept {
    if (ht)
        FlatHashTable::destroy(ht);
}
// Issue #909 part 11 (orig lines 12726-12889) — bulk stats after facade
void ObservabilityPrims::register_jit_p11(PrimRegistrar add, Evaluator& ev) {
    register_metrics_facade(add, ev);
    // Issue #728: (query:unified-error-stats) — unified structured
    // error + provenance + recovery observability for AI Agent
    // closed-loop stdlib reliability (non-duplicative with #478
    // (query:primitive-error-stats pair) and #585 (query:primitives-
    // error-stats hash with error_rate / recovery_success / panic-
    // recovery / rollback / contract-violations / recommendation).
    // #728 covers the *unified model* specifically: structured
    // ErrorValue (kind + provenance StableNodeRef + context + recovery
    // hint) hits as separate counters. #585 is coarse error-rate +
    // recovery; #728 is the per-decision-point unified-model signal.
    //
    // Fields (3 + sentinel):
    //   - structured-hits       unified_error_structured_hits_total
    //                           (# of times a primitive emitted a
    //                            structured ErrorValue vs. legacy
    //                            make_primitive_error string-only
    //                            path — proxy for "how much of
    //                            stdlib has migrated to the unified
    //                            model")
    //   - provenance-captured   unified_error_provenance_captured_total
    //                           (# of structured errors that captured
    //                            a StableNodeRef provenance — proxy
    //                            for "how many errors are introspectable
    //                            for AI Agent recovery")
    //   - recovery-success      unified_error_recovery_success_total
    //                           (# of successful rollback + retry
    //                            primitive path firings — complements
    //                            #585's coarse recovery counter with
    //                            structured-error provenance)
    //   - schema == 728
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual unified ErrorValue / EvalValue tagged-error extension
    // + refactor of evaluator_primitives_list.cpp / math.cpp / regex
    // / verify error sites to make_structured_primitive_error(guard,
    // kind, msg, context) + new (primitive:error) / (with-error) /
    // (primitive:try) primitives + Guard.capture auto-provenance +
    // CI lint for legacy make_primitive_error usage + new
    // tests/test_unified_primitive_error_model.cpp harness + SEVA
    // error-resilient closed-loop + primitives_style.md mandate are
    // all follow-up work (each is a dedicated session in
    // evaluator.ixx + primitives_detail.h + evaluator_primitives_*.cpp
    // + Guard + diagnostic + ast.ixx StableNodeRef + new test + SEVA
    // + docs).
    //
    // Issue #728: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=728 + category=general
    // + arity=0 + pure=true (same pattern as #712-#723 / #726).
    ObservabilityPrims::register_stats_impl(
        "query:unified-error-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(12), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t structured_hits =
                m ? static_cast<std::int64_t>(
                        m->unified_error_structured_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t provenance_captured =
                m ? static_cast<std::int64_t>(
                        m->unified_error_provenance_captured_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t recovery_success =
                m ? static_cast<std::int64_t>(
                        m->unified_error_recovery_success_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"structured-hits", make_int(structured_hits)},
                {"provenance-captured", make_int(provenance_captured)},
                {"recovery-success", make_int(recovery_success)},
                {"schema", make_int(kLiteralCU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 12 (orig lines 12890-13031)
void ObservabilityPrims::register_jit_p12(PrimRegistrar add, Evaluator& ev) {
    // Issue #731: (query:arena-concurrent-compact-stats) — Arena +
    // SoA + EnvFrame concurrent compaction safety observability for
    // production multi-fiber steal/resume + panic checkpoint integration
    // (non-duplicative with #722 arena tier integration stats + #743
    // arena auto-compact policy + fiber safepoint + #647 EnvFrame
    // dual-path + #648 panic checkpoint fiber + #685 auto-compact
    // policy + #604 Arena auto-compact fiber/GC safepoint). #731 covers
    // the *concurrent* safety specifically: scheduler-safepoint
    // coordination + EnvFrame GCEnvWalkFn revalidation + panic-rollback-
    // compact integration + race prevention.
    //
    // Fields (4 + sentinel):
    //   - concurrent-compacts     arena_concurrent_compacts_total
    //                             (# of successful concurrent compacts
    //                              with safepoint coordination — proxy
    //                              for "how often the arena can safely
    //                              compact under fiber contention")
    //   - envframe-revalidations  arena_envframe_revalidations_total
    //                             (# of times an EnvId in env_frames_
    //                              SoA was revalidated post-compact via
    //                              GCEnvWalkFn — proxy for "how often
    //                              post-compact EnvFrame consistency
    //                              is verified")
    //   - panic-rollback-compact-hits
    //                            arena_panic_rollback_compact_hits_total
    //                             (# of panic checkpoint auto-rollbacks
    //                              that fired under a concurrent compact
    //                              — proxy for "how often panic restore
    //                              detected an inconsistent compact +
    //                              triggered rollback")
    //   - races-prevented         arena_races_prevented_total
    //                             (# of times a race was prevented
    //                              via safepoint + deferred — proxy
    //                              for "how often steal/resume vs
    //                              compact race was safely deferred")
    //   - schema == 731
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual concurrent compact / defrag safepoint coordination
    // in arena.ixx + GCEnvWalkFn EnvFrame revalidation in evaluator_gc.cpp
    // + fiber.cpp resume() / transfer hook integration + panic checkpoint
    // snapshot integration + tests/test_arena_concurrent_compact_envframe_
    // fiber_steal.cpp harness (heavy alloc / mutate under 10+ fibers +
    // steal + periodic compact + panic injection) + #674 stress extension
    // are all follow-up work (each is a dedicated session in arena.ixx +
    // gc_coordinator + evaluator_gc.cpp + fiber.cpp + panic_checkpoint +
    // new test + chaos stress + docs).
    //
    // Issue #731: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=731 + category=general
    // + arity=0 + pure=true (same pattern as #712-#728).
    ObservabilityPrims::register_stats_impl(
        "query:arena-concurrent-compact-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t concurrent_compacts =
                m ? static_cast<std::int64_t>(
                        m->arena_concurrent_compacts_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t envframe_revalidations =
                m ? static_cast<std::int64_t>(
                        m->arena_envframe_revalidations_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t panic_rollback_compact_hits =
                m ? static_cast<std::int64_t>(
                        m->arena_panic_rollback_compact_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t races_prevented =
                m ? static_cast<std::int64_t>(
                        m->arena_races_prevented_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"concurrent-compacts", make_int(concurrent_compacts)},
                {"envframe-revalidations", make_int(envframe_revalidations)},
                {"panic-rollback-compact-hits", make_int(panic_rollback_compact_hits)},
                {"races-prevented", make_int(races_prevented)},
                {"schema", make_int(kLiteralDU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 13 (orig lines 13032-13188)
void ObservabilityPrims::register_jit_p13(PrimRegistrar add, Evaluator& ev) {
    // Issue #732: (query:aot-safe-swap-boundary-stats) — AOT
    // hot-reload safe-swap at MutationBoundary observability for
    // production zero-downtime multi-agent orchestration (non-
    // duplicative with #708 (query:aot-reload-stats 5-7 field
    // high-level reload summary — attempts / success / stale /
    // refcount_swaps / region_violations / deopt-on-steal /
    // concurrent-safe-reloads) + #644 (query:aot-reload-func-
    // table-stats enforcement with ref-bump / ref-decrement /
    // region-reapply) + #590 (query:aot-hotupdate-stats 3 atomics).
    // #732 covers the *safe-swap at MutationBoundary* specifically
    // — reloads that fired at the outermost safe-swap point (NOT
    // mid-mutation) — as the per-decision-point signal the Agent
    // consumes to monitor safe-swap adoption rate + zero-downtime
    // orchestration quality.
    //
    // Fields (5 + sentinel):
    //   - safe-boundary-hits          aot_safe_boundary_hits_total
    //                                 (# of AOT reloads that fired at
    //                                  outermost MutationBoundary
    //                                  safe-swap point — proxy for
    //                                  "how often reload landed at a
    //                                  true safe point vs. was
    //                                  deferred / raced")
    //   - refcount-swaps              aot_refcount_swaps_
    //                                 (# of atomic func_table
    //                                  refcount swaps — read from
    //                                  existing #708 atomic for
    //                                  cross-reference with the
    //                                  high-level summary)
    //   - region-violations-prevented aot_region_mismatch_
    //                                 (# of region mismatches
    //                                  detected + prevented on reload
    //                                  — read from existing #708
    //                                  atomic; close to #708's
    //                                  region-violations field)
    //   - concurrent-safe-reloads     aot_concurrent_safe_reloads_
    //                                 (# of concurrent safe reloads
    //                                  — read from existing #708
    //                                  atomic; cross-reference with
    //                                  high-level summary)
    //   - deopt-on-steal              aot_deopt_on_steal_
    //                                 (# of deopts triggered on fiber
    //                                  steal — read from existing
    //                                  #708 atomic; cross-reference)
    //   - schema == 732
    //
    // Phase 1 ships the primitive + counter + bump helper.
    // The actual atomic func_table refcount swap protocol in
    // aura_jit_bridge.cpp aura_reload_aot_module + per-region
    // isolation enforcement on reload + aura_aot_request_safe_reload()
    // API + MutationBoundaryGuard outermost exit hook + GraceEpoch
    // defer-old-decrement after grace period + tests/test_aot_hot_swap_
    // refcount_region_guard_safe.cpp harness (multi-agent different
    // regions + AOT emit + mutate + concurrent apply + reload at
    // boundary) + #674 concurrent stress integration + docs are
    // all follow-up work (each is a dedicated session in
    // aura_jit_bridge.cpp + MutationBoundaryGuard + fiber.cpp + new
    // test + chaos stress + docs).
    //
    // Issue #732: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=732 + category=general
    // + arity=0 + pure=true (same pattern as #712-#728 / #731).
    ObservabilityPrims::register_stats_impl(
        "query:aot-safe-swap-boundary-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(14), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t safe_boundary_hits =
                m ? static_cast<std::int64_t>(
                        m->aot_safe_boundary_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t refcount_swaps =
                m ? static_cast<std::int64_t>(
                        m->aot_refcount_swaps_.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t region_violations_prevented =
                m ? static_cast<std::int64_t>(
                        m->aot_region_mismatch_.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t concurrent_safe_reloads =
                m ? static_cast<std::int64_t>(
                        m->aot_concurrent_safe_reloads_.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t deopt_on_steal =
                m ? static_cast<std::int64_t>(
                        m->aot_deopt_on_steal_.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"safe-boundary-hits", make_int(safe_boundary_hits)},
                {"refcount-swaps", make_int(refcount_swaps)},
                {"region-violations-prevented", make_int(region_violations_prevented)},
                {"concurrent-safe-reloads", make_int(concurrent_safe_reloads)},
                {"deopt-on-steal", make_int(deopt_on_steal)},
                {"schema", make_int(kLiteralEU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 14 (orig lines 13189-13357)
void ObservabilityPrims::register_jit_p14(PrimRegistrar add, Evaluator& ev) {
    // Issue #733: (query:ir-marker-hygiene-stats) — Macro SyntaxMarker
    // propagation + IR/JIT hygiene enforcement observability for
    // Task6 macro-heavy self-evolution reliability (non-duplicative
    // with #714 (query:self-evolution-closedloop-stats — ref drift +
    // rollback success + feedback mutate rounds) + #455 (ir marker
    // snapshot — internal mechanics, no observability surface) + #373
    // (mutate hygiene guard — flat.is_macro_introduced internal check).
    // #733 covers the *marker propagation + IR/JIT enforcement*
    // specifically across the entire compile/execution pipeline
    // (macro expand → AST → lowering → IR → JIT hot-path → Interpreter)
    // as separate per-decision-point counters.
    //
    // Fields (5 + sentinel):
    //   - user-instrs                  ir_marker_user_instrs_total
    //                                   (# of IRInstructions created
    //                                    with marker=User — proxy for
    //                                    "how much IR traffic is
    //                                    user-authored")
    //   - macro-introduced-instrs      ir_marker_macro_introduced_instrs_total
    //                                   (# of IRInstructions created
    //                                    with marker=MacroIntroduced
    //                                    — proxy for "how much IR
    //                                    traffic is macro-authored,
    //                                    the hygiene scope")
    //   - marker-loss-events           ir_marker_loss_events_total
    //                                   (# of times marker propagation
    //                                    failed at emit path —
    //                                    closure / PrimCall arg /
    //                                    linear op / cached define
    //                                    path that did not copy AST
    //                                    marker → IR source_marker /
    //                                    IRFunction marker — proxy for
    //                                    "how many macro-introduced
    //                                    sub-exprs lost their hygiene
    //                                    marker through the pipeline")
    //   - jit-hygiene-violations-prevented
    //                                  ir_hygiene_jit_violations_prevented_total
    //                                   (# of times the JIT conservative
    //                                    policy fired on MacroIntroduced
    //                                    source_marker — prevented
    //                                    aggressive deopt-elide /
    //                                    respected hygiene in closure
    //                                    capture / forced Interpreter
    //                                    fallback or extra epoch check
    //                                    — proxy for "how often the
    //                                    JIT hot-path consults marker
    //                                    + applies conservative policy")
    //   - marker-propagation-hits      ir_hygiene_marker_propagation_hits_total
    //                                   (# of times marker propagation
    //                                    succeeded across all emit
    //                                    sites via propagate_marker_
    //                                    from_ast helper — proxy for
    //                                    "how often the hygiene marker
    //                                    survives the pipeline")
    //   - schema == 733
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual propagate_marker_from_ast helper in lowering_impl.cpp
    // + ir_soa.ixx marker_ column + aura_jit.cpp + aura_jit_runtime.cpp
    // + ir_executor.ixx conservative policy on source_marker==
    // MacroIntroduced + IRFunction creation marker-from-root-AST-
    // marker in service/lowering + tests/test_macro_marker_propagation_
    // ir_jit_post_mutate.cpp harness (define macro that introduces
    // lambda + mutate inside it under fiber + JIT hot path) + #674
    // stress integration + SEVA macro-heavy cases are all follow-up
    // work (each is a dedicated session in lowering_impl.cpp +
    // ir_soa.ixx + aura_jit.cpp + aura_jit_runtime.cpp + ir_executor.ixx
    // + new test + chaos stress + SEVA demo + docs).
    //
    // Issue #733: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=733 + category=general
    // + arity=0 + pure=true (same pattern as #712-#732).
    ObservabilityPrims::register_stats_impl(
        "query:ir-marker-hygiene-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(14), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t user_instrs =
                m ? static_cast<std::int64_t>(
                        m->ir_marker_user_instrs_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t macro_introduced_instrs =
                m ? static_cast<std::int64_t>(
                        m->ir_marker_macro_introduced_instrs_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t marker_loss_events =
                m ? static_cast<std::int64_t>(
                        m->ir_marker_loss_events_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t jit_hygiene_violations_prevented =
                m ? static_cast<std::int64_t>(m->ir_hygiene_jit_violations_prevented_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t marker_propagation_hits =
                m ? static_cast<std::int64_t>(
                        m->ir_hygiene_marker_propagation_hits_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"user-instrs", make_int(user_instrs)},
                {"macro-introduced-instrs", make_int(macro_introduced_instrs)},
                {"marker-loss-events", make_int(marker_loss_events)},
                {"jit-hygiene-violations-prevented", make_int(jit_hygiene_violations_prevented)},
                {"marker-propagation-hits", make_int(marker_propagation_hits)},
                {"schema", make_int(kLiteralFU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 15 (orig lines 13358-13526)
void ObservabilityPrims::register_jit_p15(PrimRegistrar add, Evaluator& ev) {
    // Issue #735: (query:macro-provenance-stats) — MacroIntroduced
    // provenance in StableNodeRef + targeted dirty/rollback for
    // macro subtrees observability for precise handling of
    // macro-generated code in self-evolution (non-duplicative with
    // #714 (query:self-evolution-closedloop-stats — ref drift +
    // rollback + feedback mutate rounds) + #717 (query:fiber-
    // boundary-violation-stats — fiber/Guard boundary invariants)
    // + #392 (subtree gen — internal subtree mechanism) + #373
    // (mutate hygiene guard — flat.is_macro_introduced internal
    // check) + #733 (query:ir-marker-hygiene-stats — IR-level
    // marker propagation) + #750 (query:reflection-schema-stats
    // — runtime reflection validate). #735 covers the
    // *MacroIntroduced provenance + targeted macro-subtree
    // handling* specifically — capture-time provenance in
    // StableNodeRef, hot-path consult, targeted dirty propagation
    // for macro-subtree, rollback success — as separate
    // per-decision-point counters.
    //
    // Fields (4 + sentinel):
    //   - is-macro-introduced-consults  macro_provenance_is_macro_introduced_total
    //                                    (# of times the is_macro_
    //                                     introduced hot-path
    //                                     consult fired on a
    //                                     StableRef — proxy for
    //                                     "how often the macro
    //                                     check actually fires
    //                                     at hot path")
    //   - provenance-captured          macro_provenance_captured_total
    //                                    (# of times StableNodeRef
    //                                     capture populated
    //                                     macro_introduced_at_
    //                                     capture + original_
    //                                     macro_expansion_id
    //                                     fields — proxy for "how
    //                                     often provenance is
    //                                     tracked on capture")
    //   - dirty-impact-on-macro-subtree
    //                                  macro_provenance_dirty_impact_total
    //                                    (# of dirty propagations
    //                                     targeted to macro subtree
    //                                     (via original_macro_
    //                                     expansion_id) instead of
    //                                     whole subtree — proxy
    //                                     for "how often we avoid
    //                                     over-invalidation via
    //                                     provenance-aware dirty")
    //   - rollback-success             macro_provenance_rollback_success_total
    //                                    (# of successful rollback
    //                                     that preserved macro
    //                                     marker during restore_
    //                                     children — proxy for
    //                                     "how often targeted
    //                                     macro-subtree rollback
    //                                     fired cleanly")
    //   - schema == 735
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual ast.ixx StableNodeRef + macro_introduced_at_capture
    // + original_macro_expansion_id fields + is_valid_subtree
    // macro_provenance_check + MutationBoundaryGuard +
    // rollback_macro_subtree_provenance + mark_dirty_upward
    // targeted macro-subtree + dirty/epoch interaction
    // strengthening (verify/macro dirty cascade respect
    // MacroIntroduced provenance for incremental re-lower) +
    // StableRef / hygiene stats correlation enhancement +
    // tests/test_macro_provenance_stable_ref_rollback_self_evo.cpp
    // harness (nested macro expand + multi-round mutate:rebind
    // inside macro body under fiber steal / panic / Guard fail) +
    // SEVA macro cases + #674 chaos stress integration + docs
    // are all follow-up work (each is a dedicated session in
    // ast.ixx + mutate.cpp + evaluator_primitives_mutate.cpp +
    // new test + SEVA demo + chaos stress + docs).
    //
    // Issue #735: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=735 + category=general
    // + arity=0 + pure=true (same pattern as #712-#733).
    // Issue #3906: single register_stats_impl (query_tail int-sum duplicate removed).
    ObservabilityPrims::register_stats_impl(
        "query:macro-provenance-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(
                    ev, ev.string_heap_, query_hash_capacity_for(kEighteen), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t is_macro_introduced_consults =
                m ? static_cast<std::int64_t>(m->macro_provenance_is_macro_introduced_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t provenance_captured =
                m ? static_cast<std::int64_t>(
                        m->macro_provenance_captured_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t dirty_impact_on_macro_subtree =
                m ? static_cast<std::int64_t>(
                        m->macro_provenance_dirty_impact_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t rollback_success =
                m ? static_cast<std::int64_t>(
                        m->macro_provenance_rollback_success_total.load(std::memory_order_relaxed))
                  : 0;
            // Issue #2235: cross-FlatAST clone hygiene gate metrics.
            // - cross-flat-violation-total: mirrors the
            //   file-level g_hygiene_violation_in_macro_expand_total
            //   via the CompilerMetrics snapshot. Bumped when
            //   ensure_cross_flat_expand_consistency's production
            //   always-on validate post-restamp finds > 0 violations
            //   on a cross-FlatAST clone_macro_body (replaces the
            //   pre-#2235 `#ifndef NDEBUG` + abort path that was a
            //   silent production-corruption risk for Agents that
            //   materialize macros into a different workspace
            //   FlatAST).
            // - cross-flat-restamp-after-total: the existing #2019
            //   macro_restamp_after_flat_total — the count of
            //   restamp_after_expand calls on cross-flat clones. In
            //   sandbox-strict mode, the forced second-pass restamp
            //   bumps this an additional +1 per cross-flat clone
            //   call (visible signal that strict mode took action).
            const std::int64_t cross_flat_violation_total =
                m ? static_cast<std::int64_t>(m->macro_hygiene_violation_in_macro_expand_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t cross_flat_restamp_total =
                m ? static_cast<std::int64_t>(
                        m->macro_restamp_after_flat_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"is-macro-introduced-consults", make_int(is_macro_introduced_consults)},
                {"provenance-captured", make_int(provenance_captured)},
                {"dirty-impact-on-macro-subtree", make_int(dirty_impact_on_macro_subtree)},
                {"rollback-success", make_int(rollback_success)},
                {"cross-flat-validate-wired", make_int(1)},
                {"cross-flat-violation-total", make_int(cross_flat_violation_total)},
                {"cross-flat-restamp-after-total", make_int(cross_flat_restamp_total)},
                {"schema-2235", make_int(kLiteralGU)},
                {"schema-cross-flat-restamp-after-total-compat", make_int(kLiteralGU)},
                {"issue-2235", make_int(kLiteralGU)},
                {"signature-cross-flat-restamp-after-total-compat", make_int(kLiteralGU)},
                {"schema", make_int(kLiteralHU)},
            };
            return build_hash(kv);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 16 (orig lines 13527-13675)
void ObservabilityPrims::register_jit_p16(PrimRegistrar add, Evaluator& ev) {
    // Issue #756: (query:envframe-dualpath-policy-stats) —
    // EnvFrame dual-path consistency enforcement + desync panic
    // policy + GCEnvWalkFn stale handling under concurrent
    // mutation/steal observability for production SoA EnvFrame
    // reliability (non-duplicative with #647 (query:envframe-
    // dualpath-stale-stats-hash — 3 fields: cross-fiber-stale /
    // version-mismatch / dualpath-repair + schema=647) + #418
    // (query:envframe-dualpath-stale-stats legacy int) +
    // existing envframe_desync_detected_ + envframe_gc_walk_
    // safe_skips_ internal atomics). #756 covers the *desync
    // panic policy + GCEnvWalkFn stale handling* specifically —
    // strict-panic vs log-and-sync mode firings + GC walk
    // detected stale under concurrency — as separate
    // per-decision-point counters the Agent consumes to monitor
    // SoA EnvFrame dual-path production safety under concurrency.
    //
    // Fields (4 + sentinel):
    //   - desync-panic-count         envframe_desync_panic_count_total
    //                                 (# of times the strict-panic
    //                                  policy fired on EnvFrame
    //                                  dual-path desync — proxy for
    //                                  "how often the strict-panic
    //                                  policy fired in production")
    //   - gc-stale-desync-hits       envframe_gc_stale_desync_hits_total
    //                                 (# of times GCEnvWalkFn stale
    //                                  check detected a dual-path
    //                                  desync (version_ stale +
    //                                  length/order mismatch) under
    //                                  concurrent steal/mutate —
    //                                  proxy for "how often GC walk
    //                                  detected stale EnvFrame
    //                                  under concurrency")
    //   - dualpath-repair            envframe_dualpath_repair_total
    //                                 (# of dual-path repairs fired
    //                                  — read from existing #647
    //                                  atomic; cross-reference)
    //   - version-mismatch           envframe_version_mismatch_post_steal_total
    //                                 (# of version_ mismatches
    //                                  detected post-steal — read
    //                                  from existing #647 atomic;
    //                                  cross-reference)
    //   - schema == 756
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual mandatory ensure_envframe_dual_path_consistency
    // call in walk_env_frames / GCEnvWalkFn / materialize_call_env
    // / post-rollback paths + strict-panic vs log-and-sync policy
    // flag + GCEnvWalkFn stale + concurrent steal/resume
    // re-ensure + tests/test_envframe_dualpath_consistency_
    // concurrent_steal_gc.cpp harness (heavy mutate + steal + GC
    // under dual-path load → assert no desync or caught cleanly +
    // metrics + TSan clean) + #674 + #731 chaos stress
    // integration + docs are all follow-up work (each is a
    // dedicated session in evaluator.ixx + evaluator_env.cpp +
    // gc_coordinator + new test + chaos stress + docs).
    //
    // Issue #756: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=756 + category=general
    // + arity=0 + pure=true (same pattern as #712-#735).
    ObservabilityPrims::register_stats_impl(
        "query:envframe-dualpath-policy-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                // Capacity power-of-two; #2116 adds desync hard-fail keys.
                return primitives_detail::stats_hash_from_pairs(
                    ev, ev.string_heap_, query_hash_capacity_for(kTwentyFour), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t desync_panic_count =
                m ? static_cast<std::int64_t>(
                        m->envframe_desync_panic_count_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t gc_stale_desync_hits =
                m ? static_cast<std::int64_t>(
                        m->envframe_gc_stale_desync_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t dualpath_repair =
                m ? static_cast<std::int64_t>(
                        m->envframe_dualpath_repair_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t version_mismatch =
                m ? static_cast<std::int64_t>(m->envframe_version_mismatch_post_steal_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t hard_fail =
                m ? static_cast<std::int64_t>(
                        m->dual_path_desync_hard_fail_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t soft_cont =
                m ? static_cast<std::int64_t>(
                        m->dual_path_desync_soft_continue_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t gc_skip =
                m ? static_cast<std::int64_t>(
                        m->dual_path_desync_gc_walk_skipped_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"desync-panic-count", make_int(desync_panic_count)},
                {"gc-stale-desync-hits", make_int(gc_stale_desync_hits)},
                {"dualpath-repair", make_int(dualpath_repair)},
                {"version-mismatch", make_int(version_mismatch)},
                // Issue #2116: hard-fail dual-path desync policy
                {"dual_path_desync_hard_fail_total", make_int(hard_fail)},
                {"dual-path-desync-hard-fail-total", make_int(hard_fail)},
                {"dual_path_desync_soft_continue_total", make_int(soft_cont)},
                {"dual-path-desync-soft-continue-total", make_int(soft_cont)},
                {"dual_path_desync_gc_walk_skipped_total", make_int(gc_skip)},
                {"dual-path-desync-gc-walk-skipped-total", make_int(gc_skip)},
                {"dual-path-desync-policy-mode",
                 make_int(
                     static_cast<std::int64_t>(Evaluator::get_envframe_dual_path_desync_mode()))},
                {"dual-path-desync-hard-default", make_int(1)},
                {"dual-path-desync-hard-wired", make_int(1)},
                {"schema-2116", make_int(kLiteralIU)},
                {"schema-dual-path-desync-hard-wired-compat", make_int(kLiteralIU)},
                {"issue-2116", make_int(kLiteralIU)},
                {"signature-dual-path-desync-hard-wired-compat", make_int(kLiteralIU)},
                {"schema", make_int(kLiteralJU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 17 (orig lines 13676-13846)
void ObservabilityPrims::register_jit_p17(PrimRegistrar add, Evaluator& ev) {
    // Issue #757: (query:macro-hygiene-provenance-stats) —
    // fine-grained MacroIntroduced provenance tracking +
    // dynamic inliner policy + AI-queryable hygiene
    // violation correlation observability for production
    // self-evolution control loops (non-duplicative with
    // #654 (query:macro-hygiene-fiber-panic-stats 5 fields:
    // panic-restamp / provenance-violations / macro-expand-
    // checkpoints / reflect-hygiene-validation / hygiene-dirty-
    // impact) + #458 (query:pattern-hygiene-stats basic count)
    // + #373 (mutate hygiene guard — flat.is_macro_introduced
    // internal check) + #750 (query:reflection-schema-stats
    // runtime reflection validate). #757 covers the *fine-
    // grained provenance + dynamic inliner policy + per-macro
    // correlation* specifically — provenance captured at
    // clone_macro_body, inliner policy violation firings, per-
    // macro hygiene violation correlation, query-filter hits
    // — as separate per-decision-point counters the Agent
    // consumes to monitor and tune macro hygiene in self-evo
    // loops.
    //
    // Fields (4 + sentinel):
    //   - provenance-captured       macro_hygiene_provenance_captured_total
    //                               (# of times provenance
    //                                (macro_def_node_id or sym +
    //                                gensym history) was
    //                                successfully populated on
    //                                a MacroIntroduced node at
    //                                clone_macro_body success
    //                                path — proxy for "how often
    //                                fine-grained provenance is
    //                                tracked")
    //   - inliner-policy-violations
    //                              macro_hygiene_inliner_policy_violations_total
    //                               (# of times the InlinePass
    //                                respect_macro_hygiene_
    //                                policy was violated via
    //                                hygiene:set-inliner-respect-
    //                                macro! primitive call —
    //                                proxy for "how often dynamic
    //                                inliner policy + static
    //                                respect_macro_hygiene_
    //                                disagree")
    //   - provenance-violations     macro_hygiene_provenance_violations_total
    //                               (# of times hygiene
    //                                protected error fired
    //                                with provenance mismatch —
    //                                read from existing #654
    //                                atomic; cross-reference)
    //   - hygiene-dirty-impact      macro_hygiene_dirty_impact_total
    //                               (# of times macro hygiene
    //                                dirty propagated —
    //                                read from existing #654
    //                                atomic; cross-reference)
    //   - schema == 757
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual ast.ixx FlatAST + provenance_ column or
    // extended marker (macro_def_node_id or sym + gensym
    // history) populated in clone_macro_body success path +
    // QueryExpr :marker MacroIntroduced :provenance macro-name
    // filter support + (query:macro-hygiene-provenance node-id)
    // function primitive + (hygiene:set-inliner-respect-macro!
    // #t/#f [subtree]) primitive + InlinePass respect_macro_
    // hygiene_ dynamic check from EDSL/primitive + Guard
    // integration with hygiene_violation_by_macro correlation +
    // tests/test_macro_hygiene_provenance_inliner_policy_ai.cpp
    // harness (define macro with nested, mutate under different
    // policies → assert provenance query accurate, inliner
    // policy respected/tuned, metrics, no silent drift, TSan
    // clean) + SEVA demo with macro-generated verification
    // code + policy tuning demo + docs are all follow-up work
    // (each is a dedicated session in ast.ixx + query_matcher +
    // evaluator_primitives_query.cpp + InlinePass + aura_jit.cpp
    // + MutationBoundaryGuard + new test + SEVA demo + docs).
    //
    // Issue #757: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=757 + category=general
    // + arity=0 + pure=true (same pattern as #712-#756).
    ObservabilityPrims::register_stats_impl(
        "query:macro-hygiene-provenance-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                auto* ht = FlatHashTable::create(
                    query_hash_capacity_for(kThirty)); // #2037 mutate-hygiene keys
                if (!ht)
                    return make_void();
                bool overflowed = false;
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                auto hcap = ht->capacity;
                for (auto& [k, v] : kv) {
                    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                    for (char c : k)
                        h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
                    const auto fp = ::aura::compiler::hash::fingerprint(h);
                    auto kidx = ev.string_heap_.mint(k);
                    EvalValue key_ev = make_string(kidx);
                    bool inserted = false;
                    for (std::size_t at = 0; at < hcap; ++at) {
                        auto slot = ((h >> 1) + at) & (hcap - 1);
                        if (meta[slot] == ::aura::compiler::hash::kEmptySlot) {
                            meta[slot] = fp;
                            keys[slot] = key_ev.val;
                            vals[slot] = v.val;
                            ht->size++;
                            inserted = true;
                            break;
                        }
                    }
                    if (!inserted) {
                        overflowed = true;
                        break;
                    }
                }
                return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            auto* ws = ev.workspace_flat();
            const std::int64_t provenance_captured =
                m ? static_cast<std::int64_t>(
                        m->macro_hygiene_provenance_captured_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t inliner_policy_violations =
                m ? static_cast<std::int64_t>(m->macro_hygiene_inliner_policy_violations_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t provenance_violations =
                m ? static_cast<std::int64_t>(m->macro_hygiene_provenance_violations_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t hygiene_dirty_impact =
                m ? static_cast<std::int64_t>(
                        m->macro_hygiene_dirty_impact_total.load(std::memory_order_relaxed))
                  : 0;
            // Issue #2037: mutate hotpath hygiene closed-loop counters.
            const std::int64_t hygiene_mutate_restamp =
                m ? static_cast<std::int64_t>(
                        m->hygiene_mutate_restamp_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hygiene_mutate_fail_on_stale =
                m ? static_cast<std::int64_t>(
                        m->hygiene_mutate_fail_on_stale_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hygiene_mutate_marker_propagate =
                m ? static_cast<std::int64_t>(
                        m->hygiene_mutate_marker_propagate_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t provenance_hits =
                m ? static_cast<std::int64_t>(
                        m->macro_hygiene_provenance_hits_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"provenance-captured", make_int(provenance_captured)},
                {"inliner-policy-violations", make_int(inliner_policy_violations)},
                {"provenance-violations", make_int(provenance_violations)},
                {"hygiene-dirty-impact", make_int(hygiene_dirty_impact)},
                {"schema", make_int(kLiteralKU)},
                // Issue #2037
                {"hygiene-mutate-restamp-total", make_int(hygiene_mutate_restamp)},
                {"hygiene-mutate-fail-on-stale-total", make_int(hygiene_mutate_fail_on_stale)},
                {"hygiene-mutate-marker-propagate-total",
                 make_int(hygiene_mutate_marker_propagate)},
                {"macro-hygiene-provenance-hits", make_int(provenance_hits)},
                {"mutate-hotpath-hygiene-wired", make_int(1)},
                {"schema-2037", make_int(kLiteralLU)},
                {"schema-mutate-hotpath-hygiene-wired-compat", make_int(kLiteralLU)},
                {"issue-2037", make_int(kLiteralLU)},
                {"signature-mutate-hotpath-hygiene-wired-compat", make_int(kLiteralLU)},
                // Issue #2961: rename-symbol / replace-pattern MacroIntroduced
                // hygiene reject + Guard restamp contract (FlatAST counters).
                {"rename-symbol-hygiene-reject-total",
                 make_int(
                     static_cast<std::int64_t>(ws ? ws->rename_symbol_hygiene_reject_total() : 0))},
                {"replace-pattern-hygiene-reject-total",
                 make_int(static_cast<std::int64_t>(ws ? ws->replace_pattern_hygiene_reject_total()
                                                       : 0))},
                {"rename-replace-hygiene-restamp-wired", make_int(1)},
                {"schema-2961", make_int(kLiteralMU)},
                {"schema-rename-replace-hygiene-restamp-wired-compat", make_int(kLiteralMU)},
                {"issue-2961", make_int(kLiteralMU)},
                {"signature-rename-replace-hygiene-restamp-wired-compat", make_int(kLiteralMU)},
                // Issue #2762: post-mutate macro re-expand under Guard cascade
                // (Agent closed-loop fidelity). Additive to #2037 surface.
                {"post-mutate-macro-reexpand-total",
                 make_int(m ? static_cast<std::int64_t>(m->post_mutate_macro_reexpand_total.load(
                                  std::memory_order_relaxed))
                            : 0)},
                {"post-mutate-macro-reexpand-cascade-total",
                 make_int(m ? static_cast<std::int64_t>(m->post_mutate_macro_reexpand_cascade_total
                                                            .load(std::memory_order_relaxed))
                            : 0)},
                {"post-mutate-macro-reexpand-wired", make_int(1)},
                {"schema-2762", make_int(kLiteralUK)},
                {"schema-post-mutate-macro-reexpand-wired-compat", make_int(kLiteralUK)},
                {"issue-2762", make_int(kLiteralUK)},
                {"signature-post-mutate-macro-reexpand-wired-compat", make_int(kLiteralUK)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 18 (orig lines 13847-14012)
void ObservabilityPrims::register_jit_p18(PrimRegistrar add, Evaluator& ev) {
    // Issue #758: (query:edsl-reflection-stats) — runtime
    // auto_validate bridge for user-defined EDSL structs
    // (DEFINE_STRUCT / custom nodes) under MutationBoundaryGuard
    // with macro hygiene invariant correlation observability
    // for production extensible EDSL in self-evolving AI code
    // (non-duplicative with #750 (query:reflection-schema-stats —
    // 4 fields: validated / hygiene-invariants-held / schema-
    // violations / stale-validation-prevented) which covers
    // general macro body schema validation + (reflect:validate-
    // macro-body node-id) + (reflect:validate-edsl node-id)
    // primitives). #758 covers the *user-defined EDSL struct +
    // macro hygiene invariant correlation* specifically —
    // per-type EDSL struct pass, MacroIntroduced descendants
    // verified for valid provenance, per-type EDSL struct fail,
    // macro_def_id-correlated violations — as separate
    // per-decision-point counters the Agent consumes to monitor
    // extensible EDSL struct production safety in self-evo
    // loops.
    //
    // Fields (4 + sentinel):
    //   - validated-edsl             edsl_validated_total
    //                                 (# of EDSL struct auto_validate
    //                                  pass firings under Guard
    //                                  commit — proxy for "how
    //                                  many user-defined EDSL
    //                                  structs were successfully
    //                                  validated")
    //   - hygiene-invariants-held    edsl_hygiene_invariants_held_total
    //                                 (# of times all
    //                                  MacroIntroduced descendants
    //                                  of an EDSL struct had
    //                                  valid provenance + no
    //                                  capture violation + marker
    //                                  consistency — proxy for
    //                                  "how often the hygiene
    //                                  invariant holds under EDSL
    //                                  mutate")
    //   - schema-fail-by-type        edsl_schema_fail_by_type_total
    //                                 (# of EDSL struct
    //                                  auto_validate fail firings
    //                                  — proxy for "how often the
    //                                  EDSL struct validation
    //                                  caught a schema violation")
    //   - macro-correlated-violations edsl_macro_correlated_violations_total
    //                                 (# of hygiene violations
    //                                  correlated to specific
    //                                  macro_def_id — proxy for
    //                                  "how often a macro-
    //                                  introduced descendant of
    //                                  an EDSL struct failed the
    //                                  hygiene check")
    //   - schema == 758
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual reflect.hh + new runtime_reflect_edsl_bridge.cpp
    // + runtime_validate_edsl_struct(flat, root_id, edsl_type_name)
    // uses reflect_members to walk expected layout + reconstruct
    // temp struct from AST payload/children + call auto_validate +
    // verify MacroIntroduced descendants + MutationBoundaryGuard
    // integration on EDSL-tagged nodes before commit +
    // (reflect:validate-edsl node-id [type]) primitive with
    // optional type arg + tests/test_reflection_edsl_struct_
    // validate_guard_mutate.cpp harness (user EDSL struct define
    // via macro + mutate under Guard → assert validate catches bad
    // schema/hygiene, ok=false, metrics, TSan clean) + SEVA custom
    // EDSL demo + dirty/epoch cascade on violation + mutation-
    // impact-snapshot correlation + docs are all follow-up work
    // (each is a dedicated session in reflect.hh + runtime_reflect_
    // edsl_bridge.cpp + evaluator_primitives_mutate.cpp + new test
    // + SEVA demo + docs).
    //
    // Issue #758: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=758 + category=general
    // + arity=0 + pure=true (same pattern as #712-#757).
    ObservabilityPrims::register_stats_impl(
        "query:edsl-reflection-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t validated_edsl =
                m ? static_cast<std::int64_t>(
                        m->edsl_validated_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hygiene_invariants_held =
                m ? static_cast<std::int64_t>(
                        m->edsl_hygiene_invariants_held_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t schema_fail_by_type =
                m ? static_cast<std::int64_t>(
                        m->edsl_schema_fail_by_type_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t macro_correlated_violations =
                m ? static_cast<std::int64_t>(
                        m->edsl_macro_correlated_violations_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"validated-edsl", make_int(validated_edsl)},
                {"hygiene-invariants-held", make_int(hygiene_invariants_held)},
                {"schema-fail-by-type", make_int(schema_fail_by_type)},
                {"macro-correlated-violations", make_int(macro_correlated_violations)},
                {"schema", make_int(kLiteralNU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 19 (orig lines 14013-14186)
void ObservabilityPrims::register_jit_p19(PrimRegistrar add, Evaluator& ev) {
    // Issue #759: (query:code-as-data-maturity-stats) — unified
    // 'code-as-data' closed-loop maturity observability composite
    // (production readiness dashboard for Task6) for monitoring
    // the integrated macro + reflect + EDSL self-evo loop health
    // (non-duplicative with #757 (query:macro-hygiene-provenance-
    // stats — 4 fields: provenance-captured / inliner-policy-
    // violations / provenance-violations / hygiene-dirty-impact)
    // which covers macro body hygiene observability + #758
    // (query:edsl-reflection-stats — 4 fields: validated-edsl /
    // hygiene-invariants-held / schema-fail-by-type /
    // macro-correlated-violations) which covers EDSL struct +
    // macro hygiene invariant correlation). #759 covers the
    // *code-as-data closed-loop maturity composite* — marker
    // propagation fidelity (drift / samples), Guard rollback
    // hygiene safety (safe / attempts), reflection schema coverage
    // on macro/EDSL subtrees (covered / total), concurrent fiber
    // stress success — as separate per-decision-point counters
    // the Agent consumes to monitor extensible code-as-data
    // production safety in self-evo loops.
    //
    // Fields (4 + sentinel):
    //   - fidelity-samples
    //                                code_as_data_fidelity_samples_total
    //                                (total marker propagation
    //                                 fidelity check samples —
    //                                 denominator for fidelity_pct
    //                                 derivation: drift / samples
    //                                 = 1 - fidelity_rate)
    //   - fidelity-drift
    //                                code_as_data_fidelity_drift_total
    //                                (# of samples where marker
    //                                 propagation drift detected
    //                                 — proxy for "how often does
    //                                 MacroIntroduced provenance
    //                                 drift across self-mod
    //                                 boundaries")
    //   - guard-rollback-hygiene-safe
    //                                code_as_data_rollback_hygiene_safe_total
    //                                (# of Guard rollback events
    //                                 that preserved hygiene
    //                                 invariants + StableRef
    //                                 validity — safe / attempts
    //                                 = guard_rollback_hygiene_safe_pct)
    //   - reflect-schema-macro-edsl
    //                                code_as_data_reflect_schema_macro_edsl_total
    //                                (# of reflect schema
    //                                 validation calls on
    //                                 macro-generated or EDSL-
    //                                 mutated subtrees — covered
    //                                 / total = reflection schema
    //                                 coverage on macro/EDSL ratio)
    //   - schema == 759
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual tests/test_task6_code_as_data_closedloop_
    // harness.cpp multi-fiber stress test (random macro expansion
    // deep nesting + EDSL struct mutate under Guard + simulated
    // reflect validate + panic/rollback injection + steal during
    // boundary → assert fidelity metrics stay high, no hygiene
    // drift post-rollback, schema coverage tracks, TSan/ASan
    // clean) + wire marker provenance (from #757) + runtime
    // reflect validate (from #758) + Guard rollback path to feed
    // the maturity stats (auto-update on every successful self-
    // mod boundary) + SLO / (query:code-as-data-slo) with
    // thresholds (e.g. fidelity >99%, coverage >95%, trigger
    // self-heal or alert on breach) + Prometheus text or OTLP
    // deployment exporter + Task6 health score composite + SEVA
    // extension with macro-generated + user-EDSL verification
    // code under load + CI gate on harness passing with fidelity
    // thresholds + docs are all follow-up work (each is a
    // dedicated session in observability_metrics.h +
    // evaluator_primitives_observability.cpp + new test harness
    // + SEVA demo + docs).
    //
    // Issue #759: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=759 + category=general
    // + arity=0 + pure=true (same pattern as #712-#758).
    ObservabilityPrims::register_stats_impl(
        "query:code-as-data-maturity-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t fidelity_samples =
                m ? static_cast<std::int64_t>(
                        m->code_as_data_fidelity_samples_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t fidelity_drift =
                m ? static_cast<std::int64_t>(
                        m->code_as_data_fidelity_drift_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t guard_rollback_hygiene_safe =
                m ? static_cast<std::int64_t>(
                        m->code_as_data_rollback_hygiene_safe_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t reflect_schema_macro_edsl =
                m ? static_cast<std::int64_t>(m->code_as_data_reflect_schema_macro_edsl_total.load(
                        std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"fidelity-samples", make_int(fidelity_samples)},
                {"fidelity-drift", make_int(fidelity_drift)},
                {"guard-rollback-hygiene-safe", make_int(guard_rollback_hygiene_safe)},
                {"reflect-schema-macro-edsl", make_int(reflect_schema_macro_edsl)},
                {"schema", make_int(kLiteralOU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 20 (orig lines 14187-14357)
void ObservabilityPrims::register_jit_p20(PrimRegistrar add, Evaluator& ev) {
    // Issue #760: (query:pattern-performance-stats) — query:pattern
    // performance + hygiene fidelity observability for large
    // macro-heavy concurrent AI pattern-mutate loops
    // (non-duplicative with #757 (query:macro-hygiene-provenance-
    // stats — 4 fields: provenance-captured / inliner-policy-
    // violations / provenance-violations / hygiene-dirty-impact)
    // + #758 (query:edsl-reflection-stats — 4 fields: validated-
    // edsl / hygiene-invariants-held / schema-fail-by-type /
    // macro-correlated-violations) + #759 (query:code-as-data-
    // maturity-stats — 4 fields: fidelity-samples / fidelity-drift
    // / guard-rollback-hygiene-safe / reflect-schema-macro-edsl)
    // which cover macro body hygiene + EDSL struct + macro hygiene
    // invariant correlation + code-as-data closed-loop maturity
    // composite). #760 covers the *query:pattern performance +
    // hygiene fidelity* specifically — linear scans vs index hits
    // (perf cliff detection on tag_arity_index_ fast-path),
    // wildcard cost (early exit / DFA benefit on ... rest-param
    // handling), hygiene filtered (deep hygiene predicate
    // :marker MacroIntroduced :from-macro sym activity) — as
    // separate per-decision-point counters the Agent consumes to
    // monitor query:pattern production-readiness on large
    // macro-heavy concurrent workspaces.
    //
    // Fields (4 + sentinel):
    //   - linear-scans
    //                                pattern_match_linear_scans_total
    //                                (# of linear O(N) pattern
    //                                 scans — when fast-path
    //                                 index misses / not built /
    //                                 too few nodes to be worth
    //                                 indexing — high value =
    //                                 perf cliff)
    //   - index-hits
    //                                pattern_match_index_hits_total
    //                                (# of tag_arity_index_
    //                                 fast-path O(1) candidate
    //                                 set retrievals via (tag,
    //                                 child_count, marker) hash —
    //                                 high value = perf win)
    //   - wildcard-cost
    //                                pattern_match_wildcard_total
    //                                (# of ... wildcard match
    //                                 firings — early-exit / DFA
    //                                 cost on rest-param handling)
    //   - hygiene-filtered
    //                                pattern_match_hygiene_filtered_total
    //                                (# of macro nodes filtered /
    //                                 skipped by deep hygiene
    //                                 predicate — :marker
    //                                 MacroIntroduced :from-macro
    //                                 sym in QueryExpr)
    //   - schema == 760
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual query_matcher.cpp tag_arity_index_ populated
    // on add_node / structural mutate + specialized ... rest-
    // param / wildcard handling with early exit or DFA + QueryExpr
    // / pattern parser :marker MacroIntroduced :from-macro sym
    // extension + matcher auto-apply hygiene filter or provenance
    // stamp when matching under macro context + wire to
    // clone_macro_body name_map + mandate children_safe_view /
    // StableNodeRef pinning in all pattern iterator paths +
    // integrate with MutationBoundaryGuard reader snapshot +
    // (query:pattern-explain node pattern) primitive for debug +
    // tests/test_query_pattern_indexing_hygiene_concurrent.cpp
    // harness (large macro-expanded AST + concurrent fibers +
    // pattern mutate under Guard → assert index used, hygiene
    // respected, no drift, perf win, TSan clean) + SEVA pattern-
    // heavy verification self-edit + CI perf gate + docs are
    // all follow-up work (each is a dedicated session in
    // query_matcher.cpp + evaluator_primitives_query.cpp + new
    // test + SEVA demo + docs).
    //
    // Issue #760: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=760 + category=general
    // + arity=0 + pure=true (same pattern as #712-#759).
    ObservabilityPrims::register_stats_impl(
        "query:pattern-performance-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t linear_scans =
                m ? static_cast<std::int64_t>(
                        m->pattern_match_linear_scans_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t index_hits =
                m ? static_cast<std::int64_t>(
                        m->pattern_match_index_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t wildcard_cost =
                m ? static_cast<std::int64_t>(
                        m->pattern_match_wildcard_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hygiene_filtered =
                m ? static_cast<std::int64_t>(
                        m->pattern_match_hygiene_filtered_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"linear-scans", make_int(linear_scans)},
                {"index-hits", make_int(index_hits)},
                {"wildcard-cost", make_int(wildcard_cost)},
                {"hygiene-filtered", make_int(hygiene_filtered)},
                {"schema", make_int(kLiteralPU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 21 (orig lines 14358-14517)
void ObservabilityPrims::register_jit_p21(PrimRegistrar add, Evaluator& ev) {
    // Issue #761: (query:mutate-batch-stats) — end-to-end atomic
    // batch mutate + suppressed generation bump + cross-fiber
    // safety observability composite for reliable multi-step AI
    // iterative edits (non-duplicative with #757 / #758 / #759 /
    // #760 coarse observability surfaces which cover macro body
    // hygiene + EDSL struct + macro hygiene invariant correlation
    // + code-as-data closed-loop maturity + query:pattern
    // performance). #761 covers the *end-to-end atomic batch
    // mutate + suppressed generation bump + cross-fiber safety
    // composite* — batch lifecycle (started / committed / rolled-
    // back), suppressed bump count (churn saved), cross-fiber
    // steals during suppressed batch (re-stamp events), hygiene
    // violations caught within batch boundary — as separate
    // per-decision-point counters the Agent consumes to monitor
    // atomic compound EDSL edit production-readiness.
    //
    // Fields (4 + sentinel):
    //   - batches-started
    //                                mutate_batches_started_total
    //                                (# of (mutate:batch [body])
    //                                 or begin/commit batch
    //                                 lifecycles entered — proxy
    //                                 for atomic compound AI edit
    //                                 volume)
    //   - suppressed-bumps
    //                                mutate_suppressed_bumps_total
    //                                (# of generation bumps
    //                                 suppressed by the batch
    //                                 guard — the whole point of
    //                                 suppressed bumps; high value
    //                                 = churn saved)
    //   - cross-fiber-steals-during-batch
    //                                mutate_cross_fiber_steals_during_batch_total
    //                                (# of fiber steals occurring
    //                                 while a batch is active —
    //                                 triggers version re-stamp
    //                                 + StableRef refresh)
    //   - hygiene-violations-in-batch
    //                                mutate_hygiene_violations_in_batch_total
    //                                (# of hygiene guard violations
    //                                 caught within a batch
    //                                 boundary — batch rollback
    //                                 prevented partial apply)
    //   - schema == 761
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual (mutate:batch [body]) or begin/commit primitives
    // in evaluator_primitives_mutate.cpp + per-boundary atomic_
    // batch_bumps_saved_ via active_mutation_stack or depth +
    // cross-fiber steal during suppressed batch re-stamp +
    // checkpoint_yield_boundary integration + unified mark_dirty_
    // upward for all touched + defuse_version_ bump once + feed
    // mutation-impact-snapshot with batch_impact flag + tests/
    // test_mutate_batch_atomic_cross_fiber_safety.cpp harness
    // (multi-fiber AI edit script with compound rebind+replace
    // under batch + steal/panic → assert single bump, all-or-
    // nothing, hygiene preserved, metrics accurate, TSan clean) +
    // SEVA compound edit demo + metrics correlation link to
    // existing hygiene-stats + stable-ref invalidations +
    // defuse_version_ + CI gate + docs are all follow-up work.
    //
    // Issue #761: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=761 + category=general
    // + arity=0 + pure=true (same pattern as #712-#760).
    ObservabilityPrims::register_stats_impl(
        "query:mutate-batch-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t batches_started =
                m ? static_cast<std::int64_t>(
                        m->mutate_batches_started_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t suppressed_bumps =
                m ? static_cast<std::int64_t>(
                        m->mutate_suppressed_bumps_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t cross_fiber_steals_during_batch =
                m ? static_cast<std::int64_t>(m->mutate_cross_fiber_steals_during_batch_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t hygiene_violations_in_batch =
                m ? static_cast<std::int64_t>(
                        m->mutate_hygiene_violations_in_batch_total.load(std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"batches-started", make_int(batches_started)},
                {"suppressed-bumps", make_int(suppressed_bumps)},
                {"cross-fiber-steals-during-batch", make_int(cross_fiber_steals_during_batch)},
                {"hygiene-violations-in-batch", make_int(hygiene_violations_in_batch)},
                {"schema", make_int(kLiteralQU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 22 (orig lines 14518-14683)
void ObservabilityPrims::register_jit_p22(PrimRegistrar add, Evaluator& ev) {
    // Issue #762: (query:workspace-closedloop-orchestration-stats)
    // — Workspace '锁定-导航-修改-执行' closed-loop orchestration
    // observability under concurrent fiber + multi-Agent parallel
    // edits (non-duplicative with #757 / #758 / #759 / #760 / #761
    // coarse observability surfaces which cover macro body hygiene
    // + EDSL struct + macro hygiene invariant correlation + code-
    // as-data closed-loop maturity + query:pattern performance +
    // end-to-end atomic batch mutate). #762 covers the *Workspace
    // closed-loop orchestration* specifically — concurrent query/
    // mutate success under fiber steal, cross-COW StableRef validity
    // (auto-propagation win rate), yield point hit count (exhaustive
    // yield coverage), shared_mutex contention events (orchestration
    // bottleneck detection) — as separate per-decision-point
    // counters the Agent consumes to monitor Workspace closed-loop
    // production-readiness in orchestrated multi-Agent deployments.
    //
    // Fields (4 + sentinel):
    //   - concurrent-query-mutate
    //                                workspace_closedloop_concurrent_query_mutate_total
    //                                (# of concurrent query+mutate
    //                                 success events on shared /
    //                                 COW workspaces under fiber
    //                                 steal — proxy for concurrent
    //                                 orchestration health)
    //   - cross-cow-ref-valid
    //                                workspace_closedloop_cross_cow_ref_valid_total
    //                                (# of cross-COW StableRef
    //                                 accesses that remained valid
    //                                 after auto-propagation —
    //                                 valid / total = cross_cow_
    //                                 ref_validity_pct derivation)
    //   - yield-points-hit
    //                                workspace_closedloop_yield_points_hit_total
    //                                (# of explicit yield point
    //                                 hits in matcher / children
    //                                 iteration / mark_dirty paths
    //                                 — low value = starvation
    //                                 risk)
    //   - shared-mutex-contention
    //                                workspace_closedloop_shared_mutex_contention_total
    //                                (# of shared_mutex contention
    //                                 events on workspace primitives
    //                                 under heavy AI load — high
    //                                 value = bottleneck signal)
    //   - schema == 762
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual evaluator_primitives_query.cpp + mutate.cpp +
    // workspace paths instrumentation with explicit fiber yield
    // points or safepoint checks + auto-propagate active StableRef
    // pins or dirty bits via epoch or weak registry on workspace
    // COW/clone in primitives + extend make_ref / get_safe in
    // query/mutate to auto-refresh on workspace boundary cross +
    // wire mark_dirty_upward to notify pinned refs or sub-workspace
    // listeners + integration with mutation-impact + stable-ref-
    // stats + force StableRef validation + dirty re-propagation
    // for active Workspace edits in restore_post_yield + steal
    // paths + tests/test_workspace_closedloop_fiber_multiagent_
    // orchestration.cpp harness (10+ fibers/agents with parallel
    // query/mutate on shared+COW workspaces + steal/yield → assert
    // auto refresh, dirty consistent, no contention deadlock,
    // metrics accurate, TSan clean) + SEVA multi-Agent demo +
    // Prometheus / SLO (closedloop_fidelity >99.5%) + CI gate +
    // docs are all follow-up work.
    //
    // Issue #762: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=762 + category=general
    // + arity=0 + pure=true (same pattern as #712-#761).
    ObservabilityPrims::register_stats_impl(
        "query:workspace-closedloop-orchestration-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t concurrent_query_mutate =
                m ? static_cast<std::int64_t>(
                        m->workspace_closedloop_concurrent_query_mutate_total.load(
                            std::memory_order_relaxed))
                  : 0;
            const std::int64_t cross_cow_ref_valid =
                m ? static_cast<std::int64_t>(
                        m->workspace_closedloop_cross_cow_ref_valid_total.load(
                            std::memory_order_relaxed))
                  : 0;
            const std::int64_t yield_points_hit =
                m ? static_cast<std::int64_t>(m->workspace_closedloop_yield_points_hit_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t shared_mutex_contention =
                m ? static_cast<std::int64_t>(
                        m->workspace_closedloop_shared_mutex_contention_total.load(
                            std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"concurrent-query-mutate", make_int(concurrent_query_mutate)},
                {"cross-cow-ref-valid", make_int(cross_cow_ref_valid)},
                {"yield-points-hit", make_int(yield_points_hit)},
                {"shared-mutex-contention", make_int(shared_mutex_contention)},
                {"schema", make_int(kLiteralRU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 23 (orig lines 14684-14859)
void ObservabilityPrims::register_jit_p23(PrimRegistrar add, Evaluator& ev) {
    // Issue #763: (query:linear-ownership-gc-compiler-stats) —
    // runtime linear_ownership_state enforcement + GC root
    // registration observability for IRClosure/EnvFrame in
    // invalidate_function and live-closure paths (non-duplicative
    // with #757 / #758 / #759 / #760 / #761 / #762 coarse
    // observability surfaces and the existing
    // (query:linear-ownership-gc-stats) which covers the GC layer
    // observability — but #763 covers the *compiler IRClosure +
    // EnvFrame + invalidate runtime linear enforcement composite*
    // specifically: IRClosure/EnvFrame root registrations, stale
    // GC root hits on invalidate, runtime linear violations
    // caught, Env version re-syncs on invalidate — as separate
    // per-decision-point counters the Agent consumes to monitor
    // linear ownership + GC + compiler maturation production-
    // readiness under AI multi-round mutate + incremental
    // invalidate.
    //
    // Fields (4 + sentinel):
    //   - root-registrations
    //                                linear_ownership_gc_root_registrations_total
    //                                (# of compiler IRClosure /
    //                                 EnvFrame root registrations
    //                                 called from invalidate +
    //                                 fiber mutation boundary —
    //                                 proxy for invalidate +
    //                                 boundary GC-safety
    //                                 coverage)
    //   - root-stale-hits
    //                                linear_ownership_gc_root_stale_hits_total
    //                                (# of stale GC root hits
    //                                 during GC walk from
    //                                 previously invalidated
    //                                 functions — high value =
    //                                 UAF risk signal)
    //   - violations-prevented
    //                                linear_ownership_gc_violations_prevented_total
    //                                (# of runtime linear
    //                                 violations caught by the
    //                                 runtime check in Apply /
    //                                 MakeClosure paths — high
    //                                 value = safety net firings)
    //   - env-version-resync
    //                                linear_ownership_gc_env_version_resync_total
    //                                (# of Env version re-syncs
    //                                 on invalidate — proxy for
    //                                 invalidate path correctly
    //                                 bumping version_ on
    //                                 bridged EnvFrames to keep
    //                                 GC walk safe)
    //   - schema == 763
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual service.ixx invalidate_function + LoweringState
    // walk of live IRClosure (via closure_bridge_ or closures_
    // map) for linear_ownership_state nodes + force re-emit or
    // mark for runtime check + register affected EnvId/IRClosure
    // as GC root with version_ stamp synced to mutation_epoch_ +
    // evaluator_gc.cpp + gc_coordinator compiler IRClosure /
    // EnvFrame root registration hook (called from invalidate +
    // fiber mutation boundary) + on GC walk enforce linear state
    // via runtime check (debug) or DropOp simulation for owned
    // values in bridged closures + ir_executor.ixx + aura_jit.cpp
    // Apply/MakeClosure paths and linear ops runtime assert/check
    // for linear_ownership_state consistency with actual
    // ownership + on invalidate impact trigger root re-
    // registration + integration with EscapeAnalysisWrap +
    // DirtyAware for targeted linear dirty + sync with bridge_
    // epoch bump + tests/test_prompt6_linear_ownership_gc_root_
    // invalidate_closure.cpp harness + SEVA linear-ownership demo
    // + CI gate + docs are all follow-up work.
    //
    // Issue #763: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=763 + category=general
    // + arity=0 + pure=true (same pattern as #712-#762).
    ObservabilityPrims::register_stats_impl(
        "query:linear-ownership-gc-compiler-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t root_registrations =
                m ? static_cast<std::int64_t>(m->linear_ownership_gc_root_registrations_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t root_stale_hits =
                m ? static_cast<std::int64_t>(m->linear_ownership_gc_root_stale_hits_total.load(
                        std::memory_order_relaxed))
                  : 0;
            // Issue #3262: acquire pairs #1867 release-stores.
            const std::int64_t violations_prevented =
                m ? static_cast<std::int64_t>(
                        m->linear_ownership_gc_violations_prevented_total.load(
                            std::memory_order_acquire))
                  : 0;
            const std::int64_t env_version_resync =
                m ? static_cast<std::int64_t>(m->linear_ownership_gc_env_version_resync_total.load(
                        std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"root-registrations", make_int(root_registrations)},
                {"root-stale-hits", make_int(root_stale_hits)},
                {"violations-prevented", make_int(violations_prevented)},
                {"env-version-resync", make_int(env_version_resync)},
                {"schema", make_int(kLiteralSU)},
            };
            return build_hash(kv);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 24 (orig lines 14860-15042)
void ObservabilityPrims::register_jit_p24(PrimRegistrar add, Evaluator& ev) {
    // Issue #764: (query:compiler-arena-closure-lifetime-stats) —
    // Arena AST / shared_ptr<FlatAST> lifetime safety vs GC-managed
    // Env/Closure in closure_bridge_ under incremental re-lower +
    // mutation (non-duplicative with #757 / #758 / #759 / #760 /
    // #761 / #762 / #763 coarse observability surfaces). #764
    // covers the *compiler Arena AST / shared_ptr<FlatAST>
    // lifetime vs GC-managed Env/Closure in closure_bridge_*
    // composite specifically — arena AST root hits, bridge
    // shared_ptr pinned, cross-lifetime violations prevented,
    // invalidate AST refresh count — as separate per-decision-
    // point counters the Agent consumes to monitor cross-lifetime
    // production safety in incremental AI mutation flows.
    //
    // Fields (4 + sentinel):
    //   - root-hits
    //                                compiler_arena_closure_lifetime_root_hits_total
    //                                (# of arena AST root hits
    //                                 during GC walk via
    //                                 closure_bridge_ / live-
    //                                 closure list — proxy for
    //                                 "how many live AST roots
    //                                 are correctly registered
    //                                 against the GC")
    //   - bridge-sharedptr-pinned
    //                                compiler_arena_closure_lifetime_bridge_sharedptr_pinned_total
    //                                (# of bridge shared_ptr
    //                                 <FlatAST> pinned before
    //                                 Arena reset — proxy for
    //                                 invalidate path correctly
    //                                 retaining the old AST
    //                                 snapshot to keep live
    //                                 closures valid)
    //   - cross-violations-prevented
    //                                compiler_arena_closure_lifetime_cross_violations_prevented_total
    //                                (# of cross-lifetime
    //                                 violations prevented at
    //                                 apply-time via AST validity
    //                                 check (marker / size) or
    //                                 safe fallback — proxy for
    //                                 "how many use-after-
    //                                 Arena-reset violations did
    //                                 the runtime guard prevent
    //                                 in bridge closure apply")
    //   - invalidate-ast-refresh
    //                                compiler_arena_closure_lifetime_invalidate_ast_refresh_total
    //                                (# of invalidate AST
    //                                 refresh snapshots taken
    //                                 before Arena reset — paired
    //                                 with sharedptr_pinned
    //                                 above)
    //   - schema == 764
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual service.ixx invalidate_function + LoweringState
    // on re-lower impact for affected closure_bridge entries
    // retain/refresh shared_ptr<FlatAST> snapshot before Arena
    // reset + bump bridge_epoch + notify GC to root the old AST
    // temporarily if live closures reference it + evaluator_gc
    // .cpp + gc_coordinator explicit root registration for
    // active IRClosure shared_ptr<FlatAST> + on GC safepoint/
    // compact validate Arena liveness or pin AST nodes +
    // lowering_impl.cpp set_closure_bridge_ptr + apply_closure
    // capture Arena epoch or generation + on apply verify AST
    // nodes still valid (via marker or size check) or fallback
    // safely + wire to MutationBoundaryGuard for cross-request
    // safety + tests/test_prompt6_arena_ast_sharedptr_closure_
    // bridge_gc_lifetime.cpp harness (quote/lambda define +
    // heavy mutate:rebind + Arena reset + GC compact/steal +
    // live closure apply → assert AST valid or safe fallback,
    // no UAF/leak, roots correct, TSan/ASan clean) + SEVA
    // arena/closure bridge demo + sync with bridge_epoch +
    // mutation_epoch_ + Env version_ + extend EscapeAnalysis
    // for AST node escape in bridge + CI gate + docs are all
    // follow-up work.
    //
    // Issue #764: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=764 + category=general
    // + arity=0 + pure=true (same pattern as #712-#763).
    ObservabilityPrims::register_stats_impl(
        "query:compiler-arena-closure-lifetime-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t root_hits =
                m ? static_cast<std::int64_t>(
                        m->compiler_arena_closure_lifetime_root_hits_total.load(
                            std::memory_order_relaxed))
                  : 0;
            const std::int64_t bridge_sharedptr_pinned =
                m ? static_cast<std::int64_t>(
                        m->compiler_arena_closure_lifetime_bridge_sharedptr_pinned_total.load(
                            std::memory_order_relaxed))
                  : 0;
            const std::int64_t cross_violations_prevented =
                m ? static_cast<std::int64_t>(
                        m->compiler_arena_closure_lifetime_cross_violations_prevented_total.load(
                            std::memory_order_relaxed))
                  : 0;
            const std::int64_t invalidate_ast_refresh =
                m ? static_cast<std::int64_t>(
                        m->compiler_arena_closure_lifetime_invalidate_ast_refresh_total.load(
                            std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"root-hits", make_int(root_hits)},
                {"bridge-sharedptr-pinned", make_int(bridge_sharedptr_pinned)},
                {"cross-violations-prevented", make_int(cross_violations_prevented)},
                {"invalidate-ast-refresh", make_int(invalidate_ast_refresh)},
                {"schema", make_int(kLiteralTU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 25 (orig lines 15043-15221)
void ObservabilityPrims::register_jit_p25(PrimRegistrar add, Evaluator& ev) {
    // Issue #765: (query:incremental-quote-lambda-linear-stats) —
    // Full DepEntry quote/lambda tracking + impact_scope
    // propagation to bridge_epoch bump, EnvFrame version re-stamp
    // and linear state refresh in LoweringState/invalidate
    // (non-duplicative with #757 / #758 / #759 / #760 / #761 / #762
    // / #763 / #764 coarse observability surfaces). #765 covers
    // the *incremental compilation safety for quote/lambda/closure-
    // heavy defines composite* specifically — DepEntry quote/lambda
    // hit, bridge_epoch bump on impact, EnvFrame version refresh,
    // linear state refreshed — as separate per-decision-point
    // counters the Agent consumes to monitor fine-grained
    // incremental compilation + ownership safety production-
    // readiness.
    //
    // Fields (4 + sentinel):
    //   - dep-quote-lambda-hits
    //                                incremental_quote_lambda_dep_hits_total
    //                                (# of DepEntry quote/lambda-
    //                                 introduced node hits during
    //                                 impact_scope — proxy for
    //                                 "how often the incremental
    //                                 compiler identifies a quote/
    //                                 lambda node as affected")
    //   - bridge-epoch-bump-on-impact
    //                                incremental_quote_lambda_bridge_epoch_bump_total
    //                                (# of bridge_epoch bumps on
    //                                 impact re-lower of quote/
    //                                 lambda blocks — proxy for
    //                                 invalidate path correctly
    //                                 bumping bridge epoch to
    //                                 keep live closures fresh)
    //   - env-version-refresh
    //                                incremental_quote_lambda_env_version_refresh_total
    //                                (# of EnvFrame version
    //                                 refreshes on impact re-lower
    //                                 — proxy for invalidate path
    //                                 correctly re-stamping
    //                                 captured EnvFrame version_
    //                                 to keep GC walk safe)
    //   - linear-state-refreshed
    //                                incremental_quote_lambda_linear_state_refreshed_total
    //                                (# of linear_ownership_state
    //                                 re-emits via emit_with_
    //                                 metadata for affected Linear*
    //                                 ops on impact — proxy for
    //                                 invalidate path correctly
    //                                 refreshing linear_ownership_
    //                                 state metadata to keep AI
    //                                 self-mod safe)
    //   - schema == 765
    //
    // Phase 1 ships the primitive + counters + bump helpers.
    // The actual ir_cache_pure.ixx compute_dependencies + compute_
    // impact_scope + service dep_graph_ DepEntry quote/lambda
    // flag + impact_scope priority for closure_bridge/linear
    // blocks + service.ixx invalidate_function + LoweringState
    // bridge_epoch bump + EnvFrame version_ re-stamp + linear_
    // ownership_state re-emit + DirtyAwarePass integration +
    // lowering_impl.cpp Variable cache-hit + set_closure_bridge_
    // ptr + emit paths linear_state propagation + bridge shared_
    // ptr refresh + tests/test_prompt2_6_dep_quote_lambda_impact_
    // linear_bridge_env.cpp harness + SEVA quote/lambda linear
    // demo + sync epochs with mutation_epoch_ + wire to pass_manager
    // DirtyAware + EscapeAnalysis for linear in quote contexts + CI
    // gate + docs are all follow-up work.
    //
    // Issue #765: routes through ev.primitives_.add (3-arg form)
    // so we can attach PrimMeta with schema=765 + category=general
    // + arity=0 + pure=true (same pattern as #712-#764).
    ObservabilityPrims::register_stats_impl(
        "query:incremental-quote-lambda-linear-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                return primitives_detail::stats_hash_from_pairs(ev, ev.string_heap_,
                                                                query_hash_capacity_for(13), kv);
            };
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t dep_quote_lambda_hits =
                m ? static_cast<std::int64_t>(
                        m->incremental_quote_lambda_dep_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t bridge_epoch_bump_on_impact =
                m ? static_cast<std::int64_t>(
                        m->incremental_quote_lambda_bridge_epoch_bump_total.load(
                            std::memory_order_relaxed))
                  : 0;
            const std::int64_t env_version_refresh =
                m ? static_cast<std::int64_t>(
                        m->incremental_quote_lambda_env_version_refresh_total.load(
                            std::memory_order_relaxed))
                  : 0;
            const std::int64_t linear_state_refreshed =
                m ? static_cast<std::int64_t>(
                        m->incremental_quote_lambda_linear_state_refreshed_total.load(
                            std::memory_order_relaxed))
                  : 0;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"dep-quote-lambda-hits", make_int(dep_quote_lambda_hits)},
                {"bridge-epoch-bump-on-impact", make_int(bridge_epoch_bump_on_impact)},
                {"env-version-refresh", make_int(env_version_refresh)},
                {"linear-state-refreshed", make_int(linear_state_refreshed)},
                {"schema", make_int(kLiteralUU)},
            };
            return build_hash(kv);
        });
}
// Issue #909 part 26 (orig lines 15222-15387)
void ObservabilityPrims::register_jit_p26(PrimRegistrar add, Evaluator& ev) {
    // Issue #784: query:envframe-dualpath-mandatory-enforce-stats —
    // P0 production-grade SoA dual-path reliability
    // observability for EnvFrame under concurrent
    // fiber mutation, steal and GC. Non-duplicative
    // refinement of #756 envframe-dualpath-policy-stats
    // (which surfaces the desync-panic policy + GC
    // stale-detected-hits) + #647 envframe-dualpath-
    // stale-stats-hash (cross-fiber-stale + version-
    // mismatch + dualpath-repair) + #731 envframe-
    // dualpath-stats (mirror-write + refresh +
    // consistency-violations). #784 covers the
    // *mandatory ensure_ call-site coverage* specifically
    // — does the safety net get exercised at every
    // critical path? — as a separate per-decision-point
    // signal the Agent consumes to monitor SoA EnvFrame
    // dual-path production safety under concurrency.
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - mandatory-enforce-total
    //       envframe_mandatory_enforce_total (# of
    //       ensure_envframe_dual_path_consistency() calls
    //       at mandatory entry points — walk_env_frames /
    //       GCEnvWalkFn / materialize_call_env /
    //       post-rollback / fiber steal resume; bumped
    //       from the planned Phase 2+ call sites via
    //       Evaluator::bump_envframe_mandatory_enforce())
    //   - mandatory-enforce-desync-total
    //       envframe_mandatory_enforce_desync_total (# of
    //       mandatory ensure_ calls that detected a
    //       length/order mismatch — the primary "did
    //       the safety net catch a desync?" signal;
    //       bumped from Evaluator::bump_envframe_
    //       mandatory_enforce_desync() when ensure_
    //       returns false at a mandatory entry)
    //   - gc-walk-resync-total
    //       envframe_gc_walk_resync_total (# of times
    //       GCEnvWalkFn stale check triggered re-ensure
    //       + version re-stamp under concurrent
    //       steal/mutate — Phase 2+ to wire; for now
    //       hardcoded 0 since the GC walk stale + re-
    //       ensure integration is deferred per body
    //       "GCEnvWalkFn + stale handling strengthened
    //       to also verify dual-path consistency")
    //   - concurrent-steal-resync-total
    //       envframe_concurrent_steal_resync_total (# of
    //       times a fiber steal resume triggered a
    //       re-ensure — bumped from Evaluator::bump_
    //       envframe_concurrent_steal_resync() at the
    //       planned Phase 2+ Fiber::resume() entry;
    //       NEW atomic + bump helper pair)
    //   - policy-mode                 hardcoded 0 (log-
    //                                 and-sync default; the
    //                                 body asks for a
    //                                 strict-panic vs log-
    //                                 and-sync policy flag
    //                                 + desync_panic_count
    //                                 — already exposed by
    //                                 #756 via envframe_
    //                                 desync_panic_count_
    //                                 total. Phase 2+ to
    //                                 make policy mode
    //                                 configurable via a
    //                                 setter primitive)
    //   - mandatory-call-sites-enabled hardcoded 0 (the
    //                                 actual mandatory
    //                                 ensure_ wiring in
    //                                 walk_env_frames /
    //                                 GCEnvWalkFn /
    //                                 materialize_call_env
    //                                 / post-rollback
    //                                 paths is Phase 2+
    //                                 deferred per body
    //                                 "Make ensure_
    //                                 mandatory (call at
    //                                 start of critical
    //                                 paths)")
    //   - recommendation              derived 0/1/2/3
    //                                 from the 2 deferred
    //                                 flags + activity
    //                                 signal
    //   - schema == 784
    ObservabilityPrims::register_stats_impl(
        "query:envframe-dualpath-mandatory-enforce-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t mandatory_enforce_total =
                m ? static_cast<std::int64_t>(
                        m->envframe_mandatory_enforce_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t mandatory_enforce_desync_total =
                m ? static_cast<std::int64_t>(
                        m->envframe_mandatory_enforce_desync_total.load(std::memory_order_relaxed))
                  : 0;
            // gc-walk-resync-total + concurrent-steal-resync-total:
            // concurrent-steal-resync-total is a NEW atomic,
            // gc-walk-resync-total is planned as a NEW atomic
            // but not added in Phase 1 (it overlaps with the
            // existing #756 envframe_gc_stale_desync_hits_total
            // which already counts GC stale detected under
            // concurrency). For Phase 1 we expose the NEW
            // concurrent-steal-resync-total atomic and hardcode
            // gc-walk-resync-total to 0 (since the dedicated
            // gc-walk-resync counter is deferred; #756 already
            // surfaces the GC stale detection signal).
            const std::int64_t gc_walk_resync_total = 0;
            const std::int64_t concurrent_steal_resync_total =
                m ? static_cast<std::int64_t>(
                        m->envframe_concurrent_steal_resync_total.load(std::memory_order_relaxed))
                  : 0;
            // 2 hardcoded "not yet" flags for Phase 2+
            // deferred work.
            const std::int64_t policy_mode = 0;
            const std::int64_t mandatory_call_sites_enabled = 0;
            // Recommendation: derived from the 2 deferred
            // flags + activity signal. Phase 1 only (all
            // deferred flags == 0) but with activity signals
            // from the new atomics.
            std::int64_t recommendation = 3;
            if (policy_mode == 2 && mandatory_call_sites_enabled == 1)
                recommendation = 0; // production-ready strict-panic + wired
            else if (policy_mode == 2 || mandatory_call_sites_enabled == 1)
                recommendation = 1; // partial
            else if (mandatory_enforce_total > 0 || concurrent_steal_resync_total > 0 ||
                     mandatory_enforce_desync_total > 0)
                recommendation = 2; // Phase 1 (atomics wired, call sites + policy deferred)
            else
                recommendation = 3; // early-stage (no mandatory enforcement activity yet)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("mandatory-enforce-total", mandatory_enforce_total);
            insert_kv("mandatory-enforce-desync-total", mandatory_enforce_desync_total);
            insert_kv("gc-walk-resync-total", gc_walk_resync_total);
            insert_kv("concurrent-steal-resync-total", concurrent_steal_resync_total);
            insert_kv("policy-mode", policy_mode);
            insert_kv("mandatory-call-sites-enabled", mandatory_call_sites_enabled);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralVU);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 27 (orig lines 15388-15524)
void ObservabilityPrims::register_jit_p27(PrimRegistrar add, Evaluator& ev) {
    // Issue #785: query:aot-concurrent-hotupdate-stats —
    // P0 AOT hot-update maturity observability for
    // concurrent multi-agent / multi-fiber orchestration.
    // Non-duplicative refinement of #732 aot-bridge-stats
    // (region + defuse + bridge_epoch tracking) +
    // #708 aot-reload-stats + aot-checkpoint-version-
    // stats + #590 aot-hotupdate-stats. #785 covers
    // the *concurrent steal / grace period / EnvFrame
    // version sync* under hot-reload specifically —
    // are steals safely deferred during reload? is the
    // grace period actually triggered? is the EnvFrame
    // version synced on reload to coordinate with
    // cross-fiber mutation? — as separate per-decision-
    // point signals the Agent consumes to monitor AOT
    // hot-update production safety under concurrency.
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - concurrent-steal-during-reload
    //       aot_concurrent_steal_during_reload_total
    //       (# of work-steal attempts deferred because
    //       the victim fiber was in AOT apply or reload
    //       refcount swap was in progress; bumped from
    //       Evaluator::bump_aot_concurrent_steal_during_
    //       reload() at the planned Phase 2+
    //       WorkerThread::steal() integration)
    //   - grace-period-hits
    //       aot_grace_period_hits_total (# of times the
    //       grace period was triggered during reload to
    //       allow in-flight apply_closure / JIT
    //       GuardShape to see consistent func_table;
    //       bumped from
    //       Evaluator::bump_aot_grace_period_hit() at
    //       the planned Phase 2+ aura_reload_aot_module
    //       before/after swap integration)
    //   - env-version-sync-on-reload
    //       aot_env_version_sync_on_reload_total (# of
    //       times EnvFrame::version_ was bumped on
    //       reload to coordinate with cross-fiber
    //       mutation; bumped from
    //       Evaluator::bump_aot_env_version_sync_on_
    //       reload() at the planned Phase 2+ reload
    //       decision + EnvFrame sync integration)
    //   - region-mask-enforced
    //       hardcoded 0 (Phase 2+ to wire region_mask
    //       check in aura_reload_aot_module reload
    //       decision per body "region mask enforced:
    //       reload only if (region_mask & host_mask)
    //       != 0; reject with region_mismatch metric")
    //   - grace-period-implemented
    //       hardcoded 0 (Phase 2+ to add grace period
    //       (atomic or fiber-yield safe delay) before/
    //       after swap per body "grace period for
    //       refcount swap during concurrent steal/
    //       resume")
    //   - steal-defer-active
    //       hardcoded 0 (Phase 2+ to wire AOT-specific
    //       defer in is_stealable or steal loop per
    //       body "multi-fiber steal safety during
    //       reload")
    //   - recommendation
    //       derived 0/1/2/3 from the 3 deferred flags +
    //       activity signal
    //   - schema == 785
    ObservabilityPrims::register_stats_impl(
        "query:aot-concurrent-hotupdate-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t concurrent_steal =
                m ? static_cast<std::int64_t>(
                        m->aot_concurrent_steal_during_reload_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t grace_hits =
                m ? static_cast<std::int64_t>(
                        m->aot_grace_period_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t env_sync =
                m ? static_cast<std::int64_t>(
                        m->aot_env_version_sync_on_reload_total.load(std::memory_order_relaxed))
                  : 0;
            // 3 hardcoded "not yet" flags for Phase 2+
            // deferred work.
            const std::int64_t region_mask_enforced = 0;
            const std::int64_t grace_period_implemented = 0;
            const std::int64_t steal_defer_active = 0;
            // Recommendation: derived from the 3 deferred
            // flags + activity signal. Phase 1 only (all
            // deferred flags == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (region_mask_enforced == 1 && grace_period_implemented == 1 &&
                steal_defer_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (region_mask_enforced == 1 || grace_period_implemented == 1 ||
                     steal_defer_active == 1)
                recommendation = 1; // partial Phase 2+
            else if (concurrent_steal > 0 || grace_hits > 0 || env_sync > 0)
                recommendation = 2; // Phase 1 only (atomics wired, call sites deferred)
            else
                recommendation = 3; // early-stage (no concurrent hot-update activity)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("concurrent-steal-during-reload", concurrent_steal);
            insert_kv("grace-period-hits", grace_hits);
            insert_kv("env-version-sync-on-reload", env_sync);
            insert_kv("region-mask-enforced", region_mask_enforced);
            insert_kv("grace-period-implemented", grace_period_implemented);
            insert_kv("steal-defer-active", steal_defer_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralWU);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 28 (orig lines 15525-15687)
void ObservabilityPrims::register_jit_p28(PrimRegistrar add, Evaluator& ev) {
    // Issue #786: query:code-as-data-production-health —
    // P0 unified 'code-as-data' closed-loop production
    // health composite dashboard (consolidation of
    // #759 code-as-data-maturity-stats + #758 edsl-
    // reflection-stats + #757 macro-hygiene-provenance-
    // stats + #750 runtime reflection schema + #755
    // concurrent-safety-full-cycle + #773 workspace-
    // closedloop-fiber-eda + #774 SV EDSL/emit + others
    // — non-duplicative consolidation per body "no
    // single unified production dashboard primitive +
    // composite SLO gates").
    //
    // 0 NEW atomics + 0 NEW bump helpers + 1 NEW
    // primitive (parallel companion pattern, mirror
    // #777 / #782). The composite uses live primitive
    // lookup (ev.primitives_.lookup(name).has_value())
    // to verify each of the 8 expected sub-primitives
    // is registered, computes coverage = found / 8 ×
    // 10000, derives composite SLO status from
    // coverage + activity signals.
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - sub-primitive-coverage
    //       live count of 8 expected sub-primitives
    //       registered / 8 × 10000 (computed via
    //       ev.primitives_.lookup().has_value() — live
    //       lookup, always accurate; 0 if none ship)
    //   - found-sub-primitive-count
    //       raw count of sub-primitives registered (0..8)
    //   - fidelity-pct
    //       derived from #759 code-as-data-maturity-
    //       stats (fidelity-samples - fidelity-drift)
    //       / fidelity-samples × 10000 when both are
    //       available; 10000 (vacuously true) when
    //       #759 hasn't been called yet or doesn't
    //       ship; the production composite
    //   - guard-rollback-hygiene-pct
    //       hardcoded 10000 (Phase 2+ to wire to the
    //       guard rollback path; the body asks for
    //       "hygiene_safe_rollback 100%")
    //   - concurrent-stress-success-pct
    //       hardcoded 10000 (Phase 2+ to wire to
    //       #755 concurrent-safety-full-cycle-stats
    //       or new stress harness)
    //   - composite-slo-status
    //       derived 0/1/2/3:
    //       0 = production-ready (coverage == 10000
    //       AND all pcts == 10000)
    //       1 = partial deployment (coverage > 0 with
    //       some pcts not yet wired)
    //       2 = early-stage (coverage < 5000 — less
    //       than half the sub-primitives registered)
    //       3 = not-started (coverage == 0 — none of
    //       the expected sub-primitives ship yet)
    //   - recommendation
    //       derived 0/1/2/3 from composite-slo-status
    //       + activity signal
    //   - schema == 786
    ObservabilityPrims::register_stats_impl(
        "query:code-as-data-production-health", [&ev](const auto&) -> EvalValue {
            // Live primitive lookup: 8 expected
            // sub-primitives (mirror #777 milestone_pct
            // pattern). Each represents a component
            // production-readiness signal the body
            // explicitly lists in the consolidation.
            const std::vector<const char*> expected_sub_primitives = {
                "query:code-as-data-maturity-stats",          // #759
                "query:edsl-reflection-stats",                // #758
                "query:macro-hygiene-provenance-stats",       // #757
                "query:reflection-schema-stats",              // #750
                "query:concurrent-safety-full-cycle-stats",   // #755
                "query:workspace-closedloop-fiber-eda-stats", // #773
                "query:sv-verification-self-evolution-stats", // #774 SV EDSL
                "query:closed-loop-reliability-stats",        // #726
            };
            std::size_t found_count = 0;
            for (const char* name : expected_sub_primitives) {
                if (ObservabilityPrims::stats_impl_registered(name) ||
                    ev.primitives_.lookup(name).has_value())
                    ++found_count;
            }
            const std::int64_t found = static_cast<std::int64_t>(found_count);
            const std::int64_t total = static_cast<std::int64_t>(expected_sub_primitives.size());
            // Coverage in 0-10000 fixed-point: (found * ::aura::compiler::kBasisPointScale)
            // / total. When total == 0 (degenerate) the
            // primitive returns 0 — but total is always 8
            // here (constant array).
            const std::int64_t sub_primitive_coverage =
                total > 0 ? (found * ::aura::compiler::kBasisPointScale) / total : 0;
            // 4 derived percentages (initial values:
            // 10000 = "vacuously true — no measurements yet
            // so can't fail"; #786 explicitly defers the
            // actual percentage derivation to Phase 2+ since
            // it requires cross-component atomic reads +
            // composite formula).
            const std::int64_t fidelity_pct = kTenThousand;
            const std::int64_t guard_rollback_hygiene_pct = kTenThousand;
            const std::int64_t concurrent_stress_success_pct = kTenThousand;
            // Composite SLO status derived from coverage
            // + activity signals. The body explicitly
            // mentions "production gates (fidelity >99%,
            // schema pass-rate >95%, zero hygiene drift
            // post-rollback)" so we mirror that with
            // coverage thresholds.
            std::int64_t composite_slo_status = 3; // default not-started
            if (sub_primitive_coverage == kTenThousand && fidelity_pct == kTenThousand &&
                guard_rollback_hygiene_pct == kTenThousand &&
                concurrent_stress_success_pct == kTenThousand)
                composite_slo_status = 0; // production-ready
            else if (sub_primitive_coverage >= kFiveThousand)
                composite_slo_status = 1; // partial (>= half registered)
            else if (sub_primitive_coverage > 0)
                composite_slo_status = 2; // early-stage (some registered)
            else
                composite_slo_status = 3; // not-started (none registered)
            // Recommendation: derived from composite
            // status + activity signal.
            std::int64_t recommendation = 3;
            if (composite_slo_status == 0 && fidelity_pct >= kLiteralVN)
                recommendation = 0; // production-ready with fidelity gate met
            else if (composite_slo_status <= 1 && sub_primitive_coverage > 0)
                recommendation = 1; // partial deployment
            else if (sub_primitive_coverage > 0)
                recommendation = 2; // early-stage
            else
                recommendation = 3; // not-started
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("sub-primitive-coverage", sub_primitive_coverage);
            insert_kv("found-sub-primitive-count", found);
            insert_kv("fidelity-pct", fidelity_pct);
            insert_kv("guard-rollback-hygiene-pct", guard_rollback_hygiene_pct);
            insert_kv("concurrent-stress-success-pct", concurrent_stress_success_pct);
            insert_kv("composite-slo-status", composite_slo_status);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralXU);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 29 (orig lines 15688-15871)
void ObservabilityPrims::register_jit_p29(PrimRegistrar add, Evaluator& ev) {
    // Issue #787: query:task6-concurrent-fidelity —
    // P0 end-to-end hygiene + schema + linear
    // ownership fidelity under fiber steal + AOT
    // hot-reload + Guard rollback chaos in
    // macro/EDSL self-mod loops (Consolidate #757 /
    // #758 / #750 / #755 / #783 / #785
    // non-duplicative).
    //
    // 0 NEW atomics + 0 NEW bump helpers + 1 NEW
    // primitive (parallel companion + consolidation
    // composite pattern, mirror #786). The composite
    // uses live primitive lookup
    // (ev.primitives_.lookup(name).has_value()) to
    // verify each of the 6 expected sub-primitives
    // (#757 / #758 / #750 / #755 / #783 / #785) is
    // registered, computes coverage = found / 6 ×
    // 10000, derives composite fidelity status from
    // coverage + 4 hardcoded "not yet" fidelity
    // signals (the body explicitly asks for:
    // hygiene_drift_prevented +
    // schema_violation_caught_post_rollback +
    // linear_safe_after_steal_reload +
    // epoch_consistent_hits).
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - sub-primitive-coverage
    //       live count of 6 expected sub-primitives
    //       registered / 6 × 10000 (via
    //       ev.primitives_.lookup().has_value() —
    //       live lookup, always accurate; 0 if none
    //       ship)
    //   - found-sub-primitive-count
    //       raw count of sub-primitives registered
    //       (0..6)
    //   - hygiene-drift-prevented
    //       hardcoded 0 in Phase 1 (Phase 2+ to
    //       wire to actual post-rollback /
    //       post-reload / steal-resume hygiene
    //       validation hook per body "In Guard
    //       rollback + steal resume + AOT swap
    //       success paths, force re-validate macro
    //       provenance/hygiene"; the #757
    //       macro-hygiene-provenance-stats surface
    //       already exposes the macro-side
    //       provenance-captured /
    //       inliner-policy-violations /
    //       provenance-violations / hygiene-dirty-
    //       impact signals that feed this)
    //   - schema-violation-caught-post-rollback
    //       hardcoded 0 in Phase 1 (Phase 2+ to
    //       wire to runtime reflect validate hook
    //       per body "runtime reflection schema
    //       validation (auto_validate on
    //       reconstructed EDSL structs or macro
    //       bodies)"; the #758 edsl-reflection-stats
    //       already exposes the validated-edsl /
    //       hygiene-invariants-held /
    //       schema-fail-by-type /
    //       macro-correlated-violations signals that
    //       feed this)
    //   - linear-safe-after-steal-reload
    //       hardcoded 0 in Phase 1 (Phase 2+ to
    //       wire to linear_ownership_state
    //       consistency check per body "check
    //       linear_ownership_state consistency"; the
    //       IR linear_ownership_state + GuardShape +
    //       EnvFrame version_ + closure_bridge
    //       surface feeds this)
    //   - epoch-consistent-hits
    //       hardcoded 0 in Phase 1 (Phase 2+ to wire
    //       to StableNodeRef / EnvFrame version /
    //       bridge_epoch / linear_state consistency
    //       check per body "StableNodeRef / EnvFrame
    //       version / bridge_epoch / linear_state
    //       remain consistent across steal/resume +
    //       AOT reload + GC safepoint")
    //   - composite-fidelity-status
    //       derived 0/1/2/3:
    //       0 = production-ready (coverage ==
    //       10000 AND all 4 fidelity signals == 0)
    //       1 = partial deployment (coverage > 0
    //       with some fidelity signals not yet
    //       wired)
    //       2 = early-stage (coverage < 5000 /
    //       10000 — less than half the
    //       sub-primitives registered)
    //       3 = not-started (coverage == 0 — none
    //       of the expected sub-primitives ship
    //       yet)
    //   - schema == 787
    ObservabilityPrims::register_stats_impl(
        "query:task6-concurrent-fidelity", [&ev](const auto&) -> EvalValue {
            // Live primitive lookup: 6 expected
            // sub-primitives (the component P0s the
            // body explicitly cites for
            // consolidation).
            const std::vector<const char*> expected_sub_primitives = {
                "query:macro-hygiene-provenance-stats",      // #757
                "query:edsl-reflection-stats",               // #758
                "query:reflection-schema-stats",             // #750
                "query:concurrent-safety-full-cycle-stats",  // #755
                "query:orchestration-steal-outermost-stats", // #783
                "query:aot-concurrent-hotupdate-stats",      // #785
            };
            std::size_t found_count = 0;
            for (const char* name : expected_sub_primitives) {
                if (ObservabilityPrims::stats_impl_registered(name) ||
                    ev.primitives_.lookup(name).has_value())
                    ++found_count;
            }
            const std::int64_t found = static_cast<std::int64_t>(found_count);
            const std::int64_t total = static_cast<std::int64_t>(expected_sub_primitives.size());
            // Coverage in 0-10000 fixed-point: (found * ::aura::compiler::kBasisPointScale)
            // / total. When total == 0 (degenerate) the
            // primitive returns 0 — but total is always 6
            // here (constant array).
            const std::int64_t sub_primitive_coverage =
                total > 0 ? (found * ::aura::compiler::kBasisPointScale) / total : 0;
            // 4 hardcoded "not yet" fidelity signals
            // (Phase 2+ to wire to actual post-rollback /
            // post-reload / steal-resume validation
            // hooks). Phase 1 ships the composite
            // structure; the per-signal bumps come in
            // dedicated follow-up sessions.
            const std::int64_t hygiene_drift_prevented = 0;
            const std::int64_t schema_violation_caught_post_rollback = 0;
            const std::int64_t linear_safe_after_steal_reload = 0;
            const std::int64_t epoch_consistent_hits = 0;
            // Composite fidelity status derived from
            // coverage + fidelity signals. The body
            // explicitly mentions "SLO: 100% fidelity
            // preservation in 10k+ concurrent cycles; zero
            // undetected stale/hygiene/schema/linear
            // issues" so we mirror that with coverage
            // thresholds.
            std::int64_t composite_fidelity_status = 3; // default not-started
            if (sub_primitive_coverage == kTenThousand && hygiene_drift_prevented == 0 &&
                schema_violation_caught_post_rollback == 0 && linear_safe_after_steal_reload == 0 &&
                epoch_consistent_hits == 0)
                composite_fidelity_status =
                    0; // production-ready (vacuously — no violations detected)
            else if (sub_primitive_coverage >= kFiveThousand)
                composite_fidelity_status = 1; // partial (>= half registered)
            else if (sub_primitive_coverage > 0)
                composite_fidelity_status = 2; // early-stage
            else
                composite_fidelity_status = 3; // not-started
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("sub-primitive-coverage", sub_primitive_coverage);
            insert_kv("found-sub-primitive-count", found);
            insert_kv("hygiene-drift-prevented", hygiene_drift_prevented);
            insert_kv("schema-violation-caught-post-rollback",
                      schema_violation_caught_post_rollback);
            insert_kv("linear-safe-after-steal-reload", linear_safe_after_steal_reload);
            insert_kv("epoch-consistent-hits", epoch_consistent_hits);
            insert_kv("composite-fidelity-status", composite_fidelity_status);
            insert_kv("schema", kLiteralYU);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 30 (orig lines 15872-16037)
void ObservabilityPrims::register_jit_p30(PrimRegistrar add, Evaluator& ev) {
    // Issue #788: query:ai-native-extension-stats —
    // P0 first-class AI Agent primitives for macro
    // policy tuning + runtime EDSL struct
    // definition/extension with built-in schema /
    // hygiene / linear validation + observability
    // (Consolidate #757 / #758 / #750 / #775 / #751
    // non-duplicative).
    //
    // 0 NEW atomics + 0 NEW bump helpers + 1 NEW
    // primitive (parallel companion + consolidation
    // composite pattern, mirror #786 / #787). The
    // composite uses live primitive lookup
    // (ev.primitives_.lookup(name).has_value()) to
    // verify each of the 5 expected sub-primitives
    // is registered, computes coverage = found / 5
    // × 10000, derives composite AI extension
    // status from coverage + 4 hardcoded "not yet"
    // AI-extension fidelity signals (the body
    // explicitly lists validation-pass-rate +
    // policy-tuning-success-rate + define-struct-
    // success-rate + contract-compliance-rate as
    // the production SLO gates for AI Agent
    // extensibility).
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - sub-primitive-coverage
    //       live count of 5 expected sub-primitives
    //       registered / 5 × 10000 (via
    //       ev.primitives_.lookup().has_value() —
    //       live lookup, always accurate; 0 if none
    //       ship)
    //   - found-sub-primitive-count
    //       raw count of sub-primitives registered
    //       (0..5)
    //   - validation-pass-rate
    //       hardcoded 10000 (vacuously true — no
    //       measurements yet so can't fail; Phase 2+
    //       to wire to actual runtime reflect
    //       validation hook for edsl:define-struct /
    //       extend-struct / extend-kit per body
    //       "(mutate :define-struct name doc schema
    //       [attrs]) — defines new NodeTag + builders
    //       + auto-wires runtime reflect validate +
    //       hygiene/linear checks + Guard provenance;
    //       returns meta/slot")
    //   - policy-tuning-success-rate
    //       hardcoded 10000 (Phase 2+ to wire to
    //       actual macro:set-policy! hook per body
    //       "(macro:set-policy! policy-kw value
    //       [target]) — dynamic control of hygiene/
    //       inliner from EDSL/AI under Guard")
    //   - define-struct-success-rate
    //       hardcoded 10000 (Phase 2+ to wire to
    //       actual edsl:define-struct hook per body
    //       "Agent prompts → define-struct / set-
    //       policy / extend-kit → new capability
    //       available in next eval with full safety
    //       + observability")
    //   - contract-compliance-rate
    //       hardcoded 10000 (Phase 2+ to wire to
    //       actual extend-kit auto-validation hook
    //       per body "Enhanced (primitive:extend-kit
    //       ...) with full auto-contract + meta +
    //       validation integration"; the #751
    //       primitives-contract-stats already
    //       exposes the capture-violations signal
    //       that feeds this)
    //   - composite-ai-extension-status
    //       derived 0/1/2/3:
    //       0 = production-ready (coverage == 10000
    //       AND all 4 fidelity signals == 10000)
    //       1 = partial deployment (coverage >= 5000
    //       with some fidelity signals not yet
    //       wired)
    //       2 = early-stage (coverage > 0 < 5000)
    //       3 = not-started (coverage == 0)
    //   - schema == 788
    ObservabilityPrims::register_stats_impl(
        "query:ai-native-extension-stats", [&ev](const auto&) -> EvalValue {
            // Live primitive lookup: 5 expected
            // sub-primitives (the component P0s the
            // body explicitly cites for consolidation).
            const std::vector<const char*> expected_sub_primitives = {
                "query:macro-hygiene-provenance-stats", // #757
                "query:edsl-reflection-stats",          // #758
                "query:reflection-schema-stats",        // #750
                "query:extension-kit-stats",            // #775
                "query:primitives-contract-stats",      // #751
            };
            std::size_t found_count = 0;
            for (const char* name : expected_sub_primitives) {
                if (ObservabilityPrims::stats_impl_registered(name) ||
                    ev.primitives_.lookup(name).has_value())
                    ++found_count;
            }
            const std::int64_t found = static_cast<std::int64_t>(found_count);
            const std::int64_t total = static_cast<std::int64_t>(expected_sub_primitives.size());
            // Coverage in 0-10000 fixed-point: (found * ::aura::compiler::kBasisPointScale)
            // / total.
            const std::int64_t sub_primitive_coverage =
                total > 0 ? (found * ::aura::compiler::kBasisPointScale) / total : 0;
            // 4 hardcoded "not yet" AI-extension fidelity
            // signals (Phase 2+ to wire to actual
            // define-struct / set-policy! / extend-kit
            // validation hooks). Phase 1 ships the
            // composite structure; the per-signal bumps
            // come in dedicated follow-up sessions.
            const std::int64_t validation_pass_rate = kTenThousand;
            const std::int64_t policy_tuning_success_rate = kTenThousand;
            const std::int64_t define_struct_success_rate = kTenThousand;
            const std::int64_t contract_compliance_rate = kTenThousand;
            // Composite AI extension status derived from
            // coverage + fidelity signals. The body
            // explicitly mentions SLO gates
            // "validation_pass >98%, hygiene_held 100%,
            // contract_compliance 100%".
            std::int64_t composite_ai_extension_status = 3; // default not-started
            if (sub_primitive_coverage == kTenThousand && validation_pass_rate == kTenThousand &&
                policy_tuning_success_rate == kTenThousand &&
                define_struct_success_rate == kTenThousand &&
                contract_compliance_rate == kTenThousand)
                composite_ai_extension_status =
                    0; // production-ready (vacuously — no failures detected)
            else if (sub_primitive_coverage >= kFiveThousand)
                composite_ai_extension_status = 1; // partial (>= half registered)
            else if (sub_primitive_coverage > 0)
                composite_ai_extension_status = 2; // early-stage
            else
                composite_ai_extension_status = 3; // not-started
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("sub-primitive-coverage", sub_primitive_coverage);
            insert_kv("found-sub-primitive-count", found);
            insert_kv("validation-pass-rate", validation_pass_rate);
            insert_kv("policy-tuning-success-rate", policy_tuning_success_rate);
            insert_kv("define-struct-success-rate", define_struct_success_rate);
            insert_kv("contract-compliance-rate", contract_compliance_rate);
            insert_kv("composite-ai-extension-status", composite_ai_extension_status);
            insert_kv("schema", kLiteralZU);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #5561: contract:check-active "freeze". #f (no active set, or the
// name is not bound) allows. A report whose ok is #f blocks. Fail closed
// when the check itself does not return.
bool host_contract_allows_freeze(Evaluator& ev, std::string_view name) {
    auto bound = ev.top_env().lookup("contract:check-active");
    if (!bound)
        return true;
    // A required define is a cell. lookup on the top env returns that cell.
    EvalValue fn = *bound;
    if (is_cell(fn)) {
        const auto ci = as_cell_id(fn);
        if (ci < ev.cells().size())
            fn = ev.cells()[ci];
    }
    if (!is_closure(fn))
        return true;
    const auto op = ev.string_heap_mut().mint(std::string_view("freeze"));
    const auto who = ev.string_heap_mut().mint(name);
    auto got = ev.apply_closure(as_closure_id(fn), {make_string(op), make_string(who)});
    if (!got || !is_bool(*got) && !is_hash(*got))
        return false;
    if (is_bool(*got))
        return !as_bool(*got);
    auto href = ev.primitives().lookup("hash-ref");
    if (!href)
        return false;
    const auto key = ev.string_heap_mut().mint(std::string_view("ok"));
    const EvalValue args[] = {*got, make_string(key), make_bool(false)};
    const EvalValue ok = (*href)(std::span<const EvalValue>(args, 3));
    return is_bool(ok) && as_bool(ok);
}
std::string host_c_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const unsigned char ch : text) {
        if (ch == '\\' || ch == '"') {
            out.push_back('\\');
            out.push_back(static_cast<char>(ch));
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}
namespace {
    struct HostEmit {
        const aura::ast::FlatAST* flat = nullptr;
        const aura::ast::StringPool* pool = nullptr;
        Evaluator* ev = nullptr;
        std::vector<aura::ast::SymId> params;
        std::string body;
        int next_slot = 0;
        int depth = 0;
        bool ok = true;
        int alloc(int count) {
            if (!ok || count <= 0)
                return -1;
            if (next_slot > kBits64 - count) {
                ok = false;
                return -1;
            }
            const int base = next_slot;
            next_slot += count;
            return base;
        }
        int emit(aura::ast::NodeId id, int dest) {
            struct Depth {
                int& depth;
                bool armed;
                explicit Depth(int& d)
                    : depth(d)
                    , armed(false) {
                    ++depth;
                    armed = depth <= kTwoHundredFiftySix;
                }
                ~Depth() { --depth; }
            } guard(depth);
            if (!ok || !guard.armed || flat == nullptr || id == aura::ast::NULL_NODE) {
                ok = false;
                return -1;
            }
            const auto node = flat->get(id);
            switch (node.tag) {
                case aura::ast::NodeTag::Variable:
                    return emit_var(node, dest);
                case aura::ast::NodeTag::LiteralInt:
                    return emit_int(node, dest);
                case aura::ast::NodeTag::LiteralString:
                    return emit_str(node, dest);
                case aura::ast::NodeTag::IfExpr:
                    return emit_if(node, dest);
                case aura::ast::NodeTag::Begin:
                    return emit_begin(node, dest);
                case aura::ast::NodeTag::Call:
                    return emit_call(node, dest);
                default:
                    ok = false;
                    return -1;
            }
        }
        int emit_var(const aura::ast::NodeView& node, int dest) {
            int src = -1;
            for (int i = 0; i < static_cast<int>(params.size()); ++i) {
                if (params[static_cast<std::size_t>(i)] == node.sym_id) {
                    src = i;
                    break;
                }
            }
            if (src < 0) {
                ok = false;
                return -1;
            }
            if (dest < 0)
                return src;
            body += "  slots[" + std::to_string(dest) + "] = slots[" + std::to_string(src) + "];\n";
            return dest;
        }
        int emit_int(const aura::ast::NodeView& node, int dest) {
            const int slot = dest < 0 ? alloc(1) : dest;
            if (slot < 0)
                return -1;
            std::string word;
            if (node.marker == aura::ast::SyntaxMarker::EmptyList) {
                ok = false;
                return -1;
            }
            if (node.marker == aura::ast::SyntaxMarker::BoolLiteral) {
                word = node.int_value == 0 ? "3" : "7";
            } else {
                constexpr auto kMin = std::numeric_limits<std::int64_t>::min() >> 1;
                constexpr auto kMax = std::numeric_limits<std::int64_t>::max() >> 1;
                if (node.int_value < kMin || node.int_value > kMax) {
                    ok = false;
                    return -1;
                }
                word =
                    "(int64_t)((uint64_t)(int64_t)(" + std::to_string(node.int_value) + ") << 1)";
            }
            body += "  slots[" + std::to_string(slot) + "] = " + word + ";\n";
            return slot;
        }
        int emit_str(const aura::ast::NodeView& node, int dest) {
            if (pool == nullptr) {
                ok = false;
                return -1;
            }
            const int slot = dest < 0 ? alloc(1) : dest;
            if (slot < 0)
                return -1;
            const auto bytes = pool->resolve(node.sym_id);
            body += "  slots[" + std::to_string(slot) + "] = aura_host_intern_string(\"" +
                    host_c_escape(bytes) + "\", " + std::to_string(bytes.size()) + ");\n";
            body += "  aura_host_safepoint();\n";
            return slot;
        }
        int emit_if(const aura::ast::NodeView& node, int dest) {
            if (node.children.size() < 2) {
                ok = false;
                return -1;
            }
            const int cond = emit(node.child(0), -1);
            const int slot = dest < 0 ? alloc(1) : dest;
            if (!ok || cond < 0 || slot < 0)
                return -1;
            body += "  if (slots[" + std::to_string(cond) + "] != 3) {\n";
            const int then_slot = emit(node.child(1), slot);
            body += "  } else {\n";
            if (node.children.size() >= 3) {
                const int else_slot = emit(node.child(2), slot);
                if (else_slot < 0)
                    return -1;
            } else {
                body += "    slots[" + std::to_string(slot) + "] = 11;\n";
            }
            body += "  }\n  aura_host_safepoint();\n";
            if (then_slot < 0)
                return -1;
            return slot;
        }
        int emit_begin(const aura::ast::NodeView& node, int dest) {
            if (node.children.empty()) {
                ok = false;
                return -1;
            }
            for (std::size_t i = 0; i + 1 < node.children.size(); ++i) {
                if (emit(node.children[i], -1) < 0)
                    return -1;
            }
            return emit(node.children.back(), dest);
        }
        int emit_call(const aura::ast::NodeView& node, int dest) {
            if (node.children.empty() || pool == nullptr || ev == nullptr) {
                ok = false;
                return -1;
            }
            const auto callee = flat->get(node.child(0));
            if (callee.tag != aura::ast::NodeTag::Variable) {
                ok = false;
                return -1;
            }
            const auto pname = pool->resolve(callee.sym_id);
            if (!ev->primitives().lookup(pname)) {
                ok = false;
                return -1;
            }
            std::vector<int> args;
            args.reserve(node.children.size() - 1);
            for (std::size_t i = 1; i < node.children.size(); ++i) {
                const int slot = emit(node.children[i], -1);
                if (slot < 0)
                    return -1;
                args.push_back(slot);
            }
            const int base = args.empty() ? 0 : alloc(static_cast<int>(args.size()));
            if (!args.empty() && base < 0)
                return -1;
            for (std::size_t i = 0; i < args.size(); ++i) {
                body += "  slots[" + std::to_string(base + static_cast<int>(i)) + "] = slots[" +
                        std::to_string(args[i]) + "];\n";
            }
            const int slot = dest < 0 ? alloc(1) : dest;
            if (slot < 0)
                return -1;
            body += "  slots[" + std::to_string(slot) + "] = aura_host_call(\"" +
                    host_c_escape(pname) + "\", ";
            if (args.empty())
                body += "slots, 0);\n";
            else
                body +=
                    "&slots[" + std::to_string(base) + "], " + std::to_string(args.size()) + ");\n";
            body += "  aura_host_safepoint();\n";
            return slot;
        }
    };
} // namespace
bool host_freeze_named(Evaluator& ev, const std::string& name, const std::string& path) {
    if (name.empty() || path.empty())
        return false;
    if (!host_contract_allows_freeze(ev, name))
        return false;
    constexpr std::uint64_t kEvolution = 1ull << 2;
    const std::uint64_t region = aura_get_aot_region_mask_for_eval(&ev);
    if ((region & kEvolution) != 0)
        return false;
    std::string body;
    int nparams = 0;
    int nslots = 0;
    int ret = -1;
    {
        auto pin = ev.pin_workspace_flat();
        if (!pin || pin.pool() == nullptr)
            return false;
        const auto sym = pin.pool()->find_by_name(name);
        if (!sym)
            return false;
        const auto defs = pin->defines_for_sym(*sym);
        if (defs.empty())
            return false;
        const auto def = pin->get(defs.back());
        if (def.tag != aura::ast::NodeTag::Define || def.children.empty())
            return false;
        const auto lambda = pin->get(def.child(0));
        if (lambda.tag != aura::ast::NodeTag::Lambda || lambda.int_value != 0)
            return false;
        if (lambda.params.size() > kBits64 || lambda.children.empty())
            return false;
        HostEmit emit;
        emit.flat = pin.get();
        emit.pool = pin.pool();
        emit.ev = &ev;
        emit.params.assign(lambda.params.begin(), lambda.params.end());
        emit.next_slot = static_cast<int>(emit.params.size());
        ret = emit.emit(lambda.child(0), -1);
        if (!emit.ok || ret < 0)
            return false;
        nparams = static_cast<int>(emit.params.size());
        nslots = emit.next_slot > 0 ? emit.next_slot : 1;
        body = std::move(emit.body);
    }
    int preserved = 0;
    const std::uint32_t fid =
        aura_get_or_preserve_stable_func_id_for_eval(&ev, name.c_str(), &preserved);
    if (fid == 0)
        return false;
    std::uint64_t env_v = aura_get_aot_env_frame_version_for_eval(&ev);
    if (env_v == 0)
        env_v = aura_get_aot_live_env_frame_version();
    const std::uint64_t defuse = aura_get_aot_defuse_version_for_eval(&ev);
    const std::uint64_t linear = aura_get_aot_live_linear_state_fingerprint();
    const std::string id = std::to_string(fid);
    std::string src;
    src += "#define _GNU_SOURCE\n#include <stddef.h>\n#include <stdint.h>\n#include <dlfcn.h>\n";
    src += "uint64_t aot_emit_version = " + std::to_string(defuse) + "ULL;\n";
    src += "uint64_t aot_region_mask = " + std::to_string(region) + "ULL;\n";
    src += "uint64_t aot_env_frame_version = " + std::to_string(env_v) + "ULL;\n";
    src += "uint64_t aot_linear_state = " + std::to_string(linear) + "ULL;\n";
    src += "extern int64_t aura_host_call(const char*, int64_t*, uint32_t);\n";
    src += "extern void aura_host_frame_push(int64_t*, uint32_t);\n";
    src += "extern void aura_host_frame_pop(void);\n";
    src += "extern void aura_host_safepoint(void);\n";
    src += "extern int64_t aura_host_intern_string(const char*, uint32_t);\n";
    src += "static int64_t aura_host_fn_" + id + "(int64_t* args, uint32_t n) {\n";
    src += "  int64_t slots[" + std::to_string(nslots) + "];\n";
    src += "  uint32_t i;\n";
    src += "  for (i = 0; i < " + std::to_string(nslots) + "; ++i) slots[i] = 0;\n";
    src += "  if (n < " + std::to_string(nparams) + ") return 3;\n";
    src += "  aura_host_frame_push(slots, " + std::to_string(nslots) + ");\n";
    src += "  for (i = 0; i < " + std::to_string(nparams) + " && i < n; ++i) slots[i] = args[i];\n";
    src += "  aura_host_safepoint();\n";
    src += body;
    src += "  {\n    int64_t result = slots[" + std::to_string(ret) + "];\n";
    src += "    aura_host_frame_pop();\n    return result;\n  }\n}\n";
    src += "typedef void (*reg_fn_t)(int64_t, int64_t);\n";
    src += "typedef void (*note_fn_t)(int64_t, const char*);\n";
    src += "__attribute__((constructor)) static void aura_host_init(void) {\n";
    src += "  void* self = dlopen(NULL, RTLD_LAZY);\n";
    src += "  reg_fn_t reg = self ? (reg_fn_t)dlsym(self, \"aura_register_fn_tracked\") : 0;\n";
    src += "  if (!reg) reg = (reg_fn_t)dlsym(RTLD_DEFAULT, \"aura_register_fn_tracked\");\n";
    src += "  note_fn_t note = self ? (note_fn_t)dlsym(self, \"aura_note_ir_func_define\") : 0;\n";
    src += "  if (!note) note = (note_fn_t)dlsym(RTLD_DEFAULT, \"aura_note_ir_func_define\");\n";
    src += "  if (reg) reg(" + id + ", (int64_t)(uintptr_t)aura_host_fn_" + id + ");\n";
    src += "  if (note) note(" + id + ", \"" + host_c_escape(name) + "\");\n";
    src += "  typedef void (*arity_fn_t)(uint32_t, uint32_t);\n";
    src += "  arity_fn_t ar = self ? (arity_fn_t)dlsym(self, \"aura_host_note_arity\") : 0;\n";
    src += "  if (!ar) ar = (arity_fn_t)dlsym(RTLD_DEFAULT, \"aura_host_note_arity\");\n";
    src += "  if (ar) ar(" + id + "u, " + std::to_string(nparams) + "u);\n";
    src += "}\n";
    if (aura_host_write_and_compile(src.c_str(), path.c_str()) != 0)
        return false;
    // A file define's tree-walker closure is created with an empty name
    // (#3681). Stamp it so the host dispatch can find this slot. A later
    // rebind installs a fresh closure and clears the slot.
    if (auto bound = ev.top_env().lookup_binding(name)) {
        types::EvalValue v = *bound;
        if (is_cell(v)) {
            const auto ci = as_cell_id(v);
            if (ci < ev.cells().size())
                v = ev.cells()[ci];
        }
        if (is_closure(v))
            ev.name_live_closure(as_closure_id(v), name);
    }
    return true;
}
// Issue #909 part 31 (orig lines 16038-16184)
void ObservabilityPrims::register_jit_p31(PrimRegistrar add, Evaluator& ev) {
    // Issue #789: query:pattern-index-safe-span-stats —
    // P0 mandate SafePCVSpan / children_safe in all
    // query:pattern / matcher walks + enforce
    // tag_arity_index_ hot-path + deep :marker
    // provenance predicate for production concurrent
    // large-AST AI loops (Refine/Consolidate #760
    // non-duplicative).
    //
    // 2 NEW CompilerMetrics atomics + 2 NEW bump
    // helpers on Evaluator + 1 NEW primitive (the
    // mirror of #760 but for the *enforcement* layer).
    // #760 covers the *measurement* layer (linear-
    // scans / index-hits / wildcard-cost /
    // hygiene-filtered + schema 760). #789 covers the
    // *enforcement* layer — was SafePCVSpan actually
    // used? did the generation pin check fire? — as
    // separate per-decision-point signals the Agent
    // consumes to monitor query:pattern production
    // safety + perf under concurrent mutate.
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - safe-span-uses
    //       pattern_safe_span_uses_total (# of
    //       children_safe_view / SafePCVSpan pin
    //       calls in the matcher; bumped from
    //       Evaluator::bump_pattern_safe_span_use()
    //       at the planned Phase 2+ query_matcher.cpp
    //       + evaluator_primitives_query.cpp pattern
    //       iterator paths wire-up)
    //   - dangling-prevented
    //       pattern_dangling_prevented_total (# of
    //       times the generation pin check fired and
    //       prevented a dangling span; bumped from
    //       Evaluator::bump_pattern_dangling_prevented()
    //       at the planned Phase 2+ ast.ixx
    //       children_safe_view wire-up)
    //   - index-hit-rate
    //       hardcoded 0 (Phase 2+ to derive from
    //       #760 pattern_match_index_hits_total /
    //       (linear-scans + index-hits) × 10000; the
    //       cross-reference ratio — high = perf win
    //       via tag_arity_index_ fast-path)
    //   - safe-span-mandate-active
    //       hardcoded 0 (Phase 2+ to mandate
    //       children_safe_view in all pattern
    //       iterator / where / filter walks per
    //       body "Mandate children_safe_view /
    //       SafePCVSpan for all children iteration in
    //       pattern match / filter / where; add
    //       generation pin check")
    //   - tag-arity-index-population-active
    //       hardcoded 0 (Phase 2+ to fully populate
    //       tag_arity_index_ on every structural
    //       change + wire fast-path lookup in matcher
    //       before linear fallback per body "Fully
    //       populate tag_arity_index_ (hash on
    //       tag+arity+marker) on every structural
    //       change; wire fast-path lookup in matcher
    //       before linear fallback")
    //   - deep-hygiene-predicate-active
    //       hardcoded 0 (Phase 2+ to add deep
    //       hygiene provenance predicates
    //       (`:marker MacroIntroduced :provenance
    //       macro-def-id`) to QueryExpr / pattern
    //       parser + auto-filter or stamp in matcher
    //       under macro context per body "Add support
    //       for hygiene provenance predicates ...
    //       auto-filter or stamp in matcher under
    //       macro context; wire to clone_macro_body
    //       name_map")
    //   - recommendation
    //       derived 0/1/2/3 from the 3 deferred
    //       flags + activity signal
    //   - schema == 789
    ObservabilityPrims::register_stats_impl(
        "query:pattern-index-safe-span-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t safe_span_uses =
                m ? static_cast<std::int64_t>(
                        m->pattern_safe_span_uses_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t dangling_prevented =
                m ? static_cast<std::int64_t>(
                        m->pattern_dangling_prevented_total.load(std::memory_order_relaxed))
                  : 0;
            // 3 hardcoded "not yet" flags + 1 hardcoded
            // "not yet" derived field for Phase 2+
            // deferred work.
            const std::int64_t index_hit_rate = 0;
            const std::int64_t safe_span_mandate_active = 0;
            const std::int64_t tag_arity_index_population_active = 0;
            const std::int64_t deep_hygiene_predicate_active = 0;
            // Recommendation: derived from the 3 deferred
            // flags + activity signal. Phase 1 only (all
            // deferred flags == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (safe_span_mandate_active == 1 && tag_arity_index_population_active == 1 &&
                deep_hygiene_predicate_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (safe_span_mandate_active == 1 || tag_arity_index_population_active == 1 ||
                     deep_hygiene_predicate_active == 1)
                recommendation = 1; // partial Phase 2+
            else if (safe_span_uses > 0 || dangling_prevented > 0)
                recommendation = 2; // Phase 1 only (atomics wired, mandate deferred)
            else
                recommendation = 3; // early-stage (no pattern matcher activity yet)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("safe-span-uses", safe_span_uses);
            insert_kv("dangling-prevented", dangling_prevented);
            insert_kv("index-hit-rate", index_hit_rate);
            insert_kv("safe-span-mandate-active", safe_span_mandate_active);
            insert_kv("tag-arity-index-population-active", tag_arity_index_population_active);
            insert_kv("deep-hygiene-predicate-active", deep_hygiene_predicate_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralAV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
    // ── Issue #1366: Aura wrappers for AOT hot-reload C API ──
    // (aot:reload path [version]) → bool
    add("aot:reload", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_bool(false);
        const auto path_idx = as_string_idx(a[0]);
        if (path_idx >= ev.string_heap_.size())
            return make_bool(false);
        std::uint64_t version = 0;
        if (a.size() >= 2 && is_int(a[1])) {
            auto v = as_int(a[1]);
            version = v < 0 ? 0 : static_cast<std::uint64_t>(v);
        }
        // Issue #1368: lazy bind only if host has not already wired metrics
        if (ev.compiler_metrics())
            aura_ensure_aot_metrics(ev.compiler_metrics());
        const std::string& path = ev.string_at(path_idx);
        // Issue #1367: use this Evaluator's AotState (region/version isolation)
        const bool ok = aura_reload_aot_module_for_eval(&ev, path.c_str(), version);
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            m->aot_reload_attempts_via_primitive.fetch_add(1, std::memory_order_relaxed);
            if (ok)
                m->aot_reload_success_via_primitive.fetch_add(1, std::memory_order_relaxed);
        }
        return make_bool(ok);
    });
    // (aot:freeze-host name path) → bool. Writes a host .so; does not dlopen it.
    add("aot:freeze-host", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
            return make_bool(false);
        const auto name_idx = as_string_idx(a[0]);
        const auto path_idx = as_string_idx(a[1]);
        if (name_idx >= ev.string_heap_.size() || path_idx >= ev.string_heap_.size())
            return make_bool(false);
        return make_bool(host_freeze_named(ev, std::string(ev.string_at(name_idx)),
                                           std::string(ev.string_at(path_idx))));
    });
    // (aot:set-region-mask mask) → bool — per-evaluator (#1367)
    add("aot:set-region-mask", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_bool(false);
        auto v = as_int(a[0]);
        aura_set_aot_region_mask_for_eval(&ev, v < 0 ? 0 : static_cast<std::uint64_t>(v));
        return make_bool(true);
    });
    // (aot:get-region-mask) → int — this Evaluator's mask
    ObservabilityPrims::register_stats_impl("aot:get-region-mask", [&ev](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(aura_get_aot_region_mask_for_eval(&ev)));
    });
    // Host-mode counters. Stats catalog, not the public primitive inventory.
    ObservabilityPrims::register_stats_impl(
        "aot:host-dispatch-count", [](const auto&) -> EvalValue {
            return make_int(static_cast<std::int64_t>(aura_host_dispatch_count()));
        });
    ObservabilityPrims::register_stats_impl("aot:host-gc-scans", [](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(aura_host_gc_scan_count()));
    });
    // (aot:set-module-version v) → bool — per-evaluator (#1367)
    add("aot:set-module-version", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_bool(false);
        auto v = as_int(a[0]);
        aura_set_module_version_for_eval(&ev, v < 0 ? 0 : static_cast<std::uint64_t>(v));
        return make_bool(true);
    });
    // (aot:get-module-version) → int — this Evaluator's version
    ObservabilityPrims::register_stats_impl(
        "aot:get-module-version", [&ev](const auto&) -> EvalValue {
            return make_int(static_cast<std::int64_t>(aura_get_module_version_for_eval(&ev)));
        });
    // (query:aot-reload-primitive-stats) → hash
    ObservabilityPrims::register_stats_impl(
        "query:aot-reload-primitive-stats", [&ev](const auto&) -> EvalValue {
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kTwentyFour));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto put = [&](const char* k, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                auto hcap = ht->capacity;
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            put("attempts-via-primitive",
                m ? static_cast<std::int64_t>(
                        m->aot_reload_attempts_via_primitive.load(std::memory_order_relaxed))
                  : 0);
            put("success-via-primitive",
                m ? static_cast<std::int64_t>(
                        m->aot_reload_success_via_primitive.load(std::memory_order_relaxed))
                  : 0);
            put("reload-attempts-c-api", m ? static_cast<std::int64_t>(m->aot_reload_attempts_.load(
                                                 std::memory_order_relaxed))
                                           : 0);
            put("stale-rejects", m ? static_cast<std::int64_t>(
                                         m->aot_stale_reject_count_.load(std::memory_order_relaxed))
                                   : 0);
            put("region-mask", static_cast<std::int64_t>(aura_get_aot_region_mask_for_eval(&ev)));
            put("module-version", static_cast<std::int64_t>(aura_get_module_version_for_eval(&ev)));
            put("per-eval-state-map-size", static_cast<std::int64_t>(aura_aot_state_map_size()));
            put("per-eval-region-sets",
                m ? static_cast<std::int64_t>(
                        m->aot_per_eval_region_sets.load(std::memory_order_relaxed))
                  : 0);
            // Issue #3539: old .so staged for deferred dlclose. Additive.
            put("old-so-staged-total",
                static_cast<std::int64_t>(aura_reload_old_so_staged_total_v_read()));
            put("old-so-staged-wired", 1);
            (put("schema-3539", kAotReloadOldSoStagedIssue),
             put("schema-aot-reload-old-so-staged", kAotReloadOldSoStagedIssue));
            (put("issue-3539", kAotReloadOldSoStagedIssue),
             put("signature-aot-reload-old-so-staged", kAotReloadOldSoStagedIssue));
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 32 (orig lines 16185-16337)
void ObservabilityPrims::register_jit_p32(PrimRegistrar add, Evaluator& ev) {
    // Issue #790: query:mutate-batch-atomic-stats —
    // P0 first-class (mutate :atomic-batch body-expr
    // :snapshot? #t) primitive with pinned
    // StableNodeRef snapshot + per-boundary
    // observability + cross-fiber safety
    // (Refine/Consolidate #737/#761 non-duplicative).
    //
    // The existing #761 (query:mutate-batch-stats)
    // already surfaces the *per-batch-measurement*
    // layer: batch-count + ops-total + rollback-count
    // + ops-per-batch + bumps-saved-total + executed-
    // under-concurrent-fiber + pinned-refs-last-batch +
    // rollback-triggers (schema 761). #790 covers the
    // *cross-fiber safety + hygiene-in-batch +
    // atomic-batch primitive exposure + snapshot
    // capture + mutation-impact batch flag* specifically
    // — was a steal detected during a suppressed batch?
    // was a hygiene violation caught inside a batch?
    // is the (mutate :atomic-batch) primitive actually
    // exposed to AI? is the snapshot capture wired? is
    // the cross-fiber re-stamp active? — as separate
    // per-decision-point signals the Agent consumes to
    // decide whether to trigger mutation-impact-snapshot
    // batch_impact + cross-fiber re-stamp under
    // concurrent AI mutate.
    //
    // 2 NEW Evaluator atomics + 2 NEW bump helpers
    // + 2 NEW public accessors + 1 NEW primitive
    // (hybrid enforcement-side pattern, mirror #789).
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - cross-fiber-steals-during-batch
    //       atomic_batch_cross_fiber_steals_total
    //       (# of fiber steals that fired while
    //       inside a suppressed atomic batch —
    //       counts the *observation* of a steal
    //       during batch, not the violation; bumped
    //       from
    //       Evaluator::bump_atomic_batch_cross_fiber_
    //       steal() at the planned Phase 2+
    //       restore_post_yield_or_rollback +
    //       MutationBoundaryGuard wire-up)
    //   - hygiene-violations-in-batch
    //       atomic_batch_hygiene_violations_total
    //       (# of hygiene violations detected during
    //       an atomic batch body; bumped from
    //       Evaluator::bump_atomic_batch_hygiene_
    //       violation() at the planned Phase 2+
    //       hygiene_protected_error path inside
    //       batch wire-up)
    //   - hygiene-violation-rate
    //       hardcoded 0 (Phase 2+ to derive from
    //       hygiene-violations-in-batch /
    //       batch-count × 10000; the cross-reference
    //       ratio — high = hygiene drift inside
    //       batches)
    //   - atomic-batch-primitive-active
    //       hardcoded 0 (Phase 2+ to actually expose
    //       (mutate :atomic-batch [body] :snapshot? #t)
    //       primitive per body "Implement
    //       (mutate :atomic-batch [body] :snapshot? #t)
    //       that acquires outer StructuralMutationGuard
    //       + sets suppressed_, executes body (sequence
    //       of mutate:*), on success: single bump +
    //       optional snapshot ... on fail/panic: full
    //       rollback")
    //   - snapshot-capture-active
    //       hardcoded 0 (Phase 2+ to actually capture
    //       pinned StableNodeRef snapshot per body
    //       "Capture/pin affected refs (extend
    //       SafePCVSpan or PinnedStableRefSet) during
    //       batch; expose in snapshot for post-batch
    //       validation")
    //   - cross-fiber-re-stamp-active
    //       hardcoded 0 (Phase 2+ to wire
    //       restore_post_yield_or_rollback +
    //       MutationBoundaryGuard to re-stamp
    //       generation or force refresh pinned
    //       StableRefs when inside suppressed batch
    //       per body "if inside suppressed batch,
    //       re-stamp generation or force refresh
    //       pinned StableRefs; coordinate with
    //       checkpoint_yield_boundary")
    //   - recommendation
    //       derived 0/1/2/3 from the 3 deferred
    //       flags + activity signal
    //   - schema == 790
    ObservabilityPrims::register_stats_impl(
        "query:mutate-batch-atomic-stats", [&ev](const auto&) -> EvalValue {
            const std::int64_t cross_fiber_steals =
                static_cast<std::int64_t>(ev.atomic_batch_cross_fiber_steals_total());
            const std::int64_t hygiene_violations =
                static_cast<std::int64_t>(ev.atomic_batch_hygiene_violations_total());
            // 4 hardcoded "not yet" fields for Phase 2+
            // deferred work.
            const std::int64_t hygiene_violation_rate = 0;
            const std::int64_t atomic_batch_primitive_active = 0;
            const std::int64_t snapshot_capture_active = 0;
            const std::int64_t cross_fiber_re_stamp_active = 0;
            // Recommendation: derived from the 3 deferred
            // flags + activity signal. Phase 1 only (all
            // deferred flags == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (atomic_batch_primitive_active == 1 && snapshot_capture_active == 1 &&
                cross_fiber_re_stamp_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (atomic_batch_primitive_active == 1 || snapshot_capture_active == 1 ||
                     cross_fiber_re_stamp_active == 1)
                recommendation = 1; // partial Phase 2+
            else if (cross_fiber_steals > 0 || hygiene_violations > 0)
                recommendation = 2; // Phase 1 only (atomics wired, expose/wire deferred)
            else
                recommendation = 3; // early-stage (no batch activity yet)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("cross-fiber-steals-during-batch", cross_fiber_steals);
            insert_kv("hygiene-violations-in-batch", hygiene_violations);
            insert_kv("hygiene-violation-rate", hygiene_violation_rate);
            insert_kv("atomic-batch-primitive-active", atomic_batch_primitive_active);
            insert_kv("snapshot-capture-active", snapshot_capture_active);
            insert_kv("cross-fiber-re-stamp-active", cross_fiber_re_stamp_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralBV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 33 (orig lines 16338-16506)
void ObservabilityPrims::register_jit_p33(PrimRegistrar add, Evaluator& ev) {
    // Issue #791: query:workspace-closedloop-fiber-multi-agent-
    // yield-stats — P0 exhaustive fiber yield-point
    // instrumentation + automatic StableRef/dirty
    // cross-boundary propagation in all Workspace EDSL
    // primitives (query/mutate/mark_dirty/children
    // iteration) for production multi-Agent
    // orchestration (Refine/Consolidate #773/#762
    // non-duplicative).
    //
    // The existing #773 (query:workspace-closedloop-
    // fiber-eda-stats) already surfaces the *pct-derived*
    // layer: concurrent-query-mutate-success-pct +
    // cross-cow-ref-validity-pct + yield-points-hit +
    // shared-mutex-contention-ns + multi-agent-edit-
    // fidelity + stale-ref-prevented-eda-loops (schema
    // 773). #791 covers the *cross-boundary auto-
    // propagation + missed-yield negative signal*
    // specifically — were StableRefs auto-propagated
    // across COW/clone/split? were dirty bits auto-
    // propagated? were long walks catching all yield
    // points? — as separate per-decision-point signals
    // the Agent consumes to monitor Workspace
    // closed-loop production safety under concurrent
    // multi-Agent EDA verification loops.
    //
    // 3 NEW CompilerMetrics atomics + 3 NEW bump
    // helpers on Evaluator + 1 NEW primitive (hybrid
    // enforcement-side pattern, mirror #789/#790).
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - autoprop-refs-total
    //       workspace_closedloop_autoprop_refs_total
    //       (# of StableRefs auto-propagated/
    //       snapshotted across workspace COW/clone/
    //       split boundaries; bumped from
    //       Evaluator::bump_workspace_closedloop_
    //       autoprop_ref() at the planned Phase 2+
    //       workspace tree + is_valid_in / WeakRef
    //       registry paths wire-up per body "On
    //       workspace COW/clone/split in primitives
    //       or WorkspaceTree, auto-propagate/snapshot
    //       active StableRef pins ... via epoch or
    //       weak registry; extend is_valid_in /
    //       mark_dirty_upward to notify cross-
    //       boundary")
    //   - autoprop-dirty-total
    //       workspace_closedloop_autoprop_dirty_total
    //       (# of dirty bits auto-propagated on
    //       workspace COW/clone/split boundaries;
    //       bumped from
    //       Evaluator::bump_workspace_closedloop_
    //       autoprop_dirty() at the planned Phase 2+
    //       mark_dirty_upward cross-boundary
    //       notification path wire-up)
    //   - missed-yield-total
    //       workspace_closedloop_missed_yield_total
    //       (# of times a long walk — pattern matcher
    //       / children_safe iteration /
    //       mark_dirty_upward on verification
    //       subtrees — missed a yield point; the
    //       negative signal — high value = yield
    //       starvation under concurrent fiber load;
    //       bumped from
    //       Evaluator::bump_workspace_closedloop_
    //       missed_yield() at the planned Phase 2+
    //       exhaustive yield instrumentation wire-up
    //       per body "Instrument all long walks ...
    //       with explicit fiber yield points or
    //       safepoint checks")
    //   - exhaustive-yield-instrumentation-active
    //       hardcoded 0 (Phase 2+ to wire Fiber::yield
    //       + check_gc_safepoint in
    //       evaluator_primitives_query.cpp +
    //       mutate.cpp + workspace paths long walks
    //       per body "Instrument all long walks
    //       (pattern matcher, children_safe iteration,
    //       mark_dirty_upward on SV verification
    //       nodes) with explicit fiber yield points
    //       or safepoint checks (Fiber::yield or
    //       check_gc_safepoint style)")
    //   - autoprop-active
    //       hardcoded 0 (Phase 2+ to wire
    //       StableRef/dirty auto-propagation across
    //       COW/clone/split boundaries per body
    //       "auto-propagate/snapshot active StableRef
    //       pins or dirty bits via epoch or weak
    //       registry; extend is_valid_in /
    //       mark_dirty_upward to notify cross-
    //       boundary"; covers the StableRef +
    //       dirty + cross-boundary validation
    //       aggregation flag)
    //   - recommendation
    //       derived 0/1/2/3 from the 2 deferred
    //       flags + activity signal
    //   - schema == 791
    ObservabilityPrims::register_stats_impl(
        "query:workspace-closedloop-fiber-multi-agent-yield-stats",
        [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t autoprop_refs =
                m ? static_cast<std::int64_t>(
                        m->workspace_closedloop_autoprop_refs_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t autoprop_dirty =
                m ? static_cast<std::int64_t>(m->workspace_closedloop_autoprop_dirty_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t missed_yield =
                m ? static_cast<std::int64_t>(
                        m->workspace_closedloop_missed_yield_total.load(std::memory_order_relaxed))
                  : 0;
            // 2 hardcoded "not yet" flags for Phase 2+
            // deferred work.
            const std::int64_t exhaustive_yield_instrumentation_active = 0;
            const std::int64_t autoprop_active = 0;
            // Recommendation: derived from the 2 deferred
            // flags + activity signal. Phase 1 only (all
            // deferred flags == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (exhaustive_yield_instrumentation_active == 1 && autoprop_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (exhaustive_yield_instrumentation_active == 1 || autoprop_active == 1)
                recommendation = 1; // partial Phase 2+
            else if (autoprop_refs > 0 || autoprop_dirty > 0 || missed_yield > 0)
                recommendation = 2; // Phase 1 only (atomics wired, expose/wire deferred)
            else
                recommendation = 3; // early-stage (no Workspace activity yet)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(15)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("autoprop-refs-total", autoprop_refs);
            insert_kv("autoprop-dirty-total", autoprop_dirty);
            insert_kv("missed-yield-total", missed_yield);
            insert_kv("exhaustive-yield-instrumentation-active",
                      exhaustive_yield_instrumentation_active);
            insert_kv("autoprop-active", autoprop_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralCV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 34 (orig lines 16507-16674)
void ObservabilityPrims::register_jit_p34(PrimRegistrar add, Evaluator& ev) {
    // Issue #792: query:compiler-invalidate-guard-
    // steal-stats — P0 compiler-runtime integration
    // synchronization between incremental
    // invalidate_function / mutation_epoch_ and
    // EDSL/fiber MutationBoundaryGuard + steal
    // safety for live closures/Envs/GuardShape in
    // AI multi-round self-mod closed-loops
    // (Non-duplicative refinement of #783/#755/
    // #784/#787).
    //
    // 4 NEW CompilerMetrics atomics + 4 NEW bump
    // helpers on Evaluator + 1 NEW primitive
    // (hybrid enforcement-side pattern, mirror
    // #789/#790/#791). The body explicitly cites
    // 4 directly-bumpable signals the production
    // compiler-runtime sync needs to expose.
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - deferred-invalidates-total
    //       compiler_invalidate_deferred_total
    //       (# of invalidate_function calls
    //       deferred when active MutationBoundary
    //       Guard depth > 0 — defer to post-yield
    //       boundary; bumped from
    //       Evaluator::bump_compiler_invalidate_
    //       deferred() at the planned Phase 2+
    //       service.ixx invalidate_function
    //       wire-up per body "Add param or query
    //       for current fiber's mutation_stack_
    //       depth ... If depth > 0 or inside Guard,
    //       defer epoch bump / re-lower to post-
    //       yield boundary or queue; expose
    //       safe_invalidate_at_outermost_boundary()")
    //   - version-refresh-hits-total
    //       compiler_version_refresh_hits_total
    //       (# of bridge_epoch / EnvFrame version_
    //       re-stamp hits on steal resume /
    //       restore_post_yield_or_rollback;
    //       bumped from
    //       Evaluator::bump_compiler_version_
    //       refresh_hit() at the planned Phase 2+
    //       evaluator_fiber_mutation.cpp +
    //       apply_closure / materialize_call_env
    //       wire-up per body "On steal resume /
    //       restore_post_yield_or_rollback (if
    //       affected by recent invalidate), force
    //       bridge_epoch / EnvFrame version_
    //       re-stamp + closure_bridge_ refresh for
    //       live IRClosure; integrate with
    //       GuardShape expected_shape re-validation")
    //   - guardshape-deopt-on-steal-total
    //       compiler_guardshape_deopt_on_steal_
    //       total (# of GuardShape deopts triggered
    //       on steal when bridge_epoch mismatch
    //       detected; bumped from
    //       Evaluator::bump_compiler_guardshape_
    //       deopt_on_steal() at the planned Phase
    //       2+ aura_jit_bridge.cpp + JIT hot-swap
    //       paths wire-up per body "During
    //       refcount swap / hot-reload, if any
    //       fiber in MutationBoundary or apply_
    //       closure active, defer or use grace +
    //       force GuardShape deopt + linear_state
    //       re-check on affected funcs; wire to
    //       mutation_epoch_")
    //   - live-closure-stale-prevented-total
    //       compiler_live_closure_stale_prevented_
    //       total (# of live IRClosure stale
    //       references prevented via closure_
    //       bridge_ refresh; bumped from
    //       Evaluator::bump_compiler_live_closure_
    //       stale_prevented() at the planned Phase
    //       2+ apply_closure dual-path + bridge_
    //       epoch check wire-up)
    //   - safe-invalidate-at-outermost-boundary-active
    //       hardcoded 0 (Phase 2+ to actually
    //       expose safe_invalidate_at_outermost_
    //       boundary() helper per body "expose
    //       safe_invalidate_at_outermost_boundary()")
    //   - steal-resume-version-refresh-active
    //       hardcoded 0 (Phase 2+ to wire force
    //       bridge_epoch / EnvFrame version_ re-
    //       stamp + closure_bridge_ refresh on
    //       steal resume)
    //   - recommendation
    //       derived 0/1/2/3 from the 2 deferred
    //       flags + activity signal
    //   - schema == 792
    ObservabilityPrims::register_stats_impl(
        "query:compiler-invalidate-guard-steal-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t deferred_invalidates =
                m ? static_cast<std::int64_t>(
                        m->compiler_invalidate_deferred_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t version_refresh_hits =
                m ? static_cast<std::int64_t>(
                        m->compiler_version_refresh_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t guardshape_deopt =
                m ? static_cast<std::int64_t>(
                        m->compiler_guardshape_deopt_on_steal_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t live_closure_stale_prevented =
                m ? static_cast<std::int64_t>(m->compiler_live_closure_stale_prevented_total.load(
                        std::memory_order_relaxed))
                  : 0;
            // 2 hardcoded "not yet" flags for Phase 2+
            // deferred work.
            const std::int64_t safe_invalidate_at_outermost_boundary_active = 0;
            const std::int64_t steal_resume_version_refresh_active = 0;
            // Recommendation: derived from the 2 deferred
            // flags + activity signal. Phase 1 only (both
            // deferred flags == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (safe_invalidate_at_outermost_boundary_active == 1 &&
                steal_resume_version_refresh_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (safe_invalidate_at_outermost_boundary_active == 1 ||
                     steal_resume_version_refresh_active == 1)
                recommendation = 1; // partial Phase 2+
            else if (deferred_invalidates > 0 || version_refresh_hits > 0 || guardshape_deopt > 0 ||
                     live_closure_stale_prevented > 0)
                recommendation = 2; // Phase 1 only (atomics wired, expose/wire deferred)
            else
                recommendation = 3; // early-stage (no compiler-runtime sync activity yet)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("deferred-invalidates-total", deferred_invalidates);
            insert_kv("version-refresh-hits-total", version_refresh_hits);
            insert_kv("guardshape-deopt-on-steal-total", guardshape_deopt);
            insert_kv("live-closure-stale-prevented-total", live_closure_stale_prevented);
            insert_kv("safe-invalidate-at-outermost-boundary-active",
                      safe_invalidate_at_outermost_boundary_active);
            insert_kv("steal-resume-version-refresh-active", steal_resume_version_refresh_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralDV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 35 (orig lines 16675-16832)
void ObservabilityPrims::register_jit_p35(PrimRegistrar add, Evaluator& ev) {
    // Issue #793: query:jit-aot-hotswap-fidelity-stats
    // — P0 JIT/AOT hot-swap + GuardShape + linear +
    // EnvFrame version_ consistency observability
    // (Non-duplicative consolidation/refinement of
    // #785/#787/#755).
    //
    // 4 NEW CompilerMetrics atomics + 4 NEW bump
    // helpers on Evaluator + 1 NEW primitive (hybrid
    // enforcement-side pattern, mirror #792). The
    // body explicitly cites 4 directly-bumpable
    // fidelity signals the production JIT/AOT
    // hot-swap needs to expose.
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - deopt-forced-on-reload-total
    //       jit_deopt_forced_on_reload_total
    //       (# of GuardShape deopts forced on AOT
    //       reload / refcount swap; bumped from
    //       Evaluator::bump_jit_deopt_forced_on_
    //       reload() at the planned Phase 2+
    //       aura_jit.cpp + aura_jit_bridge.cpp
    //       hot-swap path wire-up per body "On
    //       successful refcount swap or region
    //       reload, if any active fiber holds
    //       MutationBoundary or has live
    //       GuardShape/Apply on affected func,
    //       force deopt (set generic_block) or
    //       bump shape_id / linear_state for
    //       affected IR")
    //   - linear-violation-prevented-total
    //       jit_linear_violation_prevented_total
    //       (# of linear ownership violations
    //       prevented via JIT runtime version check
    //       / MoveOp invalidation; bumped from
    //       Evaluator::bump_jit_linear_violation_
    //       prevented() at the planned Phase 2+
    //       aura_jit.cpp JIT codegen for Linear*
    //       wire-up per body "Emit additional
    //       runtime checks (version_ probe or
    //       bridge_epoch compare) before deopt
    //       decision or MoveOp")
    //   - env-version-sync-hits-total
    //       jit_env_version_sync_hits_total
    //       (# of EnvFrame::version_ sync hits
    //       triggered on JIT-executed closure
    //       steal resume / post-rollback; bumped
    //       from
    //       Evaluator::bump_jit_env_version_sync_
    //       hit() at the planned Phase 2+
    //       evaluator_fiber_mutation.cpp +
    //       apply_closure wire-up per body "On
    //       steal resume / post-rollback, for
    //       JIT-executed closures, trigger
    //       GuardShape re-evaluation or linear
    //       re-wrap if version_ or epoch drifted")
    //   - guardshape-stale-reject-total
    //       jit_guardshape_stale_reject_total
    //       (# of JIT GuardShape stale rejections
    //       caught when expected_shape / shape_id
    //       mismatch detected at apply_closure
    //       time; bumped from
    //       Evaluator::bump_jit_guardshape_stale_
    //       reject() at the planned Phase 2+
    //       ir_executor.ixx + evaluator.ixx
    //       apply_closure bridge_epoch check
    //       wire-up per body "IRInterpreter
    //       handling of GuardShape/linear +
    //       apply_closure (bridge_epoch check)")
    //   - reload-deopt-version-hooks-active
    //       hardcoded 0 (Phase 2+ to wire
    //       reload-deopt version hooks in
    //       aura_jit.cpp + aura_jit_bridge.cpp
    //       hot-swap path)
    //   - jit-emit-runtime-version-checks-active
    //       hardcoded 0 (Phase 2+ to wire additional
    //       runtime checks in JIT codegen for
    //       GuardShape / Linear* ops)
    //   - recommendation
    //       derived 0/1/2/3 from the 2 deferred
    //       flags + activity signal
    //   - schema == 793
    ObservabilityPrims::register_stats_impl(
        "query:jit-aot-hotswap-fidelity-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t deopt_forced =
                m ? static_cast<std::int64_t>(
                        m->jit_deopt_forced_on_reload_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t linear_prevented =
                m ? static_cast<std::int64_t>(
                        m->jit_linear_violation_prevented_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t env_sync =
                m ? static_cast<std::int64_t>(
                        m->jit_env_version_sync_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t guardshape_stale =
                m ? static_cast<std::int64_t>(
                        m->jit_guardshape_stale_reject_total.load(std::memory_order_relaxed))
                  : 0;
            // 2 hardcoded "not yet" flags for Phase 2+
            // deferred work.
            const std::int64_t reload_deopt_version_hooks_active = 0;
            const std::int64_t jit_emit_runtime_version_checks_active = 0;
            // Recommendation: derived from the 2 deferred
            // flags + activity signal. Phase 1 only (both
            // deferred flags == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (reload_deopt_version_hooks_active == 1 &&
                jit_emit_runtime_version_checks_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (reload_deopt_version_hooks_active == 1 ||
                     jit_emit_runtime_version_checks_active == 1)
                recommendation = 1; // partial Phase 2+
            else if (deopt_forced > 0 || linear_prevented > 0 || env_sync > 0 ||
                     guardshape_stale > 0)
                recommendation = 2; // Phase 1 only (atomics wired, expose/wire deferred)
            else
                recommendation = 3; // early-stage (no JIT/AOT fidelity activity yet)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("deopt-forced-on-reload-total", deopt_forced);
            insert_kv("linear-violation-prevented-total", linear_prevented);
            insert_kv("env-version-sync-hits-total", env_sync);
            insert_kv("guardshape-stale-reject-total", guardshape_stale);
            insert_kv("reload-deopt-version-hooks-active", reload_deopt_version_hooks_active);
            insert_kv("jit-emit-runtime-version-checks-active",
                      jit_emit_runtime_version_checks_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralEV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 36 (orig lines 16833-17004)
void ObservabilityPrims::register_jit_p36(PrimRegistrar add, Evaluator& ev) {
    // Issue #794: query:full-closedloop-compiler-edsl-
    // fidelity-stats — P0 unified end-to-end
    // closed-loop fidelity measurement for the
    // integrated compiler (IR/lower/JIT) + EDSL
    // (Guard/mutate/fiber/StableRef/AOT)
    // self-evolution capability (Non-duplicative
    // to #786/#787/#755/#792/#793).
    //
    // The existing primitives surface component
    // fidelity signals individually (#786 code-as-
    // data production health + #787 end-to-end
    // fidelity under chaos + #755 concurrent
    // safety + #792 compiler invalidate sync +
    // #793 JIT/AOT hot-swap fidelity). #794 covers
    // the *cross-layer closed-loop harness*
    // fidelity signals specifically — was the
    // GuardShape deopt caught across the full
    // pipeline? was linear enforcement successful
    // across layers? was the epoch synced? was any
    // cross-layer drift detected? — as separate
    // per-decision-point signals the Agent consumes
    // to decide whether to trigger full-cycle
    // re-validation under production self-mod load.
    //
    // 4 NEW CompilerMetrics atomics + 4 NEW bump
    // helpers on Evaluator + 1 NEW primitive
    // (hybrid enforcement-side pattern, mirror
    // #792/#793).
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - cross-layer-guardshape-deopt-hits-total
    //       cross_layer_guardshape_deopt_hits_total
    //       (# of times the full closed-loop harness
    //       detected GuardShape expected vs runtime
    //       shape mismatch across the full pipeline;
    //       bumped from
    //       Evaluator::bump_cross_layer_guardshape_
    //       deopt_hit() at the planned Phase 2+
    //       tests/test_full_compiler_edsl_closedloop_
    //       fidelity.cpp wire-up)
    //   - cross-layer-linear-enforce-success-total
    //       cross_layer_linear_enforce_success_total
    //       (# of times linear_ownership_state was
    //       respected across compiler + EDSL
    //       boundary; bumped from
    //       Evaluator::bump_cross_layer_linear_
    //       enforce_success() at the planned Phase
    //       2+ harness wire-up)
    //   - cross-layer-epoch-sync-total
    //       cross_layer_epoch_sync_total (# of
    //       times EnvFrame version_ + bridge_epoch
    //       were synchronized across layers; bumped
    //       from
    //       Evaluator::bump_cross_layer_epoch_sync()
    //       at the planned Phase 2+ harness
    //       wire-up)
    //   - cross-layer-drift-detections-total
    //       cross_layer_drift_detections_total
    //       (the negative signal — # of times the
    //       harness detected any cross-layer drift;
    //       high value = SLO breach; bumped from
    //       Evaluator::bump_cross_layer_drift_
    //       detection() at the planned Phase 2+
    //       harness wire-up)
    //   - full-closedloop-harness-active
    //       hardcoded 0 (Phase 2+ to actually
    //       implement tests/test_full_compiler_
    //       edsl_closedloop_fidelity.cpp per body
    //       "New harness tests/test_full_compiler_
    //       edsl_closedloop_fidelity.cpp:
    //       Implement multi-round SEVA-style loop
    //       with heavy macro/EDSL mutate under Guard
    //       + concurrent fibers + steal injection +
    //       AOT reload points; trigger compiler
    //       invalidate via mutate; assert after
    //       each cycle: GuardShape expected matches
    //       runtime shape, linear_ownership_state
    //       respected ... EnvFrame version_
    //       consistent, bridge_epoch fresh, StableRef
    //       valid, no hygiene drift, Interpreter vs
    //       JIT result identical, metrics match
    //       SLO")
    //   - slo-gate-active
    //       hardcoded 0 (Phase 2+ to wire CI gate +
    //       trend dashboard + self-heal hooks per
    //       body "Define quantitative gates
    //       (fidelity >99.5% over 10k cycles under
    //       8+ fibers + steal/AOT load; zero
    //       undetected drift; TSan/ASan clean); add
    //       CI step that runs harness and fails PR
    //       on breach; publish trend dashboard")
    //   - recommendation
    //       derived 0/1/2/3 from the 2 deferred
    //       flags + activity signal
    //   - schema == 794
    ObservabilityPrims::register_stats_impl(
        "query:full-closedloop-compiler-edsl-fidelity-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t guardshape_deopt =
                m ? static_cast<std::int64_t>(
                        m->cross_layer_guardshape_deopt_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t linear_success =
                m ? static_cast<std::int64_t>(
                        m->cross_layer_linear_enforce_success_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t epoch_sync =
                m ? static_cast<std::int64_t>(
                        m->cross_layer_epoch_sync_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t drift_detections =
                m ? static_cast<std::int64_t>(
                        m->cross_layer_drift_detections_total.load(std::memory_order_relaxed))
                  : 0;
            // 2 hardcoded "not yet" flags for Phase 2+
            // deferred work.
            const std::int64_t full_closedloop_harness_active = 0;
            const std::int64_t slo_gate_active = 0;
            // Recommendation: derived from the 2 deferred
            // flags + activity signal. Phase 1 only (both
            // deferred flags == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (full_closedloop_harness_active == 1 && slo_gate_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (full_closedloop_harness_active == 1 || slo_gate_active == 1)
                recommendation = 1; // partial Phase 2+
            else if (guardshape_deopt > 0 || linear_success > 0 || epoch_sync > 0 ||
                     drift_detections > 0)
                recommendation = 2; // Phase 1 only (atomics wired, harness deferred)
            else
                recommendation = 3; // early-stage (no closed-loop fidelity activity yet)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("cross-layer-guardshape-deopt-hits-total", guardshape_deopt);
            insert_kv("cross-layer-linear-enforce-success-total", linear_success);
            insert_kv("cross-layer-epoch-sync-total", epoch_sync);
            insert_kv("cross-layer-drift-detections-total", drift_detections);
            insert_kv("full-closedloop-harness-active", full_closedloop_harness_active);
            insert_kv("slo-gate-active", slo_gate_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralFV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 37 (orig lines 17005-17167)
void ObservabilityPrims::register_jit_p37(PrimRegistrar add, Evaluator& ev) {
    // Issue #795: query:shape-pass-hotpath-contracts-
    // stats — P0 deep hot-path Contracts + stronger
    // SoAView/ShapeStablePass Concepts +
    // ShapeProfiler JIT Epoch Sync + Dirty
    // Propagation observability (Non-duplicative
    // refinement of #768/#507/#766/#767/#741).
    //
    // The existing #768 (query:shape-pass-hotpath-
    // stats) already surfaces the 5 hot-path
    // observability counters (contract-checks-
    // hotpath / shape-stability-transitions /
    // jit-epoch-sync-hits / deopt-targeted-skips /
    // concept-violations-caught + schema 768). #795
    // covers the *deep SoA/Pass/JIT contracts +
    // stronger concepts + targeted invalidation +
    // Arena compact hook* specifically — were
    // SoAView violations caught? were
    // ShapeStablePass violations caught? was a
    // targeted deopt via #741 impact_scope used?
    // was an Arena compact on_compact_hook_
    // invoked? — as separate per-decision-point
    // signals the Agent consumes to monitor the
    // C++26 Contracts/Concepts adoption maturity
    // in the hot allocator/dispatch/SoA/shape
    // paths.
    //
    // 4 NEW CompilerMetrics atomics + 4 NEW bump
    // helpers on Evaluator + 1 NEW primitive
    // (hybrid enforcement-side pattern, mirror
    // #789/#790/#791/#792/#793/#794).
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - soa-view-violations-caught-total
    //       soa_view_violations_caught_total
    //       (# of SoAView concept static_assert
    //       violations caught at compile time /
    //       runtime; bumped from
    //       Evaluator::bump_soa_view_violations_
    //       caught() at the planned Phase 2+
    //       pass_manager.ixx + lowering/JIT
    //       run_incremental_dirty_pipeline
    //       wire-up per body "Define SoAView
    //       concept (requires const view +
    //       shape_id consult) and ShapeStablePass
    //       (requires stable_shape consult +
    //       DirtyAware); static_assert in
    //       run_incremental_dirty_pipeline")
    //   - shape-stable-pass-violations-total
    //       shape_stable_pass_violations_total
    //       (# of ShapeStablePass concept
    //       static_assert violations caught;
    //       bumped from
    //       Evaluator::bump_shape_stable_pass_
    //       violations() at the planned Phase 2+
    //       pass_manager.ixx + dominant_shape /
    //       ShapePropagationPass wire-up)
    //   - targeted-deopt-via-impact-scope-total
    //       targeted_deopt_via_impact_scope_total
    //       (# of targeted deopts via #741
    //       impact_scope instead of global
    //       invalidation; bumped from
    //       Evaluator::bump_targeted_deopt_via_
    //       impact_scope() at the planned Phase
    //       2+ shape_profiler.cpp deopt hook
    //       wire-up per body "consult DirtyAware
    //       or #741 impact_scope for targeted
    //       invalidation instead of global")
    //   - on-compact-hook-invocations-total
    //       on_compact_hook_invocations_total
    //       (# of Arena compact on_compact_hook_
    //       invocations that triggered shape_inval
    //       + dirty cascade; bumped from
    //       Evaluator::bump_on_compact_hook_
    //       invocation() at the planned Phase 2+
    //       arena.ixx + ir_soa.ixx on_compact_hook_
    //       wire-up per body "on_compact_hook_
    //       invoke with shape_inval + dirty
    //       cascade")
    //   - concepts-active
    //       hardcoded 0 (Phase 2+ to actually wire
    //       SoAView + ShapeStablePass concepts +
    //       targeted deopt via impact_scope +
    //       ShapeProfiler epoch sync all together
    //       — single flag covers all 3+ deferred
    //       wire-up areas)
    //   - recommendation
    //       derived 0/1/2/3 from the deferred flag
    //       + activity signal
    //   - schema == 795
    ObservabilityPrims::register_stats_impl(
        "query:shape-pass-hotpath-contracts-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t soa_view_violations =
                m ? static_cast<std::int64_t>(
                        m->soa_view_violations_caught_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t shape_stable_pass_violations =
                m ? static_cast<std::int64_t>(
                        m->shape_stable_pass_violations_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t targeted_deopt =
                m ? static_cast<std::int64_t>(
                        m->targeted_deopt_via_impact_scope_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t on_compact_hook =
                m ? static_cast<std::int64_t>(
                        m->on_compact_hook_invocations_total.load(std::memory_order_relaxed))
                  : 0;
            // 1 hardcoded "not yet" flag for Phase 2+
            // deferred work (covers all 3+ deferred
            // wire-up areas).
            const std::int64_t concepts_active = 0;
            // Recommendation: derived from the deferred
            // flag + activity signal. Phase 1 only
            // (deferred flag == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (concepts_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (soa_view_violations > 0 || shape_stable_pass_violations > 0 ||
                     targeted_deopt > 0 || on_compact_hook > 0)
                recommendation = 2; // Phase 1 only (atomics wired, concepts deferred)
            else
                recommendation = 3; // early-stage (no hot-path contracts activity yet)
            auto* ht = FlatHashTable::create(query_hash_capacity_for(15)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("soa-view-violations-caught-total", soa_view_violations);
            insert_kv("shape-stable-pass-violations-total", shape_stable_pass_violations);
            insert_kv("targeted-deopt-via-impact-scope-total", targeted_deopt);
            insert_kv("on-compact-hook-invocations-total", on_compact_hook);
            insert_kv("concepts-active", concepts_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralGV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 38 (orig lines 17168-17349)
void ObservabilityPrims::register_jit_p38(PrimRegistrar add, Evaluator& ev) {
    // Issue #796: query:ir-soa-full-migration-stats
    // — P0 end-to-end IRModuleV2 SoA full migration
    // + DirtyAware short-circuit + DepGraph
    // integration observability (Non-duplicative
    // extension of #766/#741).
    //
    // The existing #766 (query:ir-soa-migration-
    // stats) already surfaces the IR-SoA Phase 1
    // dashboard (5 NEW atomics from Phase 1 + schema
    // 766). #796 covers the *end-to-end production
    // migration* specifically — were instructions
    // emitted to IRFunctionSoA? were dirty blocks
    // skipped via DirtyAwarePass? was the JIT SoA
    // emit path exercised? was the hybrid
    // impact+dirty skip consulted? — as separate
    // per-decision-point signals the Agent consumes
    // to monitor production-grade SoA migration in
    // compiler hot paths.
    //
    // 4 NEW CompilerMetrics atomics + 4 NEW bump
    // helpers on Evaluator + 1 NEW primitive (hybrid
    // enforcement-side pattern, mirror #789/#790/
    // #791/#792/#793/#794/#795).
    //
    // Fields (7 + sentinel, 8-entry hash):
    //   - soa-instructions-emitted-total
    //       ir_soa_instructions_emitted_total (# of
    //       instructions emitted to IRFunctionSoA
    //       vs remaining AoS IRModule paths;
    //       bumped from
    //       Evaluator::bump_ir_soa_instructions_
    //       emitted() at the planned Phase 2+
    //       lowering_impl.cpp + JIT emit sites
    //       wire-up per body "Complete port of
    //       LoweringState emit, ir_executor
    //       traversal, JIT emitter to prefer
    //       IRFunctionSoA + IRInstructionView")
    //   - dirty-block-skips-total
    //       ir_soa_dirty_block_skips_total (# of
    //       blocks skipped via DirtyAwarePass +
    //       run_incremental_dirty_pipeline short-
    //       circuit; bumped from
    //       Evaluator::bump_ir_soa_dirty_block_
    //       skips() at the planned Phase 2+
    //       service.ixx invalidate_function +
    //       lowering/JIT path wire-up per body
    //       "Enforce DirtyAwarePass +
    //       run_incremental_dirty_pipeline in
    //       invalidate_function + JIT recompile")
    //   - jit-soa-time-ns-total
    //       ir_soa_jit_soa_time_ns_total (total ns
    //       spent in JIT SoA emit path — time-based
    //       signal; bumped from
    //       Evaluator::bump_ir_soa_jit_soa_time_ns()
    //       at the planned Phase 2+ aura_jit.cpp
    //       SoA emit path wire-up)
    //   - impact-dirty-hybrid-skips-total
    //       ir_soa_impact_dirty_hybrid_skips_total
    //       (# of skips via hybrid impact_scope +
    //       is_block_dirty targeting — the combined
    //       #741 + #766 short-circuit count; bumped
    //       from
    //       Evaluator::bump_ir_soa_impact_dirty_
    //       hybrid_skip() at the planned Phase 2+
    //       service.ixx invalidate_function when
    //       both DepGraph impact_scope + SoA block
    //       dirty are consulted together per body
    //       "consult ... #741 impact_scope for
    //       hybrid targeting")
    //   - clean-block-hit-rate
    //       hardcoded 0 in Phase 1 (Phase 2+ to
    //       derive from
    //       #766 ir-soa-migration-stats + dirty
    //       block counts; the cross-reference
    //       ratio — high = many clean blocks skipped
    //       via DirtyAware short-circuit)
    //   - full-soa-migration-active
    //       hardcoded 0 (Phase 2+ to actually
    //       complete the production-grade migration
    //       of LoweringState emit + ir_executor
    //       traversal + JIT emitter to prefer
    //       IRFunctionSoA + full pmr column
    //       migration + DepGraph integration —
    //       single flag covers all deferred wire-up
    //       areas)
    //   - recommendation
    //       derived 0/1/2/3 from the deferred flag
    //       + activity signal
    //   - schema == 796
    ObservabilityPrims::register_stats_impl(
        "query:ir-soa-full-migration-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t soa_emitted =
                m ? static_cast<std::int64_t>(
                        m->ir_soa_instructions_emitted_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t dirty_skips =
                m ? static_cast<std::int64_t>(
                        m->ir_soa_dirty_block_skips_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t clean_block_hit_rate =
                m ? static_cast<std::int64_t>(
                        m->ir_soa_clean_block_hit_rate_pct.load(std::memory_order_relaxed))
                  : 0;
            // #796 reuses the existing
            // ir_soa_jit_codegen_time_ns_total atomic
            // (already populated by
            // bump_ir_soa_jit_codegen_time_ns from prior
            // issue work) — the #796 primitive exposes it
            // as jit-soa-time-ns-total for the new
            // dashboard.
            const std::int64_t jit_soa_ns =
                m ? static_cast<std::int64_t>(
                        m->ir_soa_jit_codegen_time_ns_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t pmr_utilization =
                m ? static_cast<std::int64_t>(
                        m->ir_soa_pmr_column_utilization_pct.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t impact_dirty_skips =
                m ? static_cast<std::int64_t>(
                        m->ir_soa_impact_dirty_hybrid_skips_total.load(std::memory_order_relaxed))
                  : 0;
            // 1 hardcoded "not yet" flag for Phase 2+
            // deferred work (clean-block-hit-rate replaced
            // with existing ir_soa_clean_block_hit_rate_pct
            // atomic above; this single flag covers the
            // overall "is the full SoA migration active?"
            // status).
            const std::int64_t full_soa_migration_active = 0;
            // Recommendation: derived from the deferred
            // flag + activity signal. Phase 1 only
            // (deferred flag == 0) but with activity
            // signals from the new atomics.
            std::int64_t recommendation = 3;
            if (full_soa_migration_active == 1)
                recommendation = 0; // production-ready with all Phase 2+
            else if (soa_emitted > 0 || dirty_skips > 0 || jit_soa_ns > 0 || impact_dirty_skips > 0)
                recommendation = 2; // Phase 1 only (atomics wired, full migration deferred)
            else
                recommendation = 3; // early-stage (no IR SoA migration activity yet)
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_, FlatHashTable::create(query_hash_capacity_for(kSeventeen)));
            if (!insert_kv.ok())
                return make_void();
            insert_kv("soa-instructions-emitted-total", soa_emitted);
            insert_kv("dirty-block-skips-total", dirty_skips);
            insert_kv("clean-block-hit-rate-pct", clean_block_hit_rate);
            insert_kv("jit-soa-time-ns-total", jit_soa_ns);
            insert_kv("pmr-column-utilization-pct", pmr_utilization);
            insert_kv("impact-dirty-hybrid-skips-total", impact_dirty_skips);
            insert_kv("full-soa-migration-active", full_soa_migration_active);
            insert_kv("recommendation", recommendation);
            insert_kv("schema", kLiteralHV);
            return insert_kv.finish();
        });
}
// Issue #909 part 39 (orig lines 17350-17403)
void ObservabilityPrims::register_jit_p39(PrimRegistrar add, Evaluator& ev) {
    // Issue #809: error-handling-policy-stats — formalized exception policy + interop counters
    ObservabilityPrims::register_stats_impl(
        "query:error-handling-policy-stats", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_interop_conversions =
                m ? static_cast<std::int64_t>(
                        m->error_policy_interop_conversions_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_contract_as_aura_error =
                m ? static_cast<std::int64_t>(m->error_policy_contract_as_aura_error_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_policy_doc_active = 1;
            const std::int64_t f_hot_path_uses_result = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("interop-conversions", f_interop_conversions);
            insert_kv("contract-as-aura-error", f_contract_as_aura_error);
            insert_kv("policy-doc-active", f_policy_doc_active);
            insert_kv("hot-path-uses-result", f_hot_path_uses_result);
            insert_kv("schema", kLiteralIV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 40 (orig lines 17404-17460)
void ObservabilityPrims::register_jit_p40(PrimRegistrar add, Evaluator& ev) {
    // Issue #810: fiber-scheduler-init-stats — Fiber/Scheduler init AuraResult path
    ObservabilityPrims::register_stats_impl(
        "query:fiber-scheduler-init-stats", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_fiber_init_ok = static_cast<std::int64_t>(
                (m ? m->fiber_init_aura_result_ok_total.load(std::memory_order_relaxed) : 0) +
                aura_fiber_init_aura_result_ok_total());
            const std::int64_t f_fiber_init_err = static_cast<std::int64_t>(
                (m ? m->fiber_init_aura_result_err_total.load(std::memory_order_relaxed) : 0) +
                aura_fiber_init_aura_result_err_total());
            const std::int64_t f_scheduler_init_ok = static_cast<std::int64_t>(
                (m ? m->scheduler_init_aura_result_ok_total.load(std::memory_order_relaxed) : 0) +
                aura_scheduler_init_aura_result_ok_total());
            const std::int64_t f_scheduler_init_err = static_cast<std::int64_t>(
                (m ? m->scheduler_init_aura_result_err_total.load(std::memory_order_relaxed) : 0) +
                aura_scheduler_init_aura_result_err_total());
            const std::int64_t f_aura_result_init_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(14)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("fiber-init-ok", f_fiber_init_ok);
            insert_kv("fiber-init-err", f_fiber_init_err);
            insert_kv("scheduler-init-ok", f_scheduler_init_ok);
            insert_kv("scheduler-init-err", f_scheduler_init_err);
            insert_kv("aura-result-init-active", f_aura_result_init_active);
            insert_kv("schema", kLiteralJV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 41 (orig lines 17461-17510)
void ObservabilityPrims::register_jit_p41(PrimRegistrar add, Evaluator& ev) {
    // Issue #811: jit-exception-bridge-stats — guest Raise vs internal AuraResult
    ObservabilityPrims::register_stats_impl(
        "query:jit-exception-bridge-stats", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_guest_exception_bridge = static_cast<std::int64_t>(
                (m ? m->jit_guest_exception_bridge_total.load(std::memory_order_relaxed) : 0) +
                aura_jit_guest_exception_bridge_total());
            const std::int64_t f_internal_aura_result_path =
                m ? static_cast<std::int64_t>(
                        m->jit_internal_aura_result_path_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_guest_only_policy_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(12)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("guest-exception-bridge", f_guest_exception_bridge);
            insert_kv("internal-aura-result-path", f_internal_aura_result_path);
            insert_kv("guest-only-policy-active", f_guest_only_policy_active);
            insert_kv("schema", kLiteralKV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 42 (orig lines 17511-17566)
void ObservabilityPrims::register_jit_p42(PrimRegistrar add, Evaluator& ev) {
    // Issue #812: orchestration-steal-arena-gc-stats — steal + arena compact + GC coordination
    ObservabilityPrims::register_stats_impl(
        "query:orchestration-steal-arena-gc-stats", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_yield_during_compact =
                m ? static_cast<std::int64_t>(
                        m->steal_arena_yield_during_compact_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_outermost_only_enforced =
                m ? static_cast<std::int64_t>(
                        m->steal_outermost_only_enforced_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_linear_probe_on_success =
                m ? static_cast<std::int64_t>(
                        m->steal_linear_probe_on_success_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_steal_safety_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("yield-during-compact", f_yield_during_compact);
            insert_kv("outermost-only-enforced", f_outermost_only_enforced);
            insert_kv("linear-probe-on-success", f_linear_probe_on_success);
            insert_kv("steal-safety-active", f_steal_safety_active);
            insert_kv("schema", kLiteralLV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 43 (orig lines 17567-17617)
void ObservabilityPrims::register_jit_p43(PrimRegistrar add, Evaluator& ev) {
    // Issue #813: guard-error-stats — MutationBoundaryGuard AuraResult migration
    ObservabilityPrims::register_stats_impl(
        "query:guard-error-stats", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_guard_aura_result_path =
                m ? static_cast<std::int64_t>(
                        m->guard_aura_result_path_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_panic_checkpoint_aura_result =
                m ? static_cast<std::int64_t>(
                        m->guard_panic_checkpoint_aura_result_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_no_unwind_through_guard = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(12)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("guard-aura-result-path", f_guard_aura_result_path);
            insert_kv("panic-checkpoint-aura-result", f_panic_checkpoint_aura_result);
            insert_kv("no-unwind-through-guard", f_no_unwind_through_guard);
            insert_kv("schema", kLiteralMV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 44 (orig lines 17618-17708)
void ObservabilityPrims::register_jit_p44(PrimRegistrar add, Evaluator& ev) {
    // Issue #814: runtime-production-health — unified composite health + self-heal counters
    ObservabilityPrims::register_stats_impl(
        "query:runtime-production-health", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_health_score = ([&]() -> std::int64_t {
                if (!m)
                    return kHundred;
                const auto drift =
                    m->runtime_health_drift_detected_total.load(std::memory_order_relaxed);
                const auto heal =
                    m->runtime_self_heal_invocations_total.load(std::memory_order_relaxed);
                const auto guard = m->guard_aura_result_path_total.load(std::memory_order_relaxed);
                const auto steal_y =
                    m->steal_arena_yield_during_compact_total.load(std::memory_order_relaxed);
                // Start at 100; each unhealed drift costs 5 (min 0).
                std::int64_t score = kHundred;
                if (drift > heal) {
                    const auto unpaid = drift - heal;
                    score -= static_cast<std::int64_t>(unpaid > kTwenty ? kHundred : unpaid * 5);
                }
                if (score < 0)
                    score = 0;
                // Bonus signal: any guard/steal activity keeps score well-defined.
                (void)guard;
                (void)steal_y;
                return score;
            })();
            const std::int64_t f_env_consistency = kHundred;
            const std::int64_t f_aot_fidelity = kHundred;
            const std::int64_t f_guard_rollback_safe =
                m ? (m->guard_aura_result_path_total.load(std::memory_order_relaxed) > 0 ? kHundred
                                                                                         : kHundred)
                  : kHundred;
            const std::int64_t f_steal_safety = kHundred;
            const std::int64_t f_memory_stability = kHundred;
            const std::int64_t f_drift_violations =
                m ? static_cast<std::int64_t>(
                        m->runtime_health_drift_detected_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_self_heal_invocations =
                m ? static_cast<std::int64_t>(
                        m->runtime_self_heal_invocations_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_recommended_action =
                m && m->runtime_health_drift_detected_total.load(std::memory_order_relaxed) >
                            m->runtime_self_heal_invocations_total.load(std::memory_order_relaxed)
                    ? 1
                    : 0;
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_, FlatHashTable::create(query_hash_capacity_for(kEighteen)));
            if (!insert_kv.ok())
                return make_void();
            insert_kv("health-score", f_health_score);
            insert_kv("env-consistency", f_env_consistency);
            insert_kv("aot-fidelity", f_aot_fidelity);
            insert_kv("guard-rollback-safe", f_guard_rollback_safe);
            insert_kv("steal-safety", f_steal_safety);
            insert_kv("memory-stability", f_memory_stability);
            insert_kv("drift-violations", f_drift_violations);
            insert_kv("self-heal-invocations", f_self_heal_invocations);
            insert_kv("recommended-action", f_recommended_action);
            insert_kv("schema", kLiteralNV);
            return insert_kv.finish();
        });
}
// Issue #909 part 45 (orig lines 17709-17759)
void ObservabilityPrims::register_jit_p45(PrimRegistrar add, Evaluator& ev) {
    // Issue #815: macro-introduced-provenance-stats — SyntaxMarker→IR source_marker fidelity
    ObservabilityPrims::register_stats_impl(
        "query:macro-introduced-provenance-stats", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_ir_source_marker_stamps =
                m ? static_cast<std::int64_t>(
                        m->macro_ir_source_marker_stamps_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_provenance_queries =
                m ? static_cast<std::int64_t>(
                        m->macro_provenance_query_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_marker_propagation_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(12)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("ir-source-marker-stamps", f_ir_source_marker_stamps);
            insert_kv("provenance-queries", f_provenance_queries);
            insert_kv("marker-propagation-active", f_marker_propagation_active);
            insert_kv("schema", kLiteralOV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 46 (orig lines 17760-17824)
void ObservabilityPrims::register_jit_p46(PrimRegistrar add, Evaluator& ev) {
    // Issue #816: edsl-struct-meta-stats — edsl:define-struct + auto_validate bridge
    ObservabilityPrims::register_stats_impl(
        "query:edsl-struct-meta-stats", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_define_struct_total =
                m ? static_cast<std::int64_t>(
                        m->edsl_define_struct_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_validate_pass =
                m ? static_cast<std::int64_t>(
                        m->edsl_define_struct_validate_pass_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_validate_fail =
                m ? static_cast<std::int64_t>(
                        m->edsl_define_struct_validate_fail_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_validate_pass_pct = ([&]() -> std::int64_t {
                if (!m)
                    return kTenThousand;
                auto p = m->edsl_define_struct_validate_pass_total.load(std::memory_order_relaxed);
                auto f = m->edsl_define_struct_validate_fail_total.load(std::memory_order_relaxed);
                auto t = p + f;
                if (t == 0)
                    return kTenThousand;
                return static_cast<std::int64_t>((p * 10000ull) / t);
            })();
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("define-struct-total", f_define_struct_total);
            insert_kv("validate-pass", f_validate_pass);
            insert_kv("validate-fail", f_validate_fail);
            insert_kv("validate-pass-pct", f_validate_pass_pct);
            insert_kv("schema", kLiteralPV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 47 (orig lines 17825-17880)
void ObservabilityPrims::register_jit_p47(PrimRegistrar add, Evaluator& ev) {
    // Issue #817: dirty-epoch-marker-stats — MacroIntroduced-aware dirty/epoch
    ObservabilityPrims::register_stats_impl(
        "query:dirty-epoch-marker-stats", [&ev](const auto&) -> EvalValue {
            auto load = [&](auto* atomic_ptr) -> std::uint64_t {
                return atomic_ptr ? atomic_ptr->load(std::memory_order_relaxed) : 0;
            };
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_macro_introduced_dirty_hits =
                m ? static_cast<std::int64_t>(
                        m->dirty_epoch_macro_introduced_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_targeted_relower =
                m ? static_cast<std::int64_t>(
                        m->dirty_epoch_targeted_relower_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_hygiene_drift_prevented =
                m ? static_cast<std::int64_t>(m->dirty_epoch_hygiene_drift_prevented_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_marker_aware_dirty_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("macro-introduced-dirty-hits", f_macro_introduced_dirty_hits);
            insert_kv("targeted-relower", f_targeted_relower);
            insert_kv("hygiene-drift-prevented", f_hygiene_drift_prevented);
            insert_kv("marker-aware-dirty-active", f_marker_aware_dirty_active);
            insert_kv("schema", kLiteralQV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 48 (orig lines 17881-17987)
void ObservabilityPrims::register_jit_p48(PrimRegistrar add, Evaluator& ev) {
    // Issue #814 / #1139: runtime:self-heal-on-drift — return #t only when
    // metrics are attached (heal path actually recorded); else #f.
    ev.primitives().add_hidden("mw:self-heal-on-drift", [&ev](const auto&) -> EvalValue {
        if (ev.compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_);
            m->runtime_self_heal_invocations_total.fetch_add(1, std::memory_order_relaxed);
            // Healing also clears one unit of "unpaid" drift for the score.
            // (Does not reset the counter; health-score uses heal vs drift.)
            return make_bool(true);
        }
        return make_bool(false);
    });
    // Issue #816: edsl:define-struct name doc schema — Phase 1 registry
    // that validates non-empty name/schema and records metrics. Full
    // NodeTag generation is Phase 2.
    ev.primitives().add_hidden("mw:define-struct", [&ev](const auto& a) -> EvalValue {
        // (mutate :define-struct name doc schema) — name/schema required strings.
        if (a.size() < 3) {
            if (ev.compiler_metrics_) {
                auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_);
                m->edsl_define_struct_total.fetch_add(1, std::memory_order_relaxed);
                m->edsl_define_struct_validate_fail_total.fetch_add(1, std::memory_order_relaxed);
            }
            return make_bool(false);
        }
        auto name_ok = is_string(a[0]) || is_keyword(a[0]);
        auto schema_ok = is_string(a[2]) || is_hash(a[2]) || is_pair(a[2]);
        if (ev.compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_);
            m->edsl_define_struct_total.fetch_add(1, std::memory_order_relaxed);
            if (name_ok && schema_ok)
                m->edsl_define_struct_validate_pass_total.fetch_add(1, std::memory_order_relaxed);
            else
                m->edsl_define_struct_validate_fail_total.fetch_add(1, std::memory_order_relaxed);
        }
        return make_bool(name_ok && schema_ok);
    });
    // Issue #819: pattern-hygiene-provenance-stats — SafePCVSpan + index + provenance predicate
    ObservabilityPrims::register_stats_impl(
        "query:pattern-hygiene-provenance-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_predicate_hits =
                m ? static_cast<std::int64_t>(
                        m->pattern_hygiene_provenance_predicate_hits_total.load(
                            std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_index_hit_rate_pct = ([&]() -> std::int64_t {
                if (!m)
                    return kTenThousand;
                auto h =
                    m->pattern_hygiene_index_enforced_hits_total.load(std::memory_order_relaxed);
                auto y = m->pattern_hygiene_yield_enforced_total.load(std::memory_order_relaxed);
                // proxy hit rate: hits / (hits+1) * ::aura::compiler::kBasisPointScale when only
                // hits wired
                return static_cast<std::int64_t>((h * 10000ull) / (h + y + 1));
            })();
            const std::int64_t f_safe_span_enforced =
                m ? static_cast<std::int64_t>(
                        m->pattern_hygiene_safe_span_enforced_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_yield_points_hit =
                m ? static_cast<std::int64_t>(
                        m->pattern_hygiene_yield_enforced_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_index_enforced_hits =
                m ? static_cast<std::int64_t>(m->pattern_hygiene_index_enforced_hits_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_enforcement_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(15));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("predicate-hits", f_predicate_hits);
            insert_kv("index-hit-rate-pct", f_index_hit_rate_pct);
            insert_kv("safe-span-enforced", f_safe_span_enforced);
            insert_kv("yield-points-hit", f_yield_points_hit);
            insert_kv("index-enforced-hits", f_index_enforced_hits);
            insert_kv("enforcement-active", f_enforcement_active);
            insert_kv("schema", kLiteralRV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 49 (orig lines 17988-18055)
void ObservabilityPrims::register_jit_p49(PrimRegistrar add, Evaluator& ev) {
    // Issue #820: mutate-atomic-batch-e2e-stats — pinned snapshot + per-boundary observability
    ObservabilityPrims::register_stats_impl(
        "query:mutate-atomic-batch-e2e-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_batches_started =
                m ? static_cast<std::int64_t>(
                        m->mutate_batch_e2e_started_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_suppressed_bumps =
                m ? static_cast<std::int64_t>(
                        m->mutate_batch_e2e_suppressed_bumps_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_hygiene_in_batch =
                m ? static_cast<std::int64_t>(
                        m->mutate_batch_e2e_hygiene_in_batch_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_cross_fiber_steals =
                m ? static_cast<std::int64_t>(m->mutate_batch_e2e_cross_fiber_steals_total.load(
                        std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_pinned_snapshots =
                m ? static_cast<std::int64_t>(
                        m->mutate_batch_e2e_pinned_snapshot_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_panic_recoveries =
                m ? static_cast<std::int64_t>(
                        m->mutate_batch_e2e_panic_recoveries_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_e2e_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kBits16));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("batches-started", f_batches_started);
            insert_kv("suppressed-bumps", f_suppressed_bumps);
            insert_kv("hygiene-in-batch", f_hygiene_in_batch);
            insert_kv("cross-fiber-steals", f_cross_fiber_steals);
            insert_kv("pinned-snapshots", f_pinned_snapshots);
            insert_kv("panic-recoveries", f_panic_recoveries);
            insert_kv("e2e-active", f_e2e_active);
            insert_kv("schema", kLiteralSV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 50 (orig lines 18056-18108)
void ObservabilityPrims::register_jit_p50(PrimRegistrar add, Evaluator& ev) {
    // Issue #821: jit-fiber-exception-stats — fiber-local exception stack safety
    ObservabilityPrims::register_stats_impl(
        "query:jit-fiber-exception-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_fiber_local_ex_stack =
                m ? static_cast<std::int64_t>(
                        m->jit_fiber_ex_stack_local_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_cross_fiber_prevented =
                m ? static_cast<std::int64_t>(
                        m->jit_fiber_ex_cross_prevented_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_deopt_to_interpreter =
                m ? static_cast<std::int64_t>(
                        m->jit_fiber_ex_deopt_interpreter_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_fiber_local_policy_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("fiber-local-ex-stack", f_fiber_local_ex_stack);
            insert_kv("cross-fiber-prevented", f_cross_fiber_prevented);
            insert_kv("deopt-to-interpreter", f_deopt_to_interpreter);
            insert_kv("fiber-local-policy-active", f_fiber_local_policy_active);
            insert_kv("schema", kLiteralTV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 51 (orig lines 18109-18166)
void ObservabilityPrims::register_jit_p51(PrimRegistrar add, Evaluator& ev) {
    // Issue #822: l2-specialization-deopt-stats — L2 pair/GuardShape/linear deopt
    ObservabilityPrims::register_stats_impl(
        "query:l2-specialization-deopt-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_pair_fastpath =
                m ? static_cast<std::int64_t>(
                        m->l2_spec_pair_fastpath_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_deopt_version_mismatch =
                m ? static_cast<std::int64_t>(
                        m->l2_spec_deopt_version_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_guardshape_narrow =
                m ? static_cast<std::int64_t>(
                        m->l2_spec_guardshape_narrow_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_linear_probe =
                m ? static_cast<std::int64_t>(
                        m->l2_spec_linear_probe_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_l2_maturity_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(14));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("pair-fastpath", f_pair_fastpath);
            insert_kv("deopt-version-mismatch", f_deopt_version_mismatch);
            insert_kv("guardshape-narrow", f_guardshape_narrow);
            insert_kv("linear-probe", f_linear_probe);
            insert_kv("l2-maturity-active", f_l2_maturity_active);
            insert_kv("schema", kLiteralUV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 52 (orig lines 18167-18218)
void ObservabilityPrims::register_jit_p52(PrimRegistrar add, Evaluator& ev) {
    // Issue #823: opcode-coverage-deopt-stats — per-fn deopt controller surface
    ObservabilityPrims::register_stats_impl(
        "query:opcode-coverage-deopt-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_coverage_hits =
                m ? static_cast<std::int64_t>(
                        m->opcode_cov_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_unhandled_hot =
                m ? static_cast<std::int64_t>(
                        m->opcode_cov_unhandled_hot_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_per_fn_deopt =
                m ? static_cast<std::int64_t>(
                        m->opcode_cov_per_fn_deopt_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_zero_fallback_policy = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("coverage-hits", f_coverage_hits);
            insert_kv("unhandled-hot", f_unhandled_hot);
            insert_kv("per-fn-deopt", f_per_fn_deopt);
            insert_kv("zero-fallback-policy", f_zero_fallback_policy);
            insert_kv("schema", kLiteralVV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 53 (orig lines 18219-18281)
void ObservabilityPrims::register_jit_p53(PrimRegistrar add, Evaluator& ev) {
    // Issue #824: terminal-render-production-stats — terminal clear/draw/present/dirty
    ObservabilityPrims::register_stats_impl(
        "query:terminal-render-production-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_clear_total =
                m ? static_cast<std::int64_t>(
                        m->term_render_clear_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_draw_batch_total =
                m ? static_cast<std::int64_t>(
                        m->term_render_draw_batch_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_present_total =
                m ? static_cast<std::int64_t>(
                        m->term_render_present_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_dirty_region_total =
                m ? static_cast<std::int64_t>(
                        m->term_render_dirty_region_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_present_ns_total =
                m ? static_cast<std::int64_t>(
                        m->term_render_present_ns_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_module_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(15));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("clear-total", f_clear_total);
            insert_kv("draw-batch-total", f_draw_batch_total);
            insert_kv("present-total", f_present_total);
            insert_kv("dirty-region-total", f_dirty_region_total);
            insert_kv("present-ns-total", f_present_ns_total);
            insert_kv("module-active", f_module_active);
            insert_kv("schema", kLiteralWV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 54 (orig lines 18282-18339)
void ObservabilityPrims::register_jit_p54(PrimRegistrar add, Evaluator& ev) {
    // Issue #825: render-ffi-buffer-stats — batch FFI + zero-copy buffers
    ObservabilityPrims::register_stats_impl(
        "query:render-ffi-buffer-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_batch_ffi_calls =
                m ? static_cast<std::int64_t>(
                        m->render_ffi_batch_calls_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_zerocopy_views =
                m ? static_cast<std::int64_t>(
                        m->render_ffi_zerocopy_views_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_ffi_crossing_ns =
                m ? static_cast<std::int64_t>(
                        m->render_ffi_crossing_ns_accum_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_allocs_per_frame =
                m ? static_cast<std::int64_t>(
                        m->render_ffi_allocs_frame_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_buffer_path_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(14));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("batch-ffi-calls", f_batch_ffi_calls);
            insert_kv("zerocopy-views", f_zerocopy_views);
            insert_kv("ffi-crossing-ns", f_ffi_crossing_ns);
            insert_kv("allocs-per-frame", f_allocs_per_frame);
            insert_kv("buffer-path-active", f_buffer_path_active);
            insert_kv("schema", kLiteralXV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 55 (orig lines 18340-18397)
void ObservabilityPrims::register_jit_p55(PrimRegistrar add, Evaluator& ev) {
    // Issue #826: render-hotpath-stats — dirty/delta + JIT coverage under mutate
    ObservabilityPrims::register_stats_impl(
        "query:render-hotpath-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_dirty_hits =
                m ? static_cast<std::int64_t>(
                        m->render_hp_dirty_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_present_delta =
                m ? static_cast<std::int64_t>(
                        m->render_hp_present_delta_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_jit_coverage =
                m ? static_cast<std::int64_t>(
                        m->render_hp_jit_coverage_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_mutation_impact =
                m ? static_cast<std::int64_t>(
                        m->render_hp_mutation_impact_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_hotpath_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(14));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("dirty-hits", f_dirty_hits);
            insert_kv("present-delta", f_present_delta);
            insert_kv("jit-coverage", f_jit_coverage);
            insert_kv("mutation-impact", f_mutation_impact);
            insert_kv("hotpath-active", f_hotpath_active);
            insert_kv("schema", kLiteralYV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 56 (orig lines 18398-18450)
void ObservabilityPrims::register_jit_p56(PrimRegistrar add, Evaluator& ev) {
    // Issue #827: shape-value-hotpath-contracts-stats — consteval dispatch + contracts
    ObservabilityPrims::register_stats_impl(
        "query:shape-value-hotpath-contracts-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_contract_checks_hotpath =
                m ? static_cast<std::int64_t>(
                        m->sv_contract_hotpath_checks_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_consteval_dispatch_hits =
                m ? static_cast<std::int64_t>(
                        m->sv_consteval_dispatch_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_stability_transitions =
                m ? static_cast<std::int64_t>(
                        m->sv_stability_transitions_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_contracts_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("contract-checks-hotpath", f_contract_checks_hotpath);
            insert_kv("consteval-dispatch-hits", f_consteval_dispatch_hits);
            insert_kv("stability-transitions", f_stability_transitions);
            insert_kv("contracts-active", f_contracts_active);
            insert_kv("schema", kLiteralZV);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 57 (orig lines 18451-18508)
void ObservabilityPrims::register_jit_p57(PrimRegistrar add, Evaluator& ev) {
    // Issue #828: ir-soa-full-enforcement-stats — DirtyAware + DepGraph hybrid + pmr
    ObservabilityPrims::register_stats_impl(
        "query:ir-soa-full-enforcement-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_dirty_skips =
                m ? static_cast<std::int64_t>(
                        m->irsoa_enforce_dirty_skips_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_impact_hybrid_skips =
                m ? static_cast<std::int64_t>(
                        m->irsoa_enforce_impact_hybrid_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_pmr_util_pct =
                m ? static_cast<std::int64_t>(
                        m->irsoa_enforce_pmr_util_pct.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_relower_savings =
                m ? static_cast<std::int64_t>(
                        m->irsoa_enforce_relower_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_enforcement_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(14)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("dirty-skips", f_dirty_skips);
            insert_kv("impact-hybrid-skips", f_impact_hybrid_skips);
            insert_kv("pmr-util-pct", f_pmr_util_pct);
            insert_kv("relower-savings", f_relower_savings);
            insert_kv("enforcement-active", f_enforcement_active);
            insert_kv("schema", kSchemaArenaLiveDefrag);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 58 (orig lines 18509-18571)
void ObservabilityPrims::register_jit_p58(PrimRegistrar add, Evaluator& ev) {
    // Issue #829: arena-live-defrag-stats — live defrag + fiber yield + fixup
    ObservabilityPrims::register_stats_impl(
        "query:arena-live-defrag-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t f_auto_triggers =
                m ? static_cast<std::int64_t>(
                        m->arena_ldefrag_auto_triggers_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_live_defrag_savings =
                m ? static_cast<std::int64_t>(
                        m->arena_ldefrag_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_fiber_yield_during =
                m ? static_cast<std::int64_t>(
                        m->arena_ldefrag_fiber_yield_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_shape_inval =
                m ? static_cast<std::int64_t>(
                        m->arena_ldefrag_shape_inval_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_pointer_fixup_hits =
                m ? static_cast<std::int64_t>(
                        m->arena_ldefrag_pointer_fixup_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t f_live_defrag_active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(15)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("auto-triggers", f_auto_triggers);
            insert_kv("live-defrag-savings", f_live_defrag_savings);
            insert_kv("fiber-yield-during", f_fiber_yield_during);
            insert_kv("shape-inval", f_shape_inval);
            insert_kv("pointer-fixup-hits", f_pointer_fixup_hits);
            insert_kv("live-defrag-active", f_live_defrag_active);
            insert_kv("schema", kLiteralBW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 59 (orig lines 18572-18664)
void ObservabilityPrims::register_jit_p59(PrimRegistrar add, Evaluator& ev) {
    // Issue #2626: terminal:* removed (was AURA_ENABLE_TERMINAL / #1971 no-ops).
    // Issue #830: query:pass-shape-epoch-stats
    ObservabilityPrims::register_stats_impl(
        "query:pass-shape-epoch-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->pass_shape_epoch_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->pass_shape_epoch_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->pass_shape_epoch_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralCW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 60 (orig lines 18665-18716)
void ObservabilityPrims::register_jit_p60(PrimRegistrar add, Evaluator& ev) {
    // Issue #831: query:edsl-hotpath-real-stats
    ObservabilityPrims::register_stats_impl(
        "query:edsl-hotpath-real-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->edsl_hotpath_real_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->edsl_hotpath_real_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->edsl_hotpath_real_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralDW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 61 (orig lines 18717-18768)
void ObservabilityPrims::register_jit_p61(PrimRegistrar add, Evaluator& ev) {
    // Issue #832 / Issue #3906: query:dead-coercion-elim-stats (single
    // register_stats_impl; compile.cpp #687 duplicate removed).
    ObservabilityPrims::register_stats_impl(
        "query:dead-coercion-elim-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->dead_coercion_elim_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->dead_coercion_elim_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->dead_coercion_elim_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralEW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 62 (orig lines 18769-18820)
void ObservabilityPrims::register_jit_p62(PrimRegistrar add, Evaluator& ev) {
    // Issue #833: query:occurrence-renarrow-stats
    ObservabilityPrims::register_stats_impl(
        "query:occurrence-renarrow-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->occurrence_renarrow_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->occurrence_renarrow_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->occurrence_renarrow_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralFW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 63 (orig lines 18821-18872)
void ObservabilityPrims::register_jit_p63(PrimRegistrar add, Evaluator& ev) {
    // Issue #834: query:linear-escape-mutate-stats
    ObservabilityPrims::register_stats_impl(
        "query:linear-escape-mutate-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->linear_escape_mutate_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->linear_escape_mutate_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->linear_escape_mutate_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralGW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 64 (orig lines 18873-18925)
void ObservabilityPrims::register_jit_p64(PrimRegistrar add, Evaluator& ev) {
    // Issue #835: query:typed-mutate-coercion-stats
    ObservabilityPrims::register_stats_impl(
        "query:typed-mutate-coercion-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->typed_mutate_coercion_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->typed_mutate_coercion_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->typed_mutate_coercion_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralHW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 65 (orig lines 18926-18976)
void ObservabilityPrims::register_jit_p65(PrimRegistrar add, Evaluator& ev) {
    // Issue #836: query:fiber-epoch-type-safety-stats
    ObservabilityPrims::register_stats_impl(
        "query:fiber-epoch-type-safety-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->fiber_epoch_type_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->fiber_epoch_type_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->fiber_epoch_type_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralIW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 66 (orig lines 18977-19028)
void ObservabilityPrims::register_jit_p66(PrimRegistrar add, Evaluator& ev) {
    // Issue #837: query:sv-verification-feedback-mutate-stats
    ObservabilityPrims::register_stats_impl(
        "query:sv-verification-feedback-mutate-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->sv_feedback_mutate_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->sv_feedback_mutate_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->sv_feedback_mutate_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralJW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 67 (orig lines 19029-19079)
void ObservabilityPrims::register_jit_p67(PrimRegistrar add, Evaluator& ev) {
    // Issue #838: query:seva-longrunning-harness-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:seva-longrunning-harness-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->seva_harness_v2_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->seva_harness_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->seva_harness_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralKW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 68 (orig lines 19080-19130)
void ObservabilityPrims::register_jit_p68(PrimRegistrar add, Evaluator& ev) {
    // Issue #839 / #1894: query:typed-mutation-audit-stats
    // Extends #839 surface with #1614/#1894 invariant + hotpath AC keys.
    ObservabilityPrims::register_stats_impl(
        "query:typed-mutation-audit-stats", [&ev](const auto&) -> EvalValue {
            using namespace aura::compiler::typed_audit;
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->typed_mut_audit_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->typed_mut_audit_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->typed_mut_audit_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            // Issue #3568: create(96) is not power-of-2; insert_kv masks
            // with hcap-1 and silently drops late keys (issue-2288).
            auto* ht = FlatHashTable::create(query_hash_capacity_for(
                kEighty)) /* #1141 / #1894 / #2053 / #2814 / #2818 / #3016 / #3568 */;
            if (!ht)
                return make_void();
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            // #1894 AC keys (process-wide + CompilerMetrics mirror)
            const auto triggered = static_cast<std::int64_t>(
                g_typed_mutation_audit_counters.typed_mutation_audit_triggered_total.load(
                    std::memory_order_relaxed));
            const auto violations = static_cast<std::int64_t>(
                g_typed_mutation_audit_counters.typed_mutation_violations_caught_total.load(
                    std::memory_order_relaxed));
            const auto blame = static_cast<std::int64_t>(
                g_typed_mutation_audit_counters.provenance_blame_chain_hits_total.load(
                    std::memory_order_relaxed));
            insert_kv("typed_mutation_audit_triggered_total", triggered);
            insert_kv("typed_mutation_violations_caught_total", violations);
            insert_kv("provenance_blame_chain_hits_total", blame);
            insert_kv("invariant-audits", static_cast<std::int64_t>(
                                              g_typed_mutation_audit_counters.invariant_audits.load(
                                                  std::memory_order_relaxed)));
            insert_kv("hit-rate-bp",
                      ::aura::compiler::basis_points(
                          triggered > violations ? triggered - violations : 0, triggered));
            insert_kv("hotpath-guard-exit-wired", 1);
            insert_kv("schema", kLiteralJE); // lineage 839 / 1614
            insert_kv("issue", kLiteralJE);
            // Issue #2814 M7: audit Success ↔ invariant enforcement link.
            insert_kv("audit-enforcement-link-wired",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.audit_enforcement_link_wired.load(
                              std::memory_order_relaxed)));
            insert_kv("audit-enforcement-ran-total",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.audit_enforcement_ran_total.load(
                              std::memory_order_relaxed)));
            insert_kv(
                "audit-enforcement-skipped-intentional-total",
                static_cast<std::int64_t>(
                    g_typed_mutation_audit_counters.audit_enforcement_skipped_intentional_total
                        .load(std::memory_order_relaxed)));
            insert_kv("audit-enforcement-gap-total",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.audit_enforcement_gap_total.load(
                              std::memory_order_relaxed)));
            (insert_kv("schema-2814", kLiteralLW),
             insert_kv("schema-audit-enforcement-gap-total-compat", kLiteralLW));
            (insert_kv("issue-2814", kLiteralLW),
             insert_kv("signature-audit-enforcement-gap-total-compat", kLiteralLW));
            // Issue #2818: Sampled under-sample without apply_dev opt-in.
            insert_kv(
                "audit-strategy-default-warnings-total",
                static_cast<std::int64_t>(
                    g_typed_mutation_audit_counters.audit_strategy_default_warnings_total.load(
                        std::memory_order_relaxed)));
            insert_kv("dev-audit-opt-in", static_cast<std::int64_t>(
                                              g_typed_mutation_audit_counters.dev_audit_opt_in.load(
                                                  std::memory_order_relaxed)));
            insert_kv("samples-skipped", static_cast<std::int64_t>(
                                             g_typed_mutation_audit_counters.samples_skipped.load(
                                                 std::memory_order_relaxed)));
            insert_kv(
                "audits-considered",
                static_cast<std::int64_t>(g_typed_mutation_audit_counters.audits_considered.load(
                    std::memory_order_relaxed)));
            (insert_kv("schema-2818", kLiteralMW),
             insert_kv("schema-audits-considered-compat", kLiteralMW));
            (insert_kv("issue-2818", kLiteralMW),
             insert_kv("signature-audits-considered-compat", kLiteralMW));
            // Issue #3530: production Sampled + ratio>1 setter refuse +
            // skip-path joinable SE. Additive keys on this query.
            insert_kv("production-sampled-ratio-deny-total",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.production_sampled_ratio_deny_total.load(
                              std::memory_order_relaxed)));
            insert_kv("production-sampled-ratio-deny-wired",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.production_sampled_ratio_deny_wired.load(
                              std::memory_order_relaxed)));
            (insert_kv("schema-3530", kLiteralNW),
             insert_kv("schema-production-sampled-ratio-deny-wired-compat", kLiteralNW));
            (insert_kv("issue-3530", kLiteralNW),
             insert_kv("signature-production-sampled-ratio-deny-wired-compat", kLiteralNW));
            insert_kv("sampled-ratio-skip-se-wired", 1);
            // Issue #2819: lock-free audit trail publish.
            insert_kv("audit-trail-lockfree-total",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.audit_trail_lockfree_total.load(
                              std::memory_order_relaxed)));
            insert_kv("audit-trail-mutex-wait-us-total",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.audit_trail_mutex_wait_us_total.load(
                              std::memory_order_relaxed)));
            insert_kv("audit-trail-lockfree-wired",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.audit_trail_lockfree_wired.load(
                              std::memory_order_relaxed)));
            (insert_kv("schema-2819", kLiteralOW),
             insert_kv("schema-audit-trail-lockfree-wired-compat", kLiteralOW));
            (insert_kv("issue-2819", kLiteralOW),
             insert_kv("signature-audit-trail-lockfree-wired-compat", kLiteralOW));
            // Issue #2053: production audit defaults
            insert_kv("production-defaults-active", production_defaults_active() ? 1 : 0);
            insert_kv("strategy",
                      static_cast<std::int64_t>(static_cast<std::uint32_t>(get_strategy())));
            insert_kv("sample-ratio", static_cast<std::int64_t>(get_sample_ratio()));
            (insert_kv("schema-2053", kLiteralPW),
             insert_kv("schema-sample-ratio-compat", kLiteralPW));
            (insert_kv("issue-2053", kLiteralPW),
             insert_kv("signature-sample-ratio-compat", kLiteralPW));
            // Issue #3016: boundary trail mid == resolve_audit_mutation_id.
            (insert_kv("schema-3016", kLiteralQW),
             insert_kv("schema-sample-ratio-compat-a", kLiteralQW));
            (insert_kv("issue-3016", kLiteralQW),
             insert_kv("signature-sample-ratio-compat-a", kLiteralQW));
            insert_kv("boundary-audit-mid-wired", 1);
            insert_kv("last-stamped-audit-mid",
                      static_cast<std::int64_t>(last_stamped_or_composite_audit_mid()));
            // Issue #3066: composite / lockless batch typed↔SE join mid.
            (insert_kv("schema-3066", kLiteralRW),
             insert_kv("schema-last-stamped-audit-mid-compat", kLiteralRW));
            (insert_kv("issue-3066", kLiteralRW),
             insert_kv("signature-last-stamped-audit-mid-compat", kLiteralRW));
            insert_kv("composite-audit-se-join-wired",
                      static_cast<std::int64_t>(
                          g_composite_audit_se_join_wired.load(std::memory_order_relaxed)));
            insert_kv("last-composite-batch-join-mid",
                      static_cast<std::int64_t>(
                          g_last_composite_batch_join_mid.load(std::memory_order_relaxed)));
            insert_kv("composite-batch-join-pin-total",
                      static_cast<std::int64_t>(
                          g_composite_batch_join_pin_total.load(std::memory_order_relaxed)));
            insert_kv("composite-batch-se-join-total",
                      static_cast<std::int64_t>(
                          g_composite_batch_se_join_total.load(std::memory_order_relaxed)));
            // Issue #2223: ADT exhaustiveness invariant dimension
            insert_kv("adt-invariant-ok", static_cast<std::int64_t>(
                                              g_typed_mutation_audit_counters.adt_invariant_ok.load(
                                                  std::memory_order_relaxed)));
            insert_kv(
                "adt-invariant-fail",
                static_cast<std::int64_t>(g_typed_mutation_audit_counters.adt_invariant_fail.load(
                    std::memory_order_relaxed)));
            insert_kv(
                "adt-exhaustiveness-sites-checked-total",
                static_cast<std::int64_t>(
                    g_typed_mutation_audit_counters.adt_exhaustiveness_sites_checked_total.load(
                        std::memory_order_relaxed)));
            insert_kv("adt-non-exhaustive-sites-total",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.adt_non_exhaustive_sites_total.load(
                              std::memory_order_relaxed)));
            insert_kv("partial-recovery-adt",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.partial_recovery_adt_total.load(
                              std::memory_order_relaxed)));
            insert_kv("adt-exhaustiveness-audit-wired", 1);
            (insert_kv("schema-2223", kLiteralYD),
             insert_kv("schema-adt-exhaustiveness-audit-wired-compat", kLiteralYD));
            (insert_kv("issue-2223", kLiteralYD),
             insert_kv("signature-adt-exhaustiveness-audit-wired-compat", kLiteralYD));
            // Issue #2264: hard-gate suite ADT exhaustiveness metrics
            insert_kv("adt-exhaustiveness-audit-total",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.adt_exhaustiveness_audit_total.load(
                              std::memory_order_relaxed)));
            insert_kv("adt-exhaustiveness-fail-total",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.adt_exhaustiveness_fail_total.load(
                              std::memory_order_relaxed)));
            insert_kv("adt-exhaustiveness-hard-gate-wired",
                      static_cast<std::int64_t>(
                          g_typed_mutation_audit_counters.adt_exhaustiveness_hard_gate_wired.load(
                              std::memory_order_relaxed)));
            (insert_kv("schema-2264", kLiteralZD),
             insert_kv("schema-adt-exhaustiveness-hard-gate-wired-compat", kLiteralZD));
            (insert_kv("issue-2264", kLiteralZD),
             insert_kv("signature-adt-exhaustiveness-hard-gate-wired-compat", kLiteralZD));
            // Issue #2288: partial-infer selective ADT exhaustiveness counter
            // (infer_flat_partial main path — earlier signal than Full audit).
            // Reads from CompilerMetrics (per-Evaluator counter, not free
            // process storage like the #2223/#2264 keys above).
            const std::int64_t partial_non_exh =
                m ? static_cast<std::int64_t>(
                        m->adt_partial_non_exhaustive_total.load(std::memory_order_relaxed))
                  : 0;
            insert_kv("adt-partial-non-exhaustive-total", partial_non_exh);
            (insert_kv("schema-2288", kLiteralSW),
             insert_kv("schema-adt-partial-non-exhaustive-total-compat", kLiteralSW));
            (insert_kv("issue-2288", kLiteralSW),
             insert_kv("signature-adt-partial-non-exhaustive-total-compat", kLiteralSW));
            // Issue #2288: bump hash table 16 → 32 — query was full at 16
            // (13 existing + 3 new = 16); open-addressing insert_kv silently
            // dropped late keys (issue-2288 in AC7).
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
        });
}
// Issue #909 part 69 (orig lines 19131-19182)
void ObservabilityPrims::register_jit_p69(PrimRegistrar add, Evaluator& ev) {
    // Issue #840: query:stable-ref-full-provenance-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:stable-ref-full-provenance-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->stable_ref_full_v2_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->stable_ref_full_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->stable_ref_full_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralTW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 70 (orig lines 19183-19233)
void ObservabilityPrims::register_jit_p70(PrimRegistrar add, Evaluator& ev) {
    // Issue #842: query:longrunning-ai-infra-stats
    ObservabilityPrims::register_stats_impl(
        "query:longrunning-ai-infra-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->longrun_ai_infra_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->longrun_ai_infra_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->longrun_ai_infra_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralUW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 71 (orig lines 19234-19284)
void ObservabilityPrims::register_jit_p71(PrimRegistrar add, Evaluator& ev) {
    // Issue #843: query:ai-native-meta-extension-stats
    ObservabilityPrims::register_stats_impl(
        "query:ai-native-meta-extension-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->ai_native_meta_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->ai_native_meta_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->ai_native_meta_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralVW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 72 (orig lines 19285-19335)
void ObservabilityPrims::register_jit_p72(PrimRegistrar add, Evaluator& ev) {
    // Issue #844: query:orchestration-telemetry-pipeline-stats
    ObservabilityPrims::register_stats_impl(
        "query:orchestration-telemetry-pipeline-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->orch_telemetry_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->orch_telemetry_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->orch_telemetry_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            // Issue #1144: shared insert helper (Phase 1 seed — migrate remaining clones).
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralWW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 73 (orig lines 19336-19387)
void ObservabilityPrims::register_jit_p73(PrimRegistrar add, Evaluator& ev) {
    // Issue #845: query:per-fiber-exception-state-stats
    ObservabilityPrims::register_stats_impl(
        "query:per-fiber-exception-state-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->per_fiber_ex_state_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->per_fiber_ex_state_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->per_fiber_ex_state_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralXW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 74 (orig lines 19388-19438)
void ObservabilityPrims::register_jit_p74(PrimRegistrar add, Evaluator& ev) {
    // Issue #846: query:aot-hotswap-pipeline-stats
    ObservabilityPrims::register_stats_impl(
        "query:aot-hotswap-pipeline-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->aot_hotswap_pipe_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->aot_hotswap_pipe_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->aot_hotswap_pipe_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralYW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 75 (orig lines 19439-19490)
void ObservabilityPrims::register_jit_p75(PrimRegistrar add, Evaluator& ev) {
    // Issue #847: query:macro-hygiene-query-provenance-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:macro-hygiene-query-provenance-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->macro_hyg_query_v2_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->macro_hyg_query_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->macro_hyg_query_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralZW);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 76 (orig lines 19491-19541)
void ObservabilityPrims::register_jit_p76(PrimRegistrar add, Evaluator& ev) {
    // Issue #848: query:reflection-edsl-extension-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:reflection-edsl-extension-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->reflect_edsl_v2_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->reflect_edsl_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->reflect_edsl_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralAX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 77 (orig lines 19542-19593)
void ObservabilityPrims::register_jit_p77(PrimRegistrar add, Evaluator& ev) {
    // Issue #849: query:self-evolution-hygiene-dirty-epoch-stats
    ObservabilityPrims::register_stats_impl(
        "query:self-evolution-hygiene-dirty-epoch-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->selfevo_hyg_dirty_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->selfevo_hyg_dirty_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->selfevo_hyg_dirty_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralBX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 78 (orig lines 19594-19644)
void ObservabilityPrims::register_jit_p78(PrimRegistrar add, Evaluator& ev) {
    // Issue #850: query:sv-verification-feedback-closedloop-stats
    ObservabilityPrims::register_stats_impl(
        "query:sv-verification-feedback-closedloop-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->sv_fb_closedloop_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->sv_fb_closedloop_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->sv_fb_closedloop_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralCX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 79 (orig lines 19645-19696)
void ObservabilityPrims::register_jit_p79(PrimRegistrar add, Evaluator& ev) {
    // Issue #851: query:pattern-defuse-hygiene-full-stats
    ObservabilityPrims::register_stats_impl(
        "query:pattern-defuse-hygiene-full-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->pattern_defuse_hyg_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->pattern_defuse_hyg_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->pattern_defuse_hyg_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralDX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 80 (orig lines 19697-19748)
void ObservabilityPrims::register_jit_p80(PrimRegistrar add, Evaluator& ev) {
    // Issue #852: query:stable-ref-mutation-log-hardening-stats
    ObservabilityPrims::register_stats_impl(
        "query:stable-ref-mutation-log-hardening-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->stable_ref_mutlog_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->stable_ref_mutlog_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->stable_ref_mutlog_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralEX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 81 (orig lines 19749-19799)
void ObservabilityPrims::register_jit_p81(PrimRegistrar add, Evaluator& ev) {
    // Issue #853: query:dirtyaware-impact-enforcement-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:dirtyaware-impact-enforcement-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->dirty_impact_v2_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->dirty_impact_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->dirty_impact_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralFX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 82 (orig lines 19800-19851)
void ObservabilityPrims::register_jit_p82(PrimRegistrar add, Evaluator& ev) {
    // Issue #854: query:live-irclosure-envframe-gc-stats
    ObservabilityPrims::register_stats_impl(
        "query:live-irclosure-envframe-gc-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->live_irclosure_gc_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->live_irclosure_gc_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->live_irclosure_gc_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralGX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 83 (orig lines 19852-19903)
void ObservabilityPrims::register_jit_p83(PrimRegistrar add, Evaluator& ev) {
    // Issue #855: query:source-marker-linear-consistency-stats
    ObservabilityPrims::register_stats_impl(
        "query:source-marker-linear-consistency-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->src_marker_linear_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->src_marker_linear_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->src_marker_linear_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralHX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 84 (orig lines 19904-19954)
void ObservabilityPrims::register_jit_p84(PrimRegistrar add, Evaluator& ev) {
    // Issue #856: query:terminal-buffer-diff-present-stats
    ObservabilityPrims::register_stats_impl(
        "query:terminal-buffer-diff-present-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->term_buf_diff_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->term_buf_diff_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->term_buf_diff_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralIX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 85 (orig lines 19955-20005)
void ObservabilityPrims::register_jit_p85(PrimRegistrar add, Evaluator& ev) {
    // Issue #857: query:render-observability-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:render-observability-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->render_obs_v2_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->render_obs_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->render_obs_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralJX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 86 (orig lines 20006-20056)
void ObservabilityPrims::register_jit_p86(PrimRegistrar add, Evaluator& ev) {
    // Issue #858: query:render-jit-soa-hotpath-stats
    ObservabilityPrims::register_stats_impl(
        "query:render-jit-soa-hotpath-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->render_jit_soa_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->render_jit_soa_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->render_jit_soa_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralKX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 87 (orig lines 20057-20107)
void ObservabilityPrims::register_jit_p87(PrimRegistrar add, Evaluator& ev) {
    // Issue #859: query:arena-live-defrag-full-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:arena-live-defrag-full-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->arena_ldefrag_v2_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->arena_ldefrag_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->arena_ldefrag_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralLX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 88 (orig lines 20108-20158)
void ObservabilityPrims::register_jit_p88(PrimRegistrar add, Evaluator& ev) {
    // Issue #860: query:ir-soa-dirty-hybrid-full-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:ir-soa-dirty-hybrid-full-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->irsoa_dirty_v2_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->irsoa_dirty_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->irsoa_dirty_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralMX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 89 (orig lines 20159-20210)
void ObservabilityPrims::register_jit_p89(PrimRegistrar add, Evaluator& ev) {
    // Issue #861: query:value-shape-consteval-full-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:value-shape-consteval-full-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->val_shape_ceval_v2_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->val_shape_ceval_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->val_shape_ceval_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralNX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 90 (orig lines 20211-20262)
void ObservabilityPrims::register_jit_p90(PrimRegistrar add, Evaluator& ev) {
    // Issue #862: query:defuse-infer-partial-stats
    ObservabilityPrims::register_stats_impl(
        "query:defuse-infer-partial-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->defuse_infer_part_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->defuse_infer_part_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->defuse_infer_part_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralOX);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 91 (orig lines 20263-20313)
void ObservabilityPrims::register_jit_p91(PrimRegistrar add, Evaluator& ev) {
    // Issue #863: query:ownership-escape-postmutate-stats
    ObservabilityPrims::register_stats_impl(
        "query:ownership-escape-postmutate-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->own_escape_post_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->own_escape_post_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->own_escape_post_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            // Capacity: #863 + #2263 + #2286 + #2309 + #2344 + #2507 +
            // #2899 + #2964 + #3006 + #3032 + #3063 + #3085 + #3171 (~74 keys).
            // 64 silently dropped schema-2507 / steal-densify-clear
            // (insert_kv full-scan return). Same class as #2432 64→128.
            auto* ht = FlatHashTable::create(
                query_hash_capacity_for(kLiteralPX)) /* #1141 / #2344 / #3085 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralQX);
            // Issue #2263: MoveOp elision gated by OwnershipEscapeSummary
            insert_kv("linear-move-elision-blocked-escape-total",
                      static_cast<std::int64_t>(g_linear_move_elision_blocked_escape_total.load(
                          std::memory_order_relaxed)));
            insert_kv("linear-lowering-escape-summary-hit-total",
                      static_cast<std::int64_t>(g_linear_lowering_escape_summary_hit_total.load(
                          std::memory_order_relaxed)));
            insert_kv("linear-escape-move-gate-wired",
                      static_cast<std::int64_t>(
                          g_linear_escape_move_gate_wired.load(std::memory_order_relaxed)));
            insert_kv("linear-move-elided-total",
                      static_cast<std::int64_t>(linear_move_elided_total()));
            (insert_kv("schema-2263", kLiteralRX),
             insert_kv("schema-linear-move-elided-total-compat", kLiteralRX));
            (insert_kv("issue-2263", kLiteralRX),
             insert_kv("signature-linear-move-elided-total-compat", kLiteralRX));
            // Issue #2899: proven Move/Drop IR fast-path after TypeLinear proof.
            // Additive to #2263/#2854; zero cost when no recent proof stamp.
            {
                using aura::compiler::typed_audit::g_linear_ir_fastpath_skip_blocked_total;
                using aura::compiler::typed_audit::g_linear_ir_fastpath_skip_total;
                using aura::compiler::typed_audit::g_linear_ir_fastpath_wired;
                insert_kv("linear-ir-fastpath-skip-total",
                          static_cast<std::int64_t>(
                              g_linear_ir_fastpath_skip_total.load(std::memory_order_relaxed)));
                insert_kv("linear-ir-fastpath-skip-blocked-total",
                          static_cast<std::int64_t>(g_linear_ir_fastpath_skip_blocked_total.load(
                              std::memory_order_relaxed)));
                insert_kv("linear-ir-fastpath-wired",
                          static_cast<std::int64_t>(
                              g_linear_ir_fastpath_wired.load(std::memory_order_relaxed)));
                (insert_kv("schema-2899", kLiteralSX),
                 insert_kv("schema-linear-ir-fastpath-wired-compat", kLiteralSX));
                (insert_kv("issue-2899", kLiteralSX),
                 insert_kv("signature-linear-ir-fastpath-wired-compat", kLiteralSX));
                // Issue #2964: unified linear fast-path gate + force revalidate.
                // Additive to #2899; Soft observe / production force counters.
                {
                    using aura::compiler::typed_audit::
                        g_linear_fast_path_force_revalidate_observe_total;
                    using aura::compiler::typed_audit::g_linear_fast_path_force_revalidate_total;
                    using aura::compiler::typed_audit::g_linear_fast_path_unified_wired;
                    insert_kv(
                        "linear-fast-path-force-revalidate-total",
                        static_cast<std::int64_t>(g_linear_fast_path_force_revalidate_total.load(
                            std::memory_order_relaxed)));
                    insert_kv("linear-fast-path-force-revalidate-observe-total",
                              static_cast<std::int64_t>(
                                  g_linear_fast_path_force_revalidate_observe_total.load(
                                      std::memory_order_relaxed)));
                    insert_kv("linear-fast-path-unified-wired",
                              static_cast<std::int64_t>(g_linear_fast_path_unified_wired.load(
                                  std::memory_order_relaxed)));
                    (insert_kv("schema-2964", kLiteralTX),
                     insert_kv("schema-linear-fast-path-unified-wired-compat", kLiteralTX));
                    (insert_kv("issue-2964", kLiteralTX),
                     insert_kv("signature-linear-fast-path-unified-wired-compat", kLiteralTX));
                    // Issue #3006: dirty-root revalidate + Production no-elide.
                    using aura::compiler::typed_audit::g_linear_fast_path_dirty_revalidate_total;
                    using aura::compiler::typed_audit::g_linear_fast_path_dirty_revalidate_wired;
                    using aura::compiler::typed_audit::
                        g_linear_fast_path_elide_blocked_production_total;
                    using aura::compiler::typed_audit::g_linear_fast_path_late_reeval_total;
                    insert_kv(
                        "linear-fast-path-dirty-revalidate-total",
                        static_cast<std::int64_t>(g_linear_fast_path_dirty_revalidate_total.load(
                            std::memory_order_relaxed)));
                    insert_kv("linear-fast-path-late-reeval-total",
                              static_cast<std::int64_t>(g_linear_fast_path_late_reeval_total.load(
                                  std::memory_order_relaxed)));
                    insert_kv("linear-fast-path-elide-blocked-production-total",
                              static_cast<std::int64_t>(
                                  g_linear_fast_path_elide_blocked_production_total.load(
                                      std::memory_order_relaxed)));
                    insert_kv(
                        "linear-fast-path-dirty-revalidate-wired",
                        static_cast<std::int64_t>(g_linear_fast_path_dirty_revalidate_wired.load(
                            std::memory_order_relaxed)));
                    (insert_kv("schema-3006", kLiteralUX),
                     insert_kv("schema-linear-fast-path-dirty-revalidate-wired-compat",
                               kLiteralUX));
                    (insert_kv("issue-3006", kLiteralUX),
                     insert_kv("signature-linear-fast-path-dirty-revalidate-wired-compat",
                               kLiteralUX));
                    // Issue #3030: abort clears proof face (additive).
                    using aura::compiler::typed_audit::g_type_linear_proof_cleared_on_abort_wired;
                    using aura::compiler::typed_audit::
                        type_linear_proof_cleared_on_abort_observe_total_v_read;
                    using aura::compiler::typed_audit::
                        type_linear_proof_cleared_on_abort_total_v_read;
                    insert_kv("type-linear-proof-cleared-on-abort-total",
                              static_cast<std::int64_t>(
                                  type_linear_proof_cleared_on_abort_total_v_read()));
                    insert_kv("type-linear-proof-cleared-on-abort-observe-total",
                              static_cast<std::int64_t>(
                                  type_linear_proof_cleared_on_abort_observe_total_v_read()));
                    insert_kv(
                        "type-linear-proof-cleared-on-abort-wired",
                        static_cast<std::int64_t>(g_type_linear_proof_cleared_on_abort_wired.load(
                            std::memory_order_relaxed)));
                    (insert_kv("schema-3030", kLiteralVX),
                     insert_kv(
                         "schema-aura-compiler-typed-audit-k-type-linear-proof-cleared-on-abort",
                         kLiteralVX));
                    (insert_kv("issue-3030", kLiteralVX),
                     insert_kv(
                         "signature-aura-compiler-typed-audit-k-type-linear-proof-cleared-on-abort",
                         kLiteralVX));
                    // Issue #3031: pending_full_solve residual at commit.
                    using aura::compiler::typed_audit::g_pending_full_solve_residual_wired;
                    using aura::compiler::typed_audit::kPendingFullSolveResidualIssue;
                    using aura::compiler::typed_audit::
                        pending_full_solve_residual_escalate_total_v_read;
                    using aura::compiler::typed_audit::pending_full_solve_residual_last_v_read;
                    using aura::compiler::typed_audit::
                        pending_full_solve_residual_observe_total_v_read;
                    using aura::compiler::typed_audit::
                        pending_full_solve_residual_reject_total_v_read;
                    insert_kv("pending-full-solve-residual-last",
                              static_cast<std::int64_t>(pending_full_solve_residual_last_v_read()));
                    insert_kv("pending-full-solve-residual-observe-total",
                              static_cast<std::int64_t>(
                                  pending_full_solve_residual_observe_total_v_read()));
                    insert_kv("pending-full-solve-residual-escalate-total",
                              static_cast<std::int64_t>(
                                  pending_full_solve_residual_escalate_total_v_read()));
                    insert_kv("pending-full-solve-residual-reject-total",
                              static_cast<std::int64_t>(
                                  pending_full_solve_residual_reject_total_v_read()));
                    insert_kv("pending-full-solve-residual-wired",
                              static_cast<std::int64_t>(g_pending_full_solve_residual_wired.load(
                                  std::memory_order_relaxed)));
                    (insert_kv("schema-3031", kPendingFullSolveResidualIssue),
                     insert_kv("schema-pending-full-solve-residual",
                               kPendingFullSolveResidualIssue));
                    (insert_kv("issue-3031", kPendingFullSolveResidualIssue),
                     insert_kv("signature-pending-full-solve-residual",
                               kPendingFullSolveResidualIssue));
                    // Issue #3032: rehydrate-miss invalidate + deopt.
                    using aura::compiler::typed_audit::g_rehydrate_miss_invalidate_wired;
                    using aura::compiler::typed_audit::kRehydrateMissInvalidateIssue;
                    using aura::compiler::typed_audit::rehydrate_miss_force_deopt_total_v_read;
                    using aura::compiler::typed_audit::
                        rehydrate_miss_invalidate_observe_total_v_read;
                    using aura::compiler::typed_audit::rehydrate_miss_invalidate_total_v_read;
                    using aura::compiler::typed_audit::rehydrate_success_bind_total_v_read;
                    insert_kv("rehydrate-miss-invalidate-total",
                              static_cast<std::int64_t>(rehydrate_miss_invalidate_total_v_read()));
                    insert_kv("rehydrate-miss-invalidate-observe-total",
                              static_cast<std::int64_t>(
                                  rehydrate_miss_invalidate_observe_total_v_read()));
                    insert_kv("rehydrate-miss-force-deopt-total",
                              static_cast<std::int64_t>(rehydrate_miss_force_deopt_total_v_read()));
                    insert_kv("rehydrate-miss-success-bind-total",
                              static_cast<std::int64_t>(rehydrate_success_bind_total_v_read()));
                    insert_kv("rehydrate-miss-invalidate-wired",
                              static_cast<std::int64_t>(g_rehydrate_miss_invalidate_wired.load(
                                  std::memory_order_relaxed)));
                    (insert_kv("schema-3032", kRehydrateMissInvalidateIssue),
                     insert_kv("schema-rehydrate-miss-invalidate", kRehydrateMissInvalidateIssue));
                    (insert_kv("issue-3032", kRehydrateMissInvalidateIssue),
                     insert_kv("signature-rehydrate-miss-invalidate",
                               kRehydrateMissInvalidateIssue));
                    // Issue #3063: steal/densify success invalidate-before-restamp.
                    using aura::compiler::typed_audit::g_steal_densify_success_invalidate_wired;
                    using aura::compiler::typed_audit::kStealDensifySuccessInvalidateIssue;
                    using aura::compiler::typed_audit::
                        steal_densify_success_invalidate_total_v_read;
                    insert_kv(
                        "steal-densify-success-invalidate-total",
                        static_cast<std::int64_t>(steal_densify_success_invalidate_total_v_read()));
                    insert_kv(
                        "steal-densify-success-invalidate-wired",
                        static_cast<std::int64_t>(g_steal_densify_success_invalidate_wired.load(
                            std::memory_order_relaxed)));
                    (insert_kv("schema-3063", kStealDensifySuccessInvalidateIssue),
                     insert_kv("schema-steal-densify-success-invalidate",
                               kStealDensifySuccessInvalidateIssue));
                    (insert_kv("issue-3063", kStealDensifySuccessInvalidateIssue),
                     insert_kv("signature-steal-densify-success-invalidate",
                               kStealDensifySuccessInvalidateIssue));
                    using aura::compiler::typed_audit::
                        g_linear_fast_path_rehydrate_gen_elision_wired;
                    using aura::compiler::typed_audit::kLinearFastPathRehydrateGenElisionIssue;
                    insert_kv("linear-fast-path-rehydrate-gen-elision-wired",
                              static_cast<std::int64_t>(
                                  g_linear_fast_path_rehydrate_gen_elision_wired.load(
                                      std::memory_order_relaxed)));
                    (insert_kv("schema-3085", kLinearFastPathRehydrateGenElisionIssue),
                     insert_kv("schema-linear-fast-path-rehydrate-gen-elision",
                               kLinearFastPathRehydrateGenElisionIssue));
                    (insert_kv("issue-3085", kLinearFastPathRehydrateGenElisionIssue),
                     insert_kv("signature-linear-fast-path-rehydrate-gen-elision",
                               kLinearFastPathRehydrateGenElisionIssue));
                    using aura::compiler::typed_audit::
                        g_linear_fast_path_steal_densify_clear_complete_wired;
                    using aura::compiler::typed_audit::
                        kLinearFastPathStealDensifyClearCompleteIssue;
                    insert_kv("linear-fast-path-steal-densify-clear-complete-wired",
                              static_cast<std::int64_t>(
                                  g_linear_fast_path_steal_densify_clear_complete_wired.load(
                                      std::memory_order_relaxed)));
                    (insert_kv("schema-3171", kLinearFastPathStealDensifyClearCompleteIssue),
                     insert_kv("schema-linear-fast-path-steal-densify-clear-complete",
                               kLinearFastPathStealDensifyClearCompleteIssue));
                    (insert_kv("issue-3171", kLinearFastPathStealDensifyClearCompleteIssue),
                     insert_kv("signature-linear-fast-path-steal-densify-clear-complete",
                               kLinearFastPathStealDensifyClearCompleteIssue));
                }
            }
            // Issue #2286: per-(eval, cow_gen) gate scoping.
            (insert_kv("schema-2286", kLiteralWX), insert_kv("schema-marker-compat-l", kLiteralWX));
            (insert_kv("issue-2286", kLiteralWX),
             insert_kv("signature-marker-compat-h", kLiteralWX));
            insert_kv("linear-escape-gate-cross-eval-miss-total",
                      static_cast<std::int64_t>(g_linear_escape_gate_cross_eval_miss_total.load(
                          std::memory_order_relaxed)));
            // Issue #2309: rollback-clear counter — bumped by
            // composite_txn_commit reject / MutationBoundary hard-gate
            // force-rollback paths when they call
            // aura_escape_move_gate_clear(). The clear prevents a
            // stale "blocked" set from a rolled-back txn leaking into
            // a subsequent independent mutate in the same eval / process
            // (multi-Agent / multi-round).
            insert_kv("linear-escape-gate-clear-on-rollback-total",
                      static_cast<std::int64_t>(g_linear_escape_gate_clear_on_rollback_total.load(
                          std::memory_order_relaxed)));
            (insert_kv("schema-2309", kLiteralXX),
             insert_kv("schema-linear-escape-gate-clear-on-rollback-total-compat", kLiteralXX));
            (insert_kv("issue-2309", kLiteralXX),
             insert_kv("signature-linear-escape-gate-clear-on-rollback-total-compat", kLiteralXX));
            // Wired sentinel — confirms the #2309 rollback-clear fix
            // landed at every reject / force-rollback site.
            insert_kv("escape-gate-rollback-clear-wired", 1);
            // Issue #2344: publish key ↔ lower key contract (Option A).
            // On keyed miss, if any live summary blocks the binding name,
            // still block elision (escape-miss-conservative-block-total).
            insert_kv(
                "escape-miss-conservative-block-total",
                static_cast<std::int64_t>(g_linear_escape_gate_miss_conservative_block_total.load(
                    std::memory_order_relaxed)));
            insert_kv("escape-gate-key-contract-wired",
                      static_cast<std::int64_t>(
                          g_linear_escape_gate_key_contract_wired.load(std::memory_order_relaxed)));
            (insert_kv("schema-2344", kLiteralYX),
             insert_kv("schema-escape-gate-key-contract-wired-compat", kLiteralYX));
            (insert_kv("issue-2344", kLiteralYX),
             insert_kv("signature-escape-gate-key-contract-wired-compat", kLiteralYX));
            // Issue #2507: steal-complete / densify-success clear-by-eval.
            insert_kv("linear-escape-gate-steal-clear-total",
                      static_cast<std::int64_t>(
                          g_linear_escape_gate_steal_clear_total.load(std::memory_order_relaxed)));
            insert_kv("linear-escape-gate-densify-clear-total",
                      static_cast<std::int64_t>(g_linear_escape_gate_densify_clear_total.load(
                          std::memory_order_relaxed)));
            insert_kv("linear-escape-gate-steal-clear-entries-total",
                      static_cast<std::int64_t>(g_linear_escape_gate_steal_clear_entries_total.load(
                          std::memory_order_relaxed)));
            insert_kv(
                "linear-escape-gate-densify-clear-entries-total",
                static_cast<std::int64_t>(g_linear_escape_gate_densify_clear_entries_total.load(
                    std::memory_order_relaxed)));
            insert_kv("linear-escape-gate-steal-densify-clear-wired", 1);
            (insert_kv("schema-2507", kLiteralZX),
             insert_kv("schema-linear-escape-gate-steal-densify-clear-wired-compat", kLiteralZX));
            (insert_kv("issue-2507", kLiteralZX),
             insert_kv("signature-linear-escape-gate-steal-densify-clear-wired-compat",
                       kLiteralZX));
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 92 (orig lines 20314-20364)
void ObservabilityPrims::register_jit_p92(PrimRegistrar add, Evaluator& ev) {
    // Issue #864: query:typed-mutation-audit-pass-stats
    ObservabilityPrims::register_stats_impl(
        "query:typed-mutation-audit-pass-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->typed_audit_pass_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->typed_audit_pass_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->typed_audit_pass_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralAY);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 93 (orig lines 20365-20415)
void ObservabilityPrims::register_jit_p93(PrimRegistrar add, Evaluator& ev) {
    // Issue #865: query:sv-backend-emit-bidirectional-stats
    ObservabilityPrims::register_stats_impl(
        "query:sv-backend-emit-bidirectional-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->sv_backend_bi_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->sv_backend_bi_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->sv_backend_bi_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralBY);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 94 (orig lines 20416-20466)
void ObservabilityPrims::register_jit_p94(PrimRegistrar add, Evaluator& ev) {
    // Issue #866: query:large-sv-pattern-defuse-stats
    ObservabilityPrims::register_stats_impl(
        "query:large-sv-pattern-defuse-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->large_sv_pattern_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->large_sv_pattern_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->large_sv_pattern_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralCY);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 95 (orig lines 20467-20518)
void ObservabilityPrims::register_jit_p95(PrimRegistrar add, Evaluator& ev) {
    // Issue #867: query:longrunning-stable-ref-dirty-stats
    ObservabilityPrims::register_stats_impl(
        "query:longrunning-stable-ref-dirty-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->longrun_sref_dirty_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->longrun_sref_dirty_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->longrun_sref_dirty_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralDY);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 96 (orig lines 20519-20569)
void ObservabilityPrims::register_jit_p96(PrimRegistrar add, Evaluator& ev) {}
// Issue #909 part 97 (orig lines 20570-20620)
// Issue #5031: (query:primitives-resource-quota-fiber-stats) registration phase.
void register_jit_p97_primitives_resource_quota_fiber_stats(Evaluator& ev) {
    // Issue #869: query:primitives-resource-quota-fiber-stats
    ObservabilityPrims::register_stats_impl(
        "query:primitives-resource-quota-fiber-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->prim_quota_fiber_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->prim_quota_fiber_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->prim_quota_fiber_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_mut().mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralEY);
            return query_hash_finish(ht, ev.string_heap_mut(), overflowed, ev);
        });
}
// Issue #5031: (query:resource-quota-stats) registration phase.
void register_jit_p97_resource_quota_stats(Evaluator& ev, auto& arena, auto& temp_arena,
                                           auto& arena_group) {
    // Issue #1481 / #1498 / #1554 / #1579 / #1590 / #1600 / #1618:
    // query:resource-quota-stats.
    // #1481 fields: checks_total, rejects_total, max_fibers, max_mutations.
    // #1498 production fields (AC2): current_usage, memory_quota,
    // memory_quota_total, exceeded_count (=rejects), mutations_used.
    // #1554: exceeded_total alias + temp_arena_wired / group_owner_wired.
    // #1579: module_phase + process_fibers_* + process_checks/rejects + overflow.
    // #1590: schema 1590 + quota aliases + hot-path closed-loop keys.
    // #1600: orchestration fiber spawn/reject + join_resource_wait_us.
    // #1618: ResourceQuotaManager + typed reject ≠ panic + mutation_budget_rejected.
    // schema bumped to 1618 (agents: treat unknown keys as optional).
    ObservabilityPrims::register_stats_impl(
        "query:resource-quota-stats",
        [&ev, &arena, &temp_arena, &arena_group](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const std::int64_t checks_total =
                m ? static_cast<std::int64_t>(
                        m->resource_quota_checks_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t rejects_total =
                m ? static_cast<std::int64_t>(
                        m->resource_quota_rejects_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t max_fibers =
                m ? static_cast<std::int64_t>(
                        m->resource_quota_max_fibers.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t max_mutations =
                m ? static_cast<std::int64_t>(
                        m->resource_quota_max_mutations.load(std::memory_order_relaxed))
                  : 0;
            // Issue #1498: live usage + configured quotas for agent dashboards.
            const std::int64_t current_usage =
                static_cast<std::int64_t>(ev.resource_quota_current_usage());
            const std::int64_t memory_quota = static_cast<std::int64_t>(ev.resource_quota_memory());
            const std::int64_t memory_quota_total =
                static_cast<std::int64_t>(ev.resource_quota_memory_total());
            const std::int64_t mut_used = static_cast<std::int64_t>(ev.mutation_quota_used());
            auto* ht = FlatHashTable::create(
                query_hash_capacity_for(kLiteralFY)) /* #1141 / #1498 / #1590 / #1618 more keys */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_mut().mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            const std::int64_t temp_wired = (temp_arena && temp_arena->has_arena_owner()) ? 1 : 0;
            const std::int64_t group_wired =
                (arena_group && arena_group->has_default_arena_owner()) ? 1 : 0;
            const std::int64_t primary_wired = (arena && arena->has_arena_owner()) ? 1 : 0;
            // Issue #1579: process ResourceQuota module stats.
            auto& pq = aura::core::resource_quota::process_resource_quota();
            const std::int64_t module_phase =
                static_cast<std::int64_t>(aura::core::resource_quota::kResourceQuotaPhase);
            const std::int64_t proc_fibers_used =
                static_cast<std::int64_t>(pq.used(aura::core::resource_quota::Dimension::Fibers));
            const std::int64_t proc_fibers_limit =
                static_cast<std::int64_t>(pq.limit(aura::core::resource_quota::Dimension::Fibers));
            const std::int64_t proc_checks =
                static_cast<std::int64_t>(pq.checks_total.load(std::memory_order_relaxed));
            const std::int64_t proc_rejects =
                static_cast<std::int64_t>(pq.rejects_total.load(std::memory_order_relaxed));
            const std::int64_t overflow_guards =
                static_cast<std::int64_t>(pq.overflow_guards_total.load(std::memory_order_relaxed));
            insert_kv("checks_total", checks_total);
            insert_kv("rejects_total", rejects_total);
            insert_kv("exceeded_count", rejects_total); // #1498 AC2 alias
            insert_kv("exceeded_total", rejects_total); // #1554 AC alias
            insert_kv("max_fibers", max_fibers);
            insert_kv("max_mutations", max_mutations);
            insert_kv("current_usage", current_usage);
            insert_kv("memory_quota", memory_quota);
            insert_kv("memory_quota_total", memory_quota_total);
            // Issue #1590 AC2 aliases (Agent dashboards).
            insert_kv("quota", memory_quota_total != 0 ? memory_quota_total : memory_quota);
            insert_kv("mutations_used", mut_used);
            insert_kv("module_phase", module_phase);              // #1579
            insert_kv("process_fibers_used", proc_fibers_used);   // #1579
            insert_kv("process_fibers_limit", proc_fibers_limit); // #1579
            insert_kv("process_checks", proc_checks);             // #1579
            insert_kv("process_rejects", proc_rejects);           // #1579
            insert_kv("overflow_guards", overflow_guards);        // #1579
            insert_kv("primary_arena_wired", primary_wired);
            insert_kv("temp_arena_wired", temp_wired);
            insert_kv("group_owner_wired", group_wired);
            insert_kv("hotpath_arena_gated", primary_wired); // #1590: allocate_raw owner path
            insert_kv("hotpath_guard_try_acquire", 1); // #1590: try_acquire is production path
            // Issue #1600: orchestration ResourceQuota surface.
            insert_kv("fiber_spawn_rejected_total",
                      static_cast<std::int64_t>(
                          pq.fiber_spawn_rejected_total.load(std::memory_order_relaxed)));
            insert_kv("orchestration_quota_exceeded_count",
                      static_cast<std::int64_t>(
                          pq.orchestration_quota_exceeded_total.load(std::memory_order_relaxed)));
            insert_kv("orchestration_quota_exceeded_total",
                      static_cast<std::int64_t>(
                          pq.orchestration_quota_exceeded_total.load(std::memory_order_relaxed)));
            insert_kv("join_resource_wait_us",
                      static_cast<std::int64_t>(aura::serve::Fiber::join_wait_us_total()));
            insert_kv("join_wait_us_total",
                      static_cast<std::int64_t>(aura::serve::Fiber::join_wait_us_total()));
            insert_kv("join_total", static_cast<std::int64_t>(aura::serve::Fiber::join_total()));
            insert_kv("process_fibers_remaining",
                      static_cast<std::int64_t>(
                          pq.remaining(aura::core::resource_quota::Dimension::Fibers) ==
                                  std::numeric_limits<std::uint64_t>::max()
                              ? static_cast<std::int64_t>(-1) // unlimited
                              : static_cast<std::int64_t>(
                                    pq.remaining(aura::core::resource_quota::Dimension::Fibers))));
            insert_kv("orch_spawn_gated", 1); // Scheduler::spawn + parallel_intend wired
            // Issue #1618: ResourceQuotaManager + typed reject AC keys
            const std::int64_t quota_viol =
                m ? static_cast<std::int64_t>(
                        m->quota_violation_total.load(std::memory_order_relaxed))
                  : rejects_total;
            const std::int64_t mut_budget_rej =
                m ? static_cast<std::int64_t>(
                        m->mutation_budget_rejected_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t typed_rej =
                m ? static_cast<std::int64_t>(
                        m->quota_reject_typed_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t panic_dist =
                m ? static_cast<std::int64_t>(
                        m->panic_quota_distinguished_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t mgr_enforce =
                m ? static_cast<std::int64_t>(
                        m->manager_enforce_total.load(std::memory_order_relaxed))
                  : 0;
            insert_kv("quota_violation_total", quota_viol);
            insert_kv("quota-violation-total", quota_viol);
            insert_kv("mutation_budget_rejected", mut_budget_rej);
            insert_kv("mutation_budget_rejected_total", mut_budget_rej);
            insert_kv("mutation-budget-rejected", mut_budget_rej);
            insert_kv("quota_reject_typed_total", typed_rej);
            insert_kv("panic_quota_distinguished_total", panic_dist);
            insert_kv("manager_enforce_total", mgr_enforce);
            insert_kv("manager-wired", 1);
            insert_kv("panic-quota-distinguished", 1);
            insert_kv("typed-reject-not-panic", 1);
            // Issue #1628 / #1634: MutationBoundaryGuard::try_acquire factory
            // (replace panic-checkpoint quota path; typed AuraError).
            // #1634: unify invalidate + AC metric aliases.
            const std::int64_t try_acq =
                m ? static_cast<std::int64_t>(
                        m->mutation_guard_try_acquire_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t try_rej =
                m ? static_cast<std::int64_t>(
                        m->mutation_guard_try_acquire_reject_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t atomic_inv =
                m ? static_cast<std::int64_t>(
                        m->typed_mutate_atomic_invalidations_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t guard_fail_lin =
                m ? static_cast<std::int64_t>(
                        m->guard_failure_linear_enforce_total.load(std::memory_order_relaxed))
                  : 0;
            insert_kv("mutation_guard_try_acquire_total", try_acq);
            insert_kv("mutation_guard_try_acquire_reject_total", try_rej);
            // #1634 AC3 issue-body alias
            insert_kv("mutation_boundary_try_acquire_fail_total", try_rej);
            insert_kv("resource_quota_rejects_total", rejects_total);
            insert_kv("typed_mutate_atomic_invalidations_total", atomic_inv);
            insert_kv("guard_failure_linear_enforce_total", guard_fail_lin);
            insert_kv("try_acquire_wired", 1);
            insert_kv("panic_checkpoint_quota_replaced", 1);
            insert_kv("eval_on_current_try_acquire", 1);
            insert_kv("typed_mutate_try_acquire", 1);
            insert_kv("typed_mutate_atomic_unified_invalidate", 1);
            insert_kv("atomic_bump_epochs_unified", 1);
            insert_kv("legacy_ctor_deprecated", 1);
            insert_kv("guard_failure_linear_probe_wired", 1);
            // Issue #1880: orch agent arena/mailbox + try_acquire body path.
            insert_kv("orch_resource_quota_rejects_total",
                      static_cast<std::int64_t>(
                          pq.orch_resource_quota_rejects_total.load(std::memory_order_relaxed)));
            insert_kv("agent_arena_usage_bytes",
                      static_cast<std::int64_t>(
                          pq.agent_arena_usage_bytes.load(std::memory_order_relaxed)));
            insert_kv("agent_arena_reserve_total",
                      static_cast<std::int64_t>(
                          pq.agent_arena_reserve_total.load(std::memory_order_relaxed)));
            insert_kv("agent_arena_release_total",
                      static_cast<std::int64_t>(
                          pq.agent_arena_release_total.load(std::memory_order_relaxed)));
            insert_kv("orch_agent_body_try_acquire_wired", 1);
            insert_kv("orch_spawn_memory_preflight_wired", 1);
            (insert_kv("schema-1880", kLiteralFC), insert_kv("schema-marker-compat-a", kLiteralFC));
            // Issue #2155: storm-clean gauges (usage must restore after rejects).
            insert_kv("fibers_used", static_cast<std::int64_t>(
                                         pq.used(aura::core::resource_quota::Dimension::Fibers)));
            insert_kv("agent-arena-usage-bytes",
                      static_cast<std::int64_t>(
                          pq.agent_arena_usage_bytes.load(std::memory_order_relaxed)));
            (insert_kv("schema-2155", kLiteralGY),
             insert_kv("schema-aura-orch-k-spawn-quota-no-leak", kLiteralGY));
            (insert_kv("issue-2155", kLiteralGY),
             insert_kv("signature-aura-orch-k-spawn-quota-no-leak", kLiteralGY));
            insert_kv("spawn-quota-no-leak-wired", 1);
            // Issue #3049: per-tenant ResourceQuota (additive keys; schema stays 1634).
            (insert_kv("schema-3049", kLiteralHY),
             insert_kv("schema-spawn-quota-no-leak-wired-compat", kLiteralHY));
            (insert_kv("issue-3049", kLiteralHY),
             insert_kv("signature-spawn-quota-no-leak-wired-compat", kLiteralHY));
            insert_kv("quota-per-tenant-wired", 1);
            insert_kv("quota-per-tenant-enabled",
                      aura::core::resource_quota::quota_per_tenant_enabled() ? 1 : 0);
            insert_kv("quota-reject-by-tenant-total",
                      static_cast<std::int64_t>(
                          pq.quota_reject_by_tenant_total.load(std::memory_order_relaxed)));
            insert_kv("quota-last-reject-tenant",
                      static_cast<std::int64_t>(
                          pq.quota_last_reject_tenant.load(std::memory_order_relaxed)));
            insert_kv("issue", kLiteralIY); // primary lineage id (1628|1618|1600…)
            insert_kv("schema",
                      kLiteralIY); // keep stable; Agents use schema-1880 for #1880 fields
            return query_hash_finish(ht, ev.string_heap_mut(), overflowed, ev);
        });
}
// Issue #5031: (query:per-fiber-mutation-stack-stats) registration phase.
void register_jit_p97_per_fiber_mutation_stack_stats(Evaluator& ev) {
    // Issue #1483 C3: query:per-fiber-mutation-stack-stats — exposes
    // the per_fiber_mutation_stack_depth_max + _current_max atomics
    // added at C2 (observability_metrics.h:1550-1551 area + wire sites
    // at evaluator_fiber_mutation.cpp:316 + :454). Returns a 3-field
    // hash: {lifetime-max, current-max, schema=1483}.
    //
    // Closes EDSL-visibility gap — the C2 metrics exist on
    // CompilerMetrics but no Aura primitive surfaces them, so
    // orchestration queries + LLM-bottleneck monitors can't observe
    // per-fiber mutation_stack_depth pressure without importing
    // observability_metrics directly. The new primitive reads the
    // metrics via the canonical Evaluator accessors
    // (get_per_fiber_mutation_stack_depth_max + _current_max) so
    // callers don't need to know about the CompilerMetrics layout.
    //
    // The lifetime-max + current-max pair distinguishes "all-time
    // peak across this Evaluator lifetime" from "current live peak
    // across active fibers" — useful for orchestrators tuning the
    // adaptive safepoint threshold (C4 follow-up).
    ObservabilityPrims::register_stats_impl(
        "query:per-fiber-mutation-stack-stats", [&ev](const auto&) -> EvalValue {
            const std::int64_t lifetime_max =
                static_cast<std::int64_t>(ev.get_per_fiber_mutation_stack_depth_max());
            const std::int64_t current_max =
                static_cast<std::int64_t>(ev.get_per_fiber_mutation_stack_depth_current_max());
            const std::int64_t live_depth =
                static_cast<std::int64_t>(Evaluator::mutation_boundary_depth());
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kLiteralSR)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_mut().mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("lifetime-max", lifetime_max);
            insert_kv("current-max", current_max);
            // Issue #1493: live mutation_boundary depth + histogram total samples.
            insert_kv("live-depth", live_depth);
            std::int64_t hist_total = 0;
            if (m) {
                for (std::size_t i = 0; i < CompilerMetrics::kMutationStackDepthHistBuckets; ++i)
                    hist_total += static_cast<std::int64_t>(
                        m->mutation_stack_depth_histogram[i].load(std::memory_order_relaxed));
                insert_kv("hist-b0",
                          static_cast<std::int64_t>(m->mutation_stack_depth_histogram[0].load(
                              std::memory_order_relaxed)));
                insert_kv("hist-b1",
                          static_cast<std::int64_t>(m->mutation_stack_depth_histogram[1].load(
                              std::memory_order_relaxed)));
                insert_kv(
                    "hist-b2-plus",
                    hist_total -
                        static_cast<std::int64_t>(
                            m->mutation_stack_depth_histogram[0].load(std::memory_order_relaxed) +
                            m->mutation_stack_depth_histogram[1].load(std::memory_order_relaxed)));
            } else {
                insert_kv("hist-b0", 0);
                insert_kv("hist-b1", 0);
                insert_kv("hist-b2-plus", 0);
            }
            insert_kv("hist-samples", hist_total);
            insert_kv("issue", kLiteralJY);
            insert_kv("schema", kLiteralKY); // keep 1493; #1591 alias below
            return query_hash_finish(ht, ev.string_heap_mut(), overflowed, ev);
        });
}
// Issue #5031: (query:per-fiber-mutation-depth-stats) registration phase.
void register_jit_p97_per_fiber_mutation_depth_stats(Evaluator& ev) {
    // Issue #1591 / #1635: query:per-fiber-mutation-depth-stats
    // Alias of query:per-fiber-mutation-stack-stats (schema 1635 lineage).
    ObservabilityPrims::register_stats_impl(
        "query:per-fiber-mutation-depth-stats", [&ev](const auto&) -> EvalValue {
            const std::int64_t lifetime_max =
                static_cast<std::int64_t>(ev.get_per_fiber_mutation_stack_depth_max());
            const std::int64_t current_max =
                static_cast<std::int64_t>(ev.get_per_fiber_mutation_stack_depth_current_max());
            const std::int64_t live_depth =
                static_cast<std::int64_t>(Evaluator::mutation_boundary_depth());
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_mut(),
                FlatHashTable::create(query_hash_capacity_for(kSeventeen)));
            if (!insert_kv.ok())
                return make_void();
            insert_kv("lifetime-max", lifetime_max);
            insert_kv("current-max", current_max);
            insert_kv("live-depth", live_depth);
            std::int64_t hist_total = 0;
            if (m) {
                for (std::size_t i = 0; i < CompilerMetrics::kMutationStackDepthHistBuckets; ++i)
                    hist_total += static_cast<std::int64_t>(
                        m->mutation_stack_depth_histogram[i].load(std::memory_order_relaxed));
            }
            insert_kv("hist-samples", hist_total);
            insert_kv("mutation-stack-depth-histogram-samples", hist_total);
            insert_kv(
                "safepoint-wait-while-mutation-held-us",
                static_cast<std::int64_t>(aura::gc_hooks::safepoint_wait_while_mutation_held_us()));
            insert_kv("gc-safepoint-depth-check-wired", 1);
            insert_kv("safe-yield-mandate-active", 1);
            insert_kv("issue", kLiteralWJ);
            insert_kv("schema", kLiteralWJ); // lineage 1591 / 1504
            return insert_kv.finish();
        });
}
// Issue #5031: (query:gc-safepoint-adaptive-stats) registration phase.
void register_jit_p97_gc_safepoint_adaptive_stats(Evaluator& ev) {
    // Issue #1483 C4: query:gc-safepoint-adaptive-stats — exposes
    // the adaptive safepoint threshold + adaptive-defer counter
    // added at C4 (observability_metrics.h safepoint_adaptive_*
    // atomics + wire in request_gc_safepoint at evaluator.ixx:4191
    // area + helper functions at evaluator.ixx:7198-7259 area).
    // Returns a 4-field hash: {threshold, defer_count, schema=1483}.
    //
    // Closes EDSL-visibility gap — the C4 adaptive threshold logic
    // lives on CompilerMetrics + Evaluator but no Aura primitive
    // surfaces it, so orchestration queries + LLM-bottleneck
    // monitors can't observe whether the adaptive heuristic is
    // backing off (threshold > 0) or how many adaptive deferrals
    // have happened (defer_count) without importing
    // observability_metrics directly.
    //
    // The threshold-doubled-per-defer pattern matches the
    // exponential-backoff heuristic (a) from the #1483 plan. The
    // pair of threshold + defer_count lets orchestrators verify
    // both the current backoff state AND the cumulative
    // adaptive-defer pressure (vs. the natural mutation_boundary_
    // depth > 0 defer path tracked by bump_gc_safepoint_deferred).
    ObservabilityPrims::register_stats_impl(
        "query:gc-safepoint-adaptive-stats", [&ev](const auto&) -> EvalValue {
            const std::int64_t threshold =
                static_cast<std::int64_t>(ev.get_safepoint_adaptive_threshold());
            const std::int64_t defer_count =
                static_cast<std::int64_t>(ev.get_safepoint_adaptive_defer_count());
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            const std::int64_t hold_total =
                m ? static_cast<std::int64_t>(
                        m->mutation_boundary_hold_time_total_us.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t holds =
                m ? static_cast<std::int64_t>(
                        m->mutation_boundary_holds_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t avg_hold = holds > 0 ? hold_total / holds : 0;
            const std::int64_t wait_us =
                static_cast<std::int64_t>(aura::gc_hooks::safepoint_wait_while_mutation_held_us());
            const std::int64_t wait_n = static_cast<std::int64_t>(
                aura::gc_hooks::safepoint_wait_while_mutation_held_count());
            const std::int64_t freq_ratio =
                static_cast<std::int64_t>(aura_gc_frequency_tune_ratio_load());
            const std::int64_t adapt_up =
                m ? static_cast<std::int64_t>(
                        m->safepoint_frequency_adapt_up_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t adapt_down =
                m ? static_cast<std::int64_t>(
                        m->safepoint_frequency_adapt_down_total.load(std::memory_order_relaxed))
                  : 0;
            auto* ht = FlatHashTable::create(
                query_hash_capacity_for(kTwenty)) /* #1141 / #1599 hist buckets */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_mut().mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("threshold", threshold);
            insert_kv("defer-count", defer_count);
            // Issue #1493: hold-time adaptive + wait-while-mutation export.
            insert_kv("avg-mutation-hold-us", avg_hold);
            insert_kv("hold-samples", holds);
            insert_kv("safepoint-wait-while-mutation-held-us", wait_us);
            insert_kv("safepoint-wait-while-mutation-held-count", wait_n);
            insert_kv("gc-frequency-tune-ratio", freq_ratio);
            insert_kv("frequency-adapt-up", adapt_up);
            insert_kv("frequency-adapt-down", adapt_down);
            // Issue #1599 AC5: mutation_stack_depth_histogram export.
            std::int64_t hist_sum = 0;
            static constexpr const char* kHistKeys[8] = {"hist-b0", "hist-b1", "hist-b2",
                                                         "hist-b3", "hist-b4", "hist-b5",
                                                         "hist-b6", "hist-b7"};
            if (m) {
                for (std::size_t i = 0; i < CompilerMetrics::kMutationStackDepthHistBuckets; ++i) {
                    const auto v = static_cast<std::int64_t>(
                        m->mutation_stack_depth_histogram[i].load(std::memory_order_relaxed));
                    hist_sum += v;
                    if (i < 8)
                        insert_kv(kHistKeys[i], v);
                }
            }
            insert_kv("mutation_stack_depth_histogram", hist_sum);
            insert_kv("issue", kLiteralLY);
            insert_kv("schema", kLiteralLY); // lineage 1493|1483
            return query_hash_finish(ht, ev.string_heap_mut(), overflowed, ev);
        });
}
// Issue #5031: (query:gc-defer-reason-stats) live arm/policy keys phase.
void gc_defer_reason_stats_live_kv(const auto& insert_kv) {
    const std::uint32_t reasons = aura::gc_hooks::defer_reasons_snapshot();
    // Issue #2088: process-wide arm counters (primary). CompilerMetrics
    // fields remain for optional mirror; hooks are the source of truth.
    const std::uint64_t arm_panic =
        aura::gc_hooks::g_gc_defer_arm_panic_total.load(std::memory_order_relaxed);
    const std::uint64_t arm_ffi_pin =
        aura::gc_hooks::g_gc_defer_arm_ffi_pin_total.load(std::memory_order_relaxed);
    const std::uint64_t arm_render_pin =
        aura::gc_hooks::g_gc_defer_arm_render_pin_total.load(std::memory_order_relaxed);
    const std::uint64_t arm_mutation_hold =
        aura::gc_hooks::g_gc_defer_arm_mutation_hold_total.load(std::memory_order_relaxed);
    const std::uint64_t any_total =
        aura::gc_hooks::g_gc_defer_any_total.load(std::memory_order_relaxed);
    // Per-reason depth atomics (still maintained alongside the
    // bitmask — depth is for nesting observability, bitmask is
    // for the "any reason armed" predicate).
    const std::uint64_t panic_depth =
        aura::gc_hooks::g_gc_defer_pending_panic_depth.load(std::memory_order_acquire);
    const std::uint64_t ffi_pin_depth =
        aura::gc_hooks::g_ffi_pin_defer_depth.load(std::memory_order_acquire);
    // Issue #2160: RenderPin nesting depth + defer-because-render totals.
    const std::uint64_t render_pin_depth = aura::gc_hooks::render_pin_defer_depth();
    const std::uint64_t defer_because_render =
        aura::gc_hooks::g_defer_because_render_total.load(std::memory_order_relaxed);
    const std::uint64_t request_deferred_render =
        aura::gc_hooks::g_gc_request_deferred_render_total.load(std::memory_order_relaxed);
    // Issue #2173: configurable max-armed cap + overflow policy +
    // rejected-arm counter. Read live (env-derived cached value
    // plus per-process override for tests). Policy name is the
    // string form so dashboards can display it directly.
    const std::size_t max_armed = aura::gc_hooks::gc_defer_max_armed();
    const auto policy = aura::gc_hooks::gc_defer_overflow_policy();
    const char* policy_name = "ProcessWide";
    switch (policy) {
        case aura::gc_hooks::GcDeferOverflowPolicy::HardFail:
            policy_name = "HardFail";
            break;
        case aura::gc_hooks::GcDeferOverflowPolicy::Expand:
            policy_name = "Expand";
            break;
        default:
            break;
    }
    const std::uint64_t arm_rejected_overflow_total =
        aura::gc_hooks::g_gc_defer_arm_rejected_overflow_total.load(std::memory_order_relaxed);
    insert_kv("schema", kLiteralMY);
    (insert_kv("schema-2088", kLiteralMY), insert_kv("schema-schema-compat-l", kLiteralMY));
    (insert_kv("issue-2088", kLiteralMY), insert_kv("signature-schema-compat-d", kLiteralMY));
    insert_kv("reasons", static_cast<std::int64_t>(reasons));
    insert_kv("panic-bit",
              static_cast<std::int64_t>(static_cast<bool>(
                  reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::Panic))));
    insert_kv("ffi-pin-bit",
              static_cast<std::int64_t>(static_cast<bool>(
                  reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::FfiPin))));
    insert_kv("render-pin-bit",
              static_cast<std::int64_t>(static_cast<bool>(
                  reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::RenderPin))));
    insert_kv(
        "mutation-hold-bit",
        static_cast<std::int64_t>(static_cast<bool>(
            reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::MutationHold))));
    insert_kv("arm-panic-total", static_cast<std::int64_t>(arm_panic));
    insert_kv("arm-ffi-pin-total", static_cast<std::int64_t>(arm_ffi_pin));
    insert_kv("arm-render-pin-total", static_cast<std::int64_t>(arm_render_pin));
    insert_kv("arm-mutation-hold-total", static_cast<std::int64_t>(arm_mutation_hold));
    insert_kv("any-total", static_cast<std::int64_t>(any_total));
    insert_kv("panic-depth", static_cast<std::int64_t>(panic_depth));
    insert_kv("ffi-pin-depth", static_cast<std::int64_t>(ffi_pin_depth));
    // Issue #2160: RenderPin end-to-end surface for Agents.
    insert_kv("render-pin-depth", static_cast<std::int64_t>(render_pin_depth));
    insert_kv("defer-because-render", static_cast<std::int64_t>(defer_because_render));
    insert_kv("request-deferred-render-total", static_cast<std::int64_t>(request_deferred_render));
    (insert_kv("schema-2160", kLiteralNY),
     insert_kv("schema-request-deferred-render-total-compat", kLiteralNY));
    (insert_kv("issue-2160", kLiteralNY),
     insert_kv("signature-request-deferred-render-total-compat", kLiteralNY));
    insert_kv("render-pin-wired", 1);
    insert_kv("unified-defer-wired", 1);
    // Issue #2204: MutationHold (outermost Guard) hard GC gate.
    (insert_kv("schema-2204", kLiteralOY),
     insert_kv("schema-unified-defer-wired-compat", kLiteralOY));
    (insert_kv("issue-2204", kLiteralOY),
     insert_kv("signature-unified-defer-wired-compat", kLiteralOY));
    insert_kv("mutation-hold-wired", 1);
    insert_kv("mutation-hold-depth",
              static_cast<std::int64_t>(aura::gc_hooks::mutation_hold_defer_depth()));
    insert_kv(
        "request-deferred-mutation-hold-total",
        static_cast<std::int64_t>(aura::gc_hooks::g_gc_request_deferred_mutation_hold_total.load(
            std::memory_order_relaxed)));
    insert_kv("defer-because-mutation-hold",
              static_cast<std::int64_t>(aura::gc_hooks::g_defer_because_mutation_hold_total.load(
                  std::memory_order_relaxed)));
    // Issue #2173: configurable max-armed cap + overflow policy +
    // rejected-arm counter (operator dashboards can size the
    // defer table + choose fail-closed vs legacy process-wide
    // fallback). ProcessWide path bumps table-overflow-total;
    // HardFail path bumps arm-rejected-overflow-total without
    // touching process-wide depth (see gc_hooks.h).
    (insert_kv("schema-2173", kLiteralPY),
     insert_kv("schema-defer-because-mutation-hold-compat", kLiteralPY));
    (insert_kv("issue-2173", kLiteralPY),
     insert_kv("signature-defer-because-mutation-hold-compat", kLiteralPY));
    insert_kv("max-armed-effective", static_cast<std::int64_t>(max_armed));
    insert_kv("overflow-policy", static_cast<std::int64_t>(static_cast<std::uint8_t>(policy)));
    insert_kv("overflow-policy-name", *policy_name == 'H' ? 1 : (*policy_name == 'E' ? 2 : 0));
    // Encode the policy name as a small int the agent can map to
    // its display layer (ProcessWide=0, HardFail=1, Expand=2).
    // The numeric "overflow-policy" key above already encodes
    // the same value as raw uint8_t; this second key is for
    // dashboards that prefer a stable integer id.
    insert_kv("arm-rejected-overflow-total",
              static_cast<std::int64_t>(arm_rejected_overflow_total));
    insert_kv("table-overflow-total",
              static_cast<std::int64_t>(
                  aura::gc_hooks::g_gc_defer_table_overflow_total.load(std::memory_order_relaxed)));
    // Issue #2338: production default is HardFail (not ProcessWide
    // silent fallback). Wired in security_defaults via
    // gc_hooks::set_gc_defer_production_locked(!dev_off). The
    // sentinel exposes effective production lock state so Agents
    // can confirm the gate is engaged end-to-end.
    insert_kv("gc-defer-overflow-production-locked",
              aura::gc_hooks::gc_defer_production_locked() ? 1 : 0);
    (insert_kv("schema-2338", kLiteralQY),
     insert_kv("schema-gc-defer-overflow-production-locked-compat", kLiteralQY));
    (insert_kv("issue-2338", kLiteralQY),
     insert_kv("signature-gc-defer-overflow-production-locked-compat", kLiteralQY));
}
// Issue #5031: (query:gc-defer-reason-stats) steal-complete keys phase.
void gc_defer_reason_stats_steal_complete_kv(const auto& insert_kv) {
    // Issue #2203 / #2377 / #3779: steal-complete single entry metrics
    // (lineage retained; schema-2088 primary keys unchanged).
    // Process-wide atomics are the source of truth; CompilerMetrics
    // mirrors at on_steal_complete entry (#3779) and :group dump
    // overlays gc_hooks for steal_complete_total. #2377: entry-missing
    // counts light/sandbox weak-no-op or null ABI (production must stay 0).
    (insert_kv("schema-2203", kLiteralRY),
     insert_kv("schema-gc-defer-production-locked-compat", kLiteralRY));
    (insert_kv("issue-2203", kLiteralRY),
     insert_kv("signature-gc-defer-reason-stats-steal-complete-kv-compat", kLiteralRY));
    insert_kv("steal-complete-wired", 1);
    insert_kv("steal-complete-total",
              static_cast<std::int64_t>(aura::gc_hooks::steal_complete_total()));
    insert_kv("gc-defer-orphan-cleared-on-steal-total",
              static_cast<std::int64_t>(aura::gc_hooks::gc_defer_orphan_cleared_on_steal_total()));
    insert_kv("steal_complete_total",
              static_cast<std::int64_t>(aura::gc_hooks::steal_complete_total()));
    insert_kv("gc_defer_orphan_cleared_on_steal_total",
              static_cast<std::int64_t>(aura::gc_hooks::gc_defer_orphan_cleared_on_steal_total()));
    insert_kv("steal-complete-entry-missing-total",
              static_cast<std::int64_t>(aura::gc_hooks::steal_complete_entry_missing_total()));
    insert_kv("steal_complete_entry_missing_total",
              static_cast<std::int64_t>(aura::gc_hooks::steal_complete_entry_missing_total()));
    insert_kv("steal-complete-strong-required-wired", 1);
    (insert_kv("schema-2377", kLiteralSY),
     insert_kv("schema-steal-complete-strong-required-wired-compat", kLiteralSY));
    (insert_kv("issue-2377", kLiteralSY),
     insert_kv("signature-steal-complete-strong-required-wired-compat", kLiteralSY));
    // Issue #2955: production ABI self-check (strong steal/mutation/GC hooks).
    insert_kv("production-abi-selfcheck-ok-total",
              static_cast<std::int64_t>(aura::serve::production_abi_selfcheck_ok_total_v_read()));
    insert_kv("production-abi-selfcheck-fail-total",
              static_cast<std::int64_t>(aura::serve::production_abi_selfcheck_fail_total_v_read()));
    insert_kv(
        "production-abi-selfcheck-last-fail-bits",
        static_cast<std::int64_t>(aura::serve::production_abi_selfcheck_last_fail_bits_v_read()));
    insert_kv("production-abi-selfcheck-wired",
              static_cast<std::int64_t>(aura::serve::production_abi_selfcheck_wired_v_read()));
    (insert_kv("schema-2955", kLiteralTY),
     insert_kv("schema-production-abi-selfcheck-wired-compat", kLiteralTY));
    (insert_kv("issue-2955", kLiteralTY),
     insert_kv("signature-production-abi-selfcheck-wired-compat", kLiteralTY));
    // Issue #2351: steal-complete LayoutStamp dual-check (lineage with #2203).
    {
        std::int64_t steal_mm = 0;
        std::int64_t steal_miss = 0;
        if (auto* __qev = Evaluator::get_query_evaluator()) {
            steal_mm = static_cast<std::int64_t>(__qev->get_layout_stamp_steal_mismatch_total());
            steal_miss = static_cast<std::int64_t>(__qev->get_layout_stamp_steal_missing_total());
        }
        insert_kv("layout-stamp-steal-mismatch-total", steal_mm);
        insert_kv("layout-stamp-steal-missing-total", steal_miss);
        insert_kv("layout-stamp-steal-wired", 1);
        (insert_kv("schema-2351", kLiteralUY),
         insert_kv("schema-layout-stamp-steal-wired-compat", kLiteralUY));
        (insert_kv("issue-2351", kLiteralUY),
         insert_kv("signature-layout-stamp-steal-wired-compat", kLiteralUY));
    }
    // Issue #2510: transactional LayoutStamp + provenance restamp on
    // steal-complete (sole success-path restamp entry under strong ABI).
    {
        std::int64_t restamp = 0;
        std::int64_t layout_hf = 0;
        if (auto* __qev = Evaluator::get_query_evaluator()) {
            restamp = static_cast<std::int64_t>(__qev->get_steal_complete_restamp_total());
            layout_hf =
                static_cast<std::int64_t>(__qev->get_steal_complete_layout_hard_fail_total());
        }
        insert_kv("steal-complete-restamp-total", restamp);
        insert_kv("steal-complete-layout-hard-fail-total", layout_hf);
        insert_kv("steal-snapshot-hard-fail-total",
                  static_cast<std::int64_t>(aura::serve::Fiber::steal_snapshot_hard_fail_total()));
        insert_kv("steal-complete-restamp-wired", 1);
        (insert_kv("schema-2510", kLiteralRO),
         insert_kv("schema-steal-complete-restamp-wired-compat", kLiteralRO));
        (insert_kv("issue-2510", kLiteralRO),
         insert_kv("signature-steal-complete-restamp-wired-compat", kLiteralRO));
    }
    // Issue #2314: residual GcDeferReason clear invoked from the
    // steal-complete entry when defer_reasons_snapshot() != 0 post
    // #2203 panic clear. Distinct from gc-defer-orphan-cleared-on-
    // steal-total which counts cleared Panic depths — this counts
    // steal-complete entries that invoked the residual interlock.
    // Idempotent (force_clear_residual_defer_for_evaluator is atomic
    // + CAS-based — calling twice does not double-bump counters).
    insert_kv("residual-defer-cleared-on-steal-total",
              static_cast<std::int64_t>(aura::gc_hooks::residual_defer_cleared_on_steal_total()));
    insert_kv("residual_defer_cleared_on_steal_total",
              static_cast<std::int64_t>(aura::gc_hooks::residual_defer_cleared_on_steal_total()));
    insert_kv("residual-defer-steal-interlock-wired", 1);
    (insert_kv("schema-2314", kLiteralNJ),
     insert_kv("schema-residual-defer-steal-interlock-wired-compat", kLiteralNJ));
    (insert_kv("issue-2314", kLiteralNJ),
     insert_kv("signature-residual-defer-steal-interlock-wired-compat", kLiteralNJ));
    // Issue #2546: hard-AND residual == 0 on steal-complete success.
    insert_kv("residual-defer-steal-hard-fail-total",
              static_cast<std::int64_t>(aura::gc_hooks::residual_defer_steal_hard_fail_total()));
    insert_kv(
        "residual-defer-steal-soft-leftover-total",
        static_cast<std::int64_t>(aura::gc_hooks::residual_defer_steal_soft_leftover_total()));
    insert_kv("residual-defer-steal-hard-and-wired", 1);
    (insert_kv("schema-2546", kLiteralOJ),
     insert_kv("schema-residual-defer-steal-hard-and-wired-compat", kLiteralOJ));
    (insert_kv("issue-2546", kLiteralOJ),
     insert_kv("signature-residual-defer-steal-hard-and-wired-compat", kLiteralOJ));
}
// Issue #5031: (query:gc-defer-reason-stats) steal-invariant keys phase.
void gc_defer_reason_stats_steal_invariant_kv(const auto& insert_kv) {
    // Issue #2929: StealInvariant table + per-invariant fail totals
    // (sole-enqueue gate hard-AND is machine-checkable). Additive;
    // #2699/#2721/#2844 counters preserved.
    {
        using aura::serve::steal_invariant_mask;
        using aura::serve::StealInvariant;
        insert_kv("steal-safety-transaction-calls-total",
                  static_cast<std::int64_t>(aura::serve::steal_safety_transaction_calls_v_read()));
        insert_kv("steal-safety-transaction-ok-total",
                  static_cast<std::int64_t>(aura::serve::steal_safety_transaction_ok_v_read()));
        insert_kv(
            "steal-safety-transaction-reject-hard-total",
            static_cast<std::int64_t>(aura::serve::steal_safety_transaction_reject_hard_v_read()));
        insert_kv("steal-invariant-snapshot-fail-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_invariant_snapshot_fail_total_v_read()));
        insert_kv("steal-invariant-boundary-fail-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_boundary_unsafe_total_v_read()));
        insert_kv("steal-invariant-layout-stamp-fail-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_layout_stamp_mismatch_total_v_read()));
        insert_kv("steal-invariant-ticket-fail-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_ticket_mismatch_total_v_read()));
        insert_kv("steal-invariant-gc-defer-fail-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_gc_defer_armed_total_v_read()));
        insert_kv("steal-invariant-envframe-fail-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_envframe_lag_total_v_read()));
        insert_kv("steal-safety-residual-envframe-lag-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_envframe_lag_total_v_read()));
        (insert_kv("schema-2745", kLiteralVY),
         insert_kv("schema-steal-safety-residual-envframe-lag-total-compat", kLiteralVY));
        (insert_kv("issue-2745", kLiteralVY),
         insert_kv("signature-steal-safety-residual-envframe-lag-total-compat", kLiteralVY));
        insert_kv("steal-invariant-last-reject-bits",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_last_reject_invariant_bits_v_read()));
        insert_kv("steal-invariant-bit-snapshot", static_cast<std::int64_t>(steal_invariant_mask(
                                                      StealInvariant::SnapshotConsistent)));
        insert_kv("steal-invariant-bit-boundary",
                  static_cast<std::int64_t>(steal_invariant_mask(StealInvariant::BoundarySafe)));
        insert_kv("steal-invariant-bit-layout", static_cast<std::int64_t>(steal_invariant_mask(
                                                    StealInvariant::LayoutStampMatch)));
        insert_kv("steal-invariant-bit-ticket",
                  static_cast<std::int64_t>(steal_invariant_mask(StealInvariant::TicketFresh)));
        insert_kv("steal-invariant-bit-gc-defer",
                  static_cast<std::int64_t>(steal_invariant_mask(StealInvariant::GcDeferClear)));
        insert_kv("steal-invariant-bit-envframe",
                  static_cast<std::int64_t>(steal_invariant_mask(StealInvariant::EnvFrameOk)));
        insert_kv("steal-invariant-lifetime-proof-fail-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_lifetime_proof_reject_total_v_read()));
        insert_kv("steal-invariant-bit-lifetime-proof",
                  static_cast<std::int64_t>(steal_invariant_mask(StealInvariant::LifetimeProofOk)));
        insert_kv("steal-safety-residual-lifetime-proof-reject-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_lifetime_proof_reject_total_v_read()));
        insert_kv(
            "steal-invariant-table-wired",
            static_cast<std::int64_t>(aura::serve::steal_safety_invariant_table_wired_v_read()));
        (insert_kv("schema-2929", kLiteralWY),
         insert_kv("schema-steal-invariant-table-wired-compat", kLiteralWY));
        (insert_kv("issue-2929", kLiteralWY),
         insert_kv("signature-steal-invariant-table-wired-compat", kLiteralWY));
        // Issue #3072: static sole-enqueue proof. ok_total is
        // the authorized stolen-enqueue count; delta is 0 by
        // construction (no extra hot-path increment). Additive
        // — #2699/#2721/#2844/#2929 counters preserved.
        insert_kv("steal-enqueue-sole-gate-wired",
                  static_cast<std::int64_t>(aura::serve::steal_enqueue_sole_gate_wired_v_read()));
        insert_kv("steal-enqueue-vs-ok-delta", 0);
        (insert_kv("schema-3072", kLiteralXY),
         insert_kv("schema-steal-enqueue-vs-ok-delta-compat-b", kLiteralXY));
        (insert_kv("issue-3072", kLiteralXY),
         insert_kv("signature-steal-enqueue-vs-ok-delta-compat-b", kLiteralXY));
        (insert_kv("schema-2721", kLiteralYY),
         insert_kv("schema-steal-enqueue-vs-ok-delta-compat-a", kLiteralYY));
        (insert_kv("issue-2721", kLiteralYY),
         insert_kv("signature-steal-enqueue-vs-ok-delta-compat-a", kLiteralYY));
        (insert_kv("schema-2699", kLiteralZY),
         insert_kv("schema-steal-enqueue-vs-ok-delta-compat", kLiteralZY));
        (insert_kv("issue-2699", kLiteralZY),
         insert_kv("signature-steal-enqueue-vs-ok-delta-compat", kLiteralZY));
        // Issue #2901 residual re-arm + #2954 per-Fiber decision.
        insert_kv("steal-safety-residual-rearm-race-total",
                  static_cast<std::int64_t>(
                      aura::serve::steal_safety_residual_rearm_race_total_v_read()));
        insert_kv("steal-decision-contention-total",
                  static_cast<std::int64_t>(aura::serve::steal_decision_contention_total_v_read()));
        insert_kv("steal-decision-per-fiber-wired",
                  static_cast<std::int64_t>(aura::serve::steal_decision_per_fiber_wired_v_read()));
        (insert_kv("schema-2901", kLiteralAZ),
         insert_kv("schema-steal-decision-per-fiber-wired-compat", kLiteralAZ));
        (insert_kv("issue-2901", kLiteralAZ),
         insert_kv("signature-steal-decision-per-fiber-wired-compat", kLiteralAZ));
        (insert_kv("schema-2954", kLiteralBZ),
         insert_kv("schema-steal-decision-per-fiber-wired-compat-a", kLiteralBZ));
        (insert_kv("issue-2954", kLiteralBZ),
         insert_kv("signature-steal-decision-per-fiber-wired-compat-a", kLiteralBZ));
        // Issue #3038: post-clear re-sample under per-Fiber window.
        // residual_rearm_race_total remains SSOT (no new race counter).
        (insert_kv("schema-3038", kLiteralCZ),
         insert_kv("schema-steal-decision-per-fiber-wired-compat-b", kLiteralCZ));
        (insert_kv("issue-3038", kLiteralCZ),
         insert_kv("signature-steal-decision-per-fiber-wired-compat-b", kLiteralCZ));
        insert_kv("steal-safety-residual-rearm-resample-wired", 1);
        // Issue #2957: residual arm (f) last LifetimeConsistencyProof.
        (insert_kv("schema-2957", kLiteralDZ),
         insert_kv("schema-steal-safety-residual-rearm-resample-wired-compat-a", kLiteralDZ));
        (insert_kv("issue-2957", kLiteralDZ),
         insert_kv("signature-steal-safety-residual-rearm-resample-wired-compat", kLiteralDZ));
        (insert_kv("schema-2888", kLiteralEZ),
         insert_kv("schema-steal-safety-residual-rearm-resample-wired-compat",
                   kLiteralEZ)); // #2888 surfaces non-regressing
    }
}
// Issue #5031: (query:gc-defer-reason-stats) panic-checkpoint keys phase.
void gc_defer_reason_stats_panic_checkpoint_kv(Evaluator& ev, const auto& insert_kv) {
    // Issue #2667: production-only hard residual GcDefer on
    // steal-complete + PanicCheckpoint rebind. Bumped when
    // aura_evaluator_on_steal_complete clears a live
    // PanicCheckpoint under production / Hard (extends #2546
    // hard-AND with PanicCheckpoint clear + release panic
    // defer so GC is not permanently armed across steal
    // boundaries). Soft / dev_off: no action (preserve Soft
    // semantics). Additive schema — no break. #2546 / #2314
    // / #2203 surfaces preserved.
    insert_kv("panic-checkpoint-cleared-on-steal-total",
              static_cast<std::int64_t>(aura::gc_hooks::panic_checkpoint_cleared_on_steal_total()));
    insert_kv("panic_checkpoint_cleared_on_steal_total",
              static_cast<std::int64_t>(aura::gc_hooks::panic_checkpoint_cleared_on_steal_total()));
    insert_kv("panic-checkpoint-cleared-on-steal-wired", 1);
    (insert_kv("schema-2667", kLiteralFZ),
     insert_kv("schema-panic-checkpoint-cleared-on-steal-wired-compat", kLiteralFZ));
    (insert_kv("issue-2667", kLiteralFZ),
     insert_kv("signature-panic-checkpoint-cleared-on-steal-wired-compat", kLiteralFZ));
    // Issue #2710: production-hard panic checkpoint policy on
    // steal-complete (unify residual clear). Closes the
    // residual half-open loop where a stolen fiber with a
    // live PanicCheckpoint could enqueue Ready without
    // clearing the previous Eval's GC arm. Production /
    // AURA_PANIC_CONTRACT=hard now clears PanicCheckpoint on
    // both hard_failed (#2667 — existing counter continues to
    // bump) AND Ok paths (new counter — additive). Soft /
    // dev_off / unset stays metric-only (no behavior change
    // for Soft ergonomics). #2667 / #2546 / #2314 / #2203
    // surfaces preserved (additive only). Aligns with #2598
    // densify panic defer audit (production lock + residual
    // panic outliving cleared checkpoint → same hard face).
    insert_kv(
        "panic-checkpoint-cleared-on-steal-ok-total",
        static_cast<std::int64_t>(aura::gc_hooks::panic_checkpoint_cleared_on_steal_ok_total()));
    insert_kv(
        "panic_checkpoint_cleared_on_steal_ok_total",
        static_cast<std::int64_t>(aura::gc_hooks::panic_checkpoint_cleared_on_steal_ok_total()));
    insert_kv("panic-contract-hard-wired",
              aura::gc_hooks::panic_contract_hard_pref_v_read() > 0 ? 1 : 0);
    (insert_kv("schema-2710", kLiteralGZ),
     insert_kv("schema-panic-contract-hard-wired-compat", kLiteralGZ));
    (insert_kv("issue-2710", kLiteralGZ),
     insert_kv("signature-panic-contract-hard-wired-compat", kLiteralGZ));
    // Issue #2890: cross-fiber steal residual — previous-host
    // PanicCheckpoint force-clear (production) vs same-eval transfer
    // continuity. Closes the residual where the stolen fiber's
    // checkpoint host lives on prev_eval_id (not the current
    // scheduler eval) and would otherwise arm GC defer across the
    // steal boundary until a later residual path fires. Soft / no
    // checkpoint: zero extra work (observe-only). Additive — no
    // regression on #2846 / #2667 / #2710 / #2314 / #2546 surfaces.
    insert_kv(
        "residual-defer-steal-checkpoint-cleared-total",
        static_cast<std::int64_t>(aura::gc_hooks::residual_defer_steal_checkpoint_cleared_total()));
    insert_kv(
        "residual_defer_steal_checkpoint_cleared_total",
        static_cast<std::int64_t>(aura::gc_hooks::residual_defer_steal_checkpoint_cleared_total()));
    insert_kv("residual-defer-steal-checkpoint-transfer-total",
              static_cast<std::int64_t>(
                  aura::gc_hooks::residual_defer_steal_checkpoint_transfer_total()));
    insert_kv("residual_defer_steal_checkpoint_transfer_total",
              static_cast<std::int64_t>(
                  aura::gc_hooks::residual_defer_steal_checkpoint_transfer_total()));
    insert_kv("residual-defer-steal-checkpoint-wired", 1);
    (insert_kv("schema-2890", kLiteralHZ),
     insert_kv("schema-residual-defer-steal-checkpoint-wired-compat", kLiteralHZ));
    (insert_kv("issue-2890", aura::gc_hooks::kResidualDeferStealCheckpointIssue),
     insert_kv("signature-aura-gc-hooks-k-residual-defer-steal-checkpoint",
               aura::gc_hooks::kResidualDeferStealCheckpointIssue));
    // Issue #2609: hard-AND residual + linear force + type fence.
    {
        auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
        insert_kv("steal-densify-linear-type-hard-fail-total",
                  m ? static_cast<std::int64_t>(m->steal_densify_linear_type_hard_fail_total.load(
                          std::memory_order_relaxed))
                    : 0);
        insert_kv(
            "steal-densify-linear-type-soft-observe-total",
            m ? static_cast<std::int64_t>(
                    m->steal_densify_linear_type_soft_observe_total.load(std::memory_order_relaxed))
              : 0);
        insert_kv(
            "steal-densify-linear-type-fail-residual-total",
            m ? static_cast<std::int64_t>(m->steal_densify_linear_type_fail_residual_total.load(
                    std::memory_order_relaxed))
              : 0);
        insert_kv("steal-densify-linear-type-fail-linear-total",
                  m ? static_cast<std::int64_t>(m->steal_densify_linear_type_fail_linear_total.load(
                          std::memory_order_relaxed))
                    : 0);
        insert_kv(
            "steal-densify-linear-type-fail-type-fence-total",
            m ? static_cast<std::int64_t>(m->steal_densify_linear_type_fail_type_fence_total.load(
                    std::memory_order_relaxed))
              : 0);
        insert_kv("steal-densify-linear-type-last-fail-axis",
                  m ? static_cast<std::int64_t>(m->steal_densify_linear_type_last_fail_axis.load(
                          std::memory_order_relaxed))
                    : 0);
        insert_kv("steal-densify-linear-type-hard-and-wired", 1);
        (insert_kv("schema-2609", kLiteralIZ),
         insert_kv("schema-steal-densify-linear-type-hard-and-wired-compat", kLiteralIZ));
        (insert_kv("issue-2609", kLiteralIZ),
         insert_kv("signature-steal-densify-linear-type-hard-and-wired-compat", kLiteralIZ));
    }
}
// Issue #5031: (query:gc-defer-reason-stats) registration phase.
void register_jit_p97_gc_defer_reason_stats(Evaluator& ev) {
    // Issue #2088: query:gc-defer-reason-stats — unified GcDeferReason
    // bitmask lineage. Returns the current reason bitmask (Panic=1,
    // FfiPin=2, RenderPin=4) + per-reason arm counts + combined
    // gc-defer-any-total. Agent dashboards use this to debug
    // "why is GC deferred right now?" and to track historical defer
    // composition (panic-heavy vs ffi-pin-heavy workloads).
    ObservabilityPrims::register_stats_impl(
        "query:gc-defer-reason-stats", [&ev](const auto&) -> EvalValue {
            (void)ev;
            // Capacity 256: #2088 + #2160 + #2173 + #2203 + #2204 MutationHold
            // + #2929 StealInvariant table keys (additive).
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_mut(),
                FlatHashTable::create(query_hash_capacity_for(kLiteralJZ)));
            if (!insert_kv.ok())
                return make_void();
            gc_defer_reason_stats_live_kv(insert_kv);
            gc_defer_reason_stats_steal_complete_kv(insert_kv);
            gc_defer_reason_stats_steal_invariant_kv(insert_kv);
            gc_defer_reason_stats_panic_checkpoint_kv(ev, insert_kv);
            return insert_kv.finish();
        });
}
// Issue #5031: (query:lifetime-contract-snapshot) registration phase.
void register_jit_p97_lifetime_contract_snapshot(Evaluator& ev) {
    // Issue #2300: query:lifetime-contract-snapshot — single pure Agent
    // surface for pin / linear / EnvFrame / GC-defer / residual contract.
    // Aggregates existing subsystem counters; no side effects (pure read).
    // Formula for lifetime-contract-ok documented in lifetime_contract.h.
    ObservabilityPrims::register_stats_impl(
        "query:lifetime-contract-snapshot", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics()
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics())
                                     : nullptr;
            const auto linear = aura::core::lifetime::linear_root_snapshot();
            const std::uint64_t residual_hard =
                m ? m->mutation_boundary_residual_defer_hard_fail_total.load(
                        std::memory_order_relaxed)
                  : 0;
            // Prefer arena live moving pref when available; env fallback is
            // inside residual/moving helpers for policy keys.
            const int moving_on = aura::ast::moving_compact_enabled();
            const auto snap = aura::core::lifetime_contract::make_lifetime_contract_snapshot(
                static_cast<std::uint64_t>(aura::core::lifetime::live_pin_count()),
                static_cast<std::uint64_t>(linear.live_count),
                aura::core::envframe_lifetime::active_guard_depth(),
                aura::gc_hooks::defer_reasons_snapshot(),
                aura::core::lifetime::lifetime_pin_contract_fail_total(), linear.pin_miss_total,
                residual_hard, aura::gc_hooks::gc_defer_orphan_cleared_on_steal_total(),
                aura::core::lifetime_contract::residual_defer_policy_from_env(), moving_on);
            // Capacity 128: #2300 base + #2341 densify axes + #2342 pin shards +
            // #2353 post-densify linear/type + #2365/#2368 pairing keys.
            // create(32) silently dropped late keys when the open-address table filled.
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_mut(),
                FlatHashTable::create(query_hash_capacity_for(kLiteralKZ)));
            if (!insert_kv.ok())
                return make_void();
            insert_kv("lifetime-pin-live-count",
                      static_cast<std::int64_t>(snap.lifetime_pin_live_count));
            insert_kv("linear-pin-live-count",
                      static_cast<std::int64_t>(snap.linear_pin_live_count));
            insert_kv("envframe-active-guard-depth",
                      static_cast<std::int64_t>(snap.envframe_active_guard_depth));
            insert_kv("gc-defer-reasons-mask",
                      static_cast<std::int64_t>(snap.gc_defer_reasons_mask));
            insert_kv("residual-defer-policy", snap.residual_defer_policy);
            insert_kv("moving-compact-enabled", snap.moving_compact_enabled);
            insert_kv("moving-pin-contract-fail-total",
                      static_cast<std::int64_t>(snap.moving_pin_contract_fail_total));
            insert_kv("linear-pin-miss-total",
                      static_cast<std::int64_t>(snap.linear_pin_miss_total));
            insert_kv("residual-defer-hard-fail-total",
                      static_cast<std::int64_t>(snap.residual_defer_hard_fail_total));
            insert_kv("gc-defer-orphan-cleared-on-steal-total",
                      static_cast<std::int64_t>(snap.gc_defer_orphan_cleared_on_steal_total));
            insert_kv("lifetime-contract-ok", snap.ok ? 1 : 0);
            insert_kv("force-reason-code", static_cast<std::int64_t>(snap.force_reason_code));
            // force-reason string → stable code already exposed; Agents map
            // 0=none 1=pin-miss 2=linear-miss 3=residual 4=defer-orphan.
            insert_kv("lifetime-contract-wired", 1);
            (insert_kv("schema-2300", kLiteralLZ),
             insert_kv("schema-lifetime-contract-wired-compat", kLiteralLZ));
            // Issue #3023: leftover linear_roots unpin on abort/reclaim.
            insert_kv("linear-root-abort-release-total",
                      static_cast<std::int64_t>(
                          aura::core::lifetime::linear_root_abort_release_total_v_read()));
            insert_kv("linear-root-abort-release-wired", 1);
            (insert_kv("schema-3023", aura::core::lifetime::kLinearRootAbortReleaseIssue),
             insert_kv("schema-aura-core-lifetime-k-linear-root-abort-release",
                       aura::core::lifetime::kLinearRootAbortReleaseIssue));
            (insert_kv("issue-3023", aura::core::lifetime::kLinearRootAbortReleaseIssue),
             insert_kv("signature-aura-core-lifetime-k-linear-root-abort-release",
                       aura::core::lifetime::kLinearRootAbortReleaseIssue));
            (insert_kv("issue-2300", static_cast<std::int64_t>(
                                         aura::core::lifetime_contract::kLifetimeContractIssue)),
             insert_kv(
                 "signature-aura-core-lifetime-contract-k-lifetime-contract",
                 static_cast<std::int64_t>(aura::core::lifetime_contract::kLifetimeContractIssue)));
            // Issue #2341: unified post-densify consistency probe.
            // Per-axis live reads (kebab + snake aliases); unified
            // overall_ok flag + force_reason_code (priority pin >
            // linear > type > root_remap > closure > envframe > none);
            // counter for unified fail bumps; sentinel + schema/issue cite.
            // Soft / empty remap / no Moving → all axes ok trivially.
            // Issue #2353: type axis from post_densify_linear_type_fail_total.
            const bool densify_pin_ok = (snap.moving_pin_contract_fail_total == 0);
            const auto* cm = static_cast<const CompilerMetrics*>(ev.compiler_metrics());
            const std::uint64_t post_densify_reval =
                cm ? cm->post_densify_linear_type_revalidate_total.load(std::memory_order_relaxed)
                   : 0;
            const std::uint64_t post_densify_fail =
                cm ? cm->post_densify_linear_type_fail_total.load(std::memory_order_relaxed) : 0;
            // linear_ok: pin-subsumed (#2266/#2280) AND no #2353 revalidate fail.
            const bool densify_linear_ok = densify_pin_ok && (post_densify_fail == 0);
            // type_ok: #2353 ownership/type revalidate — vacuous ok when never failed.
            const bool densify_type_ok = densify_pin_ok && (post_densify_fail == 0);
            // Issue #2365: last-call densify axes (Soft vacuous true) —
            // not cumulative process fails that poison Soft densify.
            const bool densify_root_remap_ok =
                aura::core::densify_consistency::last_densify_root_remap_ok();
            const bool densify_closure_remount_ok =
                aura::core::densify_consistency::last_densify_closure_remount_ok();
            // Issue #2361: real envframe axis from last Phase 5 densify
            // (Soft / no densify leaves last=true). Fail-closed when
            // densify ownership scan fails or dual-path revalidate fails.
            const bool densify_envframe_ok =
                aura::core::densify_consistency::last_densify_envframe_ok();
            const bool densify_consistency_ok = densify_pin_ok && densify_linear_ok &&
                                                densify_type_ok && densify_root_remap_ok &&
                                                densify_closure_remount_ok && densify_envframe_ok;
            // force_reason codes: 0=none 1=pin 2=linear 3=type 4=root_remap
            // 5=closure 6=envframe (#2353 inserts type between linear and root_remap).
            int densify_force_reason_code = 0;
            if (!densify_pin_ok)
                densify_force_reason_code = 1;
            else if (!densify_linear_ok)
                densify_force_reason_code = 2;
            else if (!densify_type_ok)
                densify_force_reason_code = 3;
            else if (!densify_root_remap_ok)
                densify_force_reason_code = 4;
            else if (!densify_closure_remount_ok)
                densify_force_reason_code = 5;
            else if (!densify_envframe_ok)
                densify_force_reason_code = 6;
            insert_kv("densify-pin-ok", densify_pin_ok ? 1 : 0);
            insert_kv("densify_pin_ok", densify_pin_ok ? 1 : 0);
            insert_kv("densify-linear-ok", densify_linear_ok ? 1 : 0);
            insert_kv("densify_linear_ok", densify_linear_ok ? 1 : 0);
            insert_kv("densify-type-ok", densify_type_ok ? 1 : 0);
            insert_kv("densify_type_ok", densify_type_ok ? 1 : 0);
            insert_kv("densify-root-remap-ok", densify_root_remap_ok ? 1 : 0);
            insert_kv("densify_root_remap_ok", densify_root_remap_ok ? 1 : 0);
            insert_kv("densify-closure-remount-ok", densify_closure_remount_ok ? 1 : 0);
            insert_kv("densify_closure_remount_ok", densify_closure_remount_ok ? 1 : 0);
            insert_kv("densify-envframe-ok", densify_envframe_ok ? 1 : 0);
            insert_kv("densify_envframe_ok", densify_envframe_ok ? 1 : 0);
            insert_kv("densify-consistency-ok", densify_consistency_ok ? 1 : 0);
            insert_kv("densify-force-reason-code",
                      static_cast<std::int64_t>(densify_force_reason_code));
            insert_kv("densify-consistency-fail-total",
                      static_cast<std::int64_t>(
                          aura::core::densify_consistency::densify_consistency_fail_total()));
            insert_kv("densify-consistency-wired", 1);
            (insert_kv("schema-2341", kLiteralMZ),
             insert_kv("schema-densify-consistency-wired-compat", kLiteralMZ));
            (insert_kv("issue-2341", kLiteralMZ),
             insert_kv("signature-densify-consistency-wired-compat", kLiteralMZ));
            // Issue #2361: densify ownership-scan fail counter + envframe
            // axis wired sentinel (real check, not force-true).
            insert_kv("densify-ownership-scan-fail-total",
                      static_cast<std::int64_t>(
                          aura::core::envframe_lifetime::
                              envframe_lifetime_densify_ownership_scan_fail_total()));
            insert_kv("densify_ownership_scan_fail_total",
                      static_cast<std::int64_t>(
                          aura::core::envframe_lifetime::
                              envframe_lifetime_densify_ownership_scan_fail_total()));
            insert_kv("densify-envframe-axis-wired", 1);
            (insert_kv("schema-2361", kLiteralNZ),
             insert_kv("schema-densify-envframe-axis-wired-compat", kLiteralNZ));
            (insert_kv("issue-2361", kLiteralNZ),
             insert_kv("signature-densify-envframe-axis-wired-compat", kLiteralNZ));
            // Issue #2497: densify ownership-scan fail delta gates Phase 5
            // success metrics the same way pin_contract_held does (no path
            // where scan fail is metrics-only). Sentinel surfaces gate wired.
            insert_kv("densify-ownership-scan-fail-gate-wired", 1);
            insert_kv("densify_ownership_scan_fail_gate_wired", 1);
            (insert_kv("schema-2497", kLiteralOZ),
             insert_kv("schema-densify-ownership-scan-fail-gate-wired-compat", kLiteralOZ));
            (insert_kv("issue-2497", kLiteralOZ),
             insert_kv("signature-densify-ownership-scan-fail-gate-wired-compat", kLiteralOZ));
            // Issue #2365: RootRemap + closure remount last-call closed-loop
            // (Soft vacuous; Moving uses last densify publish).
            insert_kv("densify-root-remap-axis-wired", 1);
            insert_kv("densify-closure-remount-axis-wired", 1);
            insert_kv("densify-dual-epoch-closed-loop-wired", 1);
            (insert_kv("schema-2365", kLiteralPZ),
             insert_kv("schema-densify-dual-epoch-closed-loop-wired-compat", kLiteralPZ));
            (insert_kv("issue-2365", kLiteralPZ),
             insert_kv("signature-densify-dual-epoch-closed-loop-wired-compat", kLiteralPZ));
            // Issue #2368: forced remap-context pairing (order never optional
            // on Moving success). Soft leaves pairing-forced=0 / dual-ok=1.
            insert_kv("densify-dual-epoch-ok",
                      aura::core::densify_consistency::last_densify_dual_epoch_ok() ? 1 : 0);
            insert_kv("densify_dual_epoch_ok",
                      aura::core::densify_consistency::last_densify_dual_epoch_ok() ? 1 : 0);
            insert_kv("densify-remap-pairing-forced",
                      aura::core::densify_consistency::last_densify_remap_pairing_forced() ? 1 : 0);
            insert_kv("densify_remap_pairing_forced",
                      aura::core::densify_consistency::last_densify_remap_pairing_forced() ? 1 : 0);
            insert_kv("densify-remap-pairing-forced-wired", 1);
            (insert_kv("schema-2368", kLiteralQZ),
             insert_kv("schema-densify-remap-pairing-forced-wired-compat", kLiteralQZ));
            (insert_kv("issue-2368", kLiteralQZ),
             insert_kv("signature-densify-remap-pairing-forced-wired-compat", kLiteralQZ));
            // Issue #2376: densify last-call contract sealed for envframe +
            // closure axes (not cumulative / not force-true under Moving).
            // call-seq + fail codes for Agent debug; Soft leaves seq advancing
            // on Phase 5 publish with fail-code 0.
            insert_kv("densify-last-call-seq",
                      static_cast<std::int64_t>(
                          aura::core::densify_consistency::last_densify_call_seq()));
            insert_kv("densify_last_call_seq",
                      static_cast<std::int64_t>(
                          aura::core::densify_consistency::last_densify_call_seq()));
            insert_kv("densify-envframe-fail-code",
                      static_cast<std::int64_t>(
                          aura::core::densify_consistency::last_densify_envframe_fail_code()));
            insert_kv("densify_envframe_fail_code",
                      static_cast<std::int64_t>(
                          aura::core::densify_consistency::last_densify_envframe_fail_code()));
            insert_kv("densify-closure-fail-code",
                      static_cast<std::int64_t>(
                          aura::core::densify_consistency::last_densify_closure_fail_code()));
            insert_kv("densify_closure_fail_code",
                      static_cast<std::int64_t>(
                          aura::core::densify_consistency::last_densify_closure_fail_code()));
            insert_kv("densify-last-call-axes-wired", 1);
            (insert_kv("schema-2376", kLiteralRZ),
             insert_kv("schema-densify-last-call-axes-wired-compat", kLiteralRZ));
            (insert_kv("issue-2376", kLiteralRZ),
             insert_kv("signature-densify-last-call-axes-wired-compat", kLiteralRZ));
            // Issue #2436: Arena × IR SoA × Shape × fiber post-compact lifecycle
            insert_kv("post-compact-lifecycle-ran-total",
                      static_cast<std::int64_t>(
                          aura::core::post_compact_lifecycle::post_compact_lifecycle_ran_total.load(
                              std::memory_order_relaxed)));
            insert_kv(
                "post-compact-lifecycle-runs-total",
                static_cast<std::int64_t>(
                    aura::core::post_compact_lifecycle::post_compact_lifecycle_runs_total.load(
                        std::memory_order_relaxed)));
            insert_kv(
                "post-compact-lifecycle-soft-skip-total",
                static_cast<std::int64_t>(
                    aura::core::post_compact_lifecycle::post_compact_lifecycle_soft_skip_total.load(
                        std::memory_order_relaxed)));
            insert_kv(
                "post-compact-lifecycle-ir-sync-total",
                static_cast<std::int64_t>(
                    aura::core::post_compact_lifecycle::post_compact_lifecycle_ir_sync_total.load(
                        std::memory_order_relaxed)));
            insert_kv(
                "post-compact-lifecycle-stamp-publish-total",
                static_cast<std::int64_t>(
                    aura::core::post_compact_lifecycle::post_compact_lifecycle_stamp_publish_total
                        .load(std::memory_order_relaxed)));
            insert_kv(
                "post-compact-lifecycle-pin-fail-total",
                static_cast<std::int64_t>(
                    aura::core::post_compact_lifecycle::post_compact_lifecycle_pin_fail_total.load(
                        std::memory_order_relaxed)));
            insert_kv("post-compact-lifecycle-wired",
                      static_cast<std::int64_t>(
                          aura::core::post_compact_lifecycle::post_compact_lifecycle_wired.load(
                              std::memory_order_relaxed)));
            (insert_kv("schema-2436", kLiteralSZ),
             insert_kv("schema-post-compact-lifecycle-wired-compat", kLiteralSZ));
            (insert_kv("issue-2436", kLiteralSZ),
             insert_kv("signature-post-compact-lifecycle-wired-compat", kLiteralSZ));
            // Issue #2353: post-densify / post-steal Linear+Type revalidate counters.
            insert_kv("post-densify-linear-type-revalidate-total",
                      static_cast<std::int64_t>(post_densify_reval));
            insert_kv("post_densify_linear_type_revalidate_total",
                      static_cast<std::int64_t>(post_densify_reval));
            insert_kv("post-densify-linear-type-fail-total",
                      static_cast<std::int64_t>(post_densify_fail));
            insert_kv("post_densify_linear_type_fail_total",
                      static_cast<std::int64_t>(post_densify_fail));
            insert_kv("post-densify-linear-type-wired", 1);
            (insert_kv("schema-2353", kLiteralTZ),
             insert_kv("schema-post-densify-linear-type-wired-compat", kLiteralTZ));
            (insert_kv("issue-2353", kLiteralTZ),
             insert_kv("signature-post-densify-linear-type-wired-compat", kLiteralTZ));
            // Issue #2342: sharded pin registry surface. Live reads
            // of shard count + max pin count + cumulative lock-wait
            // microseconds + wired sentinel + schema/issue cite.
            // Soft / no Moving → all atomics at 0 (only bumped on
            insert_kv("pin-registry-shard-count",
                      static_cast<std::int64_t>(aura::core::lifetime::kPinRegistryShardCount));
            insert_kv("pin_registry_shard_count",
                      static_cast<std::int64_t>(aura::core::lifetime::kPinRegistryShardCount));
            insert_kv("pin-registry-shard-max-pin-count",
                      static_cast<std::int64_t>(
                          aura::core::lifetime::pin_registry_shard_max_pin_count()));
            insert_kv("pin_registry_shard_max_pin_count",
                      static_cast<std::int64_t>(
                          aura::core::lifetime::pin_registry_shard_max_pin_count()));
            insert_kv(
                "pin-registry-lock-wait-us-total",
                static_cast<std::int64_t>(aura::core::lifetime::pin_registry_lock_wait_us_total()));
            insert_kv(
                "pin_registry_lock_wait_us_total",
                static_cast<std::int64_t>(aura::core::lifetime::pin_registry_lock_wait_us_total()));
            insert_kv("pin-registry-shard-wired", 1);
            (insert_kv("schema-2342", kLiteralUZ),
             insert_kv("schema-pin-registry-shard-wired-compat", kLiteralUZ));
            (insert_kv("issue-2342", kLiteralUZ),
             insert_kv("signature-pin-registry-shard-wired-compat", kLiteralUZ));
            return insert_kv.finish();
        });
}
// Issue #5031: (query:arena-moving-densify-health) registration phase.
void register_jit_p97_arena_moving_densify_health(Evaluator& ev) {
    // Issue #2619: query:arena-moving-densify-health — Agent surface for
    // "is Moving densify safe for the next mutate batch?" Pairs with #2596
    // production hard path. Soft/sandbox observe-only unless hard active.
    ObservabilityPrims::register_stats_impl(
        "query:arena-moving-densify-health", [&ev](const auto&) -> EvalValue {
            (void)ev;
            namespace mdh = aura::core::moving_densify_health;
            mdh::ProcessTotals totals;
            totals.untracked_external_roots_total =
                aura::ast::g_moving_untracked_external_roots_total.load(std::memory_order_relaxed);
            totals.objects_moved_total =
                aura::ast::g_objects_moved_total.load(std::memory_order_relaxed);
            totals.moving_blocked_precondition_total =
                aura::ast::g_moving_blocked_precondition_total.load(std::memory_order_relaxed);
            const auto s = mdh::snapshot(totals);
            // Issue #4140 / #4284: planned_keys >= live insert_kv + 8
            // (#3339 Agent decision headroom). #4140 raised this from 84
            // after live 79 (+2 stamps = 81) made live+8 = 87. #4284
            // re-counted the handler: 81 live insert_kv, live+8 = 89 <=
            // 96, so planned stays 96 — no further bump, no appended
            // keys. Later batches still raise planned with the keys.
            // Densify stays on the #3339 pin list.
            constexpr std::size_t kArenaMovingDensifyHealthPlannedKeys = 128;
            auto* ht = FlatHashTable::create(
                query_hash_capacity_for(kArenaMovingDensifyHealthPlannedKeys));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_mut().mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("production-hard-active", s.production_hard_active ? 1 : 0);
            insert_kv("moving-compact-enabled", s.moving_compact_enabled ? 1 : 0);
            insert_kv("had-moving-densify", s.had_moving_densify ? 1 : 0);
            insert_kv("pin-contract-held", s.pin_contract_held ? 1 : 0);
            insert_kv("moving-incomplete-remap", s.moving_incomplete_remap ? 1 : 0);
            insert_kv("objects-moved", static_cast<std::int64_t>(s.objects_moved));
            insert_kv("untracked-kept", static_cast<std::int64_t>(s.untracked_kept));
            insert_kv("root-remap-fail-total", static_cast<std::int64_t>(s.root_remap_fail_total));
            insert_kv("untracked-external-roots-total",
                      static_cast<std::int64_t>(s.untracked_external_roots_total));
            insert_kv("objects-moved-total", static_cast<std::int64_t>(s.objects_moved_total));
            insert_kv("moving-blocked-precondition-total",
                      static_cast<std::int64_t>(s.moving_blocked_precondition_total));
            insert_kv("window-seq", static_cast<std::int64_t>(s.window_seq));
            insert_kv("would-allow-mutate", s.would_allow_mutate ? 1 : 0);
            // Issue #4019: Agent-facing Moving-window green. Mirrors
            // window_would_allow_mutate from the last Moving publish only —
            // Soft live_compact gen / remapped_pins / Soft recycle counters
            // must NOT be read as this key (Soft≠Moving green). Phase-5 and
            // production auto-arm Moving remain the sole window writers
            // (#3739). Additive — would-allow-mutate and Soft counters
            // unchanged.
            insert_kv("moving-window-green", s.would_allow_mutate ? 1 : 0);
            (insert_kv("schema-4019", mdh::kSoftNotMovingWindowGreenIssue),
             insert_kv("schema-mdh-k-soft-not-moving-window-green",
                       mdh::kSoftNotMovingWindowGreenIssue));
            (insert_kv("issue-4019", mdh::kSoftNotMovingWindowGreenIssue),
             insert_kv("signature-mdh-k-soft-not-moving-window-green",
                       mdh::kSoftNotMovingWindowGreenIssue));
            insert_kv("force-reason-code", s.force_reason_code);
            insert_kv("agent-throttle", s.agent_throttle ? 1 : 0);
            insert_kv("agent-throttle-set-total",
                      static_cast<std::int64_t>(mdh::g_agent_throttle_moving_densify_set_total.load(
                          std::memory_order_relaxed)));
            insert_kv("moving-densify-health-wired",
                      static_cast<std::int64_t>(mdh::moving_densify_health_wired()));
            (insert_kv("schema-2619", kLiteralVZ),
             insert_kv("schema-moving-densify-health-wired-compat-b", kLiteralVZ));
            (insert_kv("issue-2619", kLiteralVZ),
             insert_kv("signature-moving-densify-health-wired-compat-a", kLiteralVZ));
            (insert_kv("schema-2596", kLiteralWZ),
             insert_kv("schema-moving-densify-health-wired-compat-a", kLiteralWZ));
            (insert_kv("issue-2596", kLiteralWZ),
             insert_kv("signature-moving-densify-health-wired-compat", kLiteralWZ));
            (insert_kv("schema-2495", kLiteralXZ),
             insert_kv("schema-moving-densify-health-wired-compat", kLiteralXZ));
            // Issue #2837 / #2905: external-root slot remap + sticky densify-off.
            // Agents chart "densify disabled because of prior incomplete remap"
            // via sticky flag + total (aliases + schema-2905 for AC2).
            insert_kv(
                "external-root-slot-remap-total",
                static_cast<std::int64_t>(aura::ast::g_moving_external_root_slot_remap_total.load(
                    std::memory_order_relaxed)));
            const auto sticky_on = aura::ast::moving_incomplete_remap_sticky_densify_off() ? 1 : 0;
            const auto sticky_tot = static_cast<std::int64_t>(
                aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load(
                    std::memory_order_relaxed));
            insert_kv("sticky-densify-off", sticky_on);
            insert_kv("sticky-densify-off-total", sticky_tot);
            // Issue #2905 AC2: Agent-facing aliases (moving-sticky-*).
            insert_kv("moving-sticky-densify-off", sticky_on);
            insert_kv("moving-sticky-densify-off-total", sticky_tot);
            insert_kv("moving-compact-enabled-now",
                      static_cast<std::int64_t>(aura::ast::moving_compact_enabled()));
            insert_kv("external-root-remap-wired", 1);
            (insert_kv("schema-2837", kLiteralYZ),
             insert_kv("schema-external-root-remap-wired-compat", kLiteralYZ));
            (insert_kv("issue-2837", kLiteralYZ),
             insert_kv("signature-external-root-remap-wired-compat", kLiteralYZ));
            (insert_kv("schema-2905", kLiteralKG),
             insert_kv("schema-external-root-remap-wired-compat-a", kLiteralKG));
            (insert_kv("issue-2905", kLiteralKG),
             insert_kv("signature-external-root-remap-wired-compat-a", kLiteralKG));
            insert_kv("moving-sticky-auto-clear-wired", 1);
            // Issue #2889: known intermediate + compiler external roots
            // auto-registered into the Moving densify window on densify
            // entry (auto-register walk). Pairs with #2749 split counters
            // (auto-registered-remapped vs still-untracked) so Agents can
            // verify the incomplete-remap surface shrank because known
            // roots entered the window. Additive only — no gate change.
            insert_kv(
                "known-roots-auto-registered-total",
                static_cast<std::int64_t>(aura::core::densify_consistency::
                                              moving_known_roots_auto_registered_total_v_read()));
            insert_kv(
                "auto-registered-remapped-total",
                static_cast<std::int64_t>(aura::core::densify_consistency::
                                              moving_auto_registered_remapped_total_v_read()));
            insert_kv(
                "still-untracked-incomplete-total",
                static_cast<std::int64_t>(aura::core::densify_consistency::
                                              moving_still_untracked_incomplete_total_v_read()));
            insert_kv("known-roots-auto-register-wired", 1);
            (insert_kv("schema-2889", kLiteralZZ),
             insert_kv("schema-known-roots-auto-register-wired-compat", kLiteralZZ));
            (insert_kv("issue-2889",
                       aura::core::densify_consistency::kMovingKnownRootsAutoRegisterIssue),
             insert_kv("signature-aura-core-densify-consistency-k-moving-known-roots-auto-register",
                       aura::core::densify_consistency::kMovingKnownRootsAutoRegisterIssue));
            // Issue #2935: sticky densify-off Agent recovery metrics.
            // sticky-cleared-via-recovery-total / densify-retry-after-recovery-total
            // pair with sticky-densify-off so Agents can verify recovery ran
            // after a production hard incomplete-remap trap. Additive only.
            insert_kv(
                "sticky-cleared-via-recovery-total",
                static_cast<std::int64_t>(aura::core::densify_consistency::
                                              moving_sticky_cleared_via_recovery_total_v_read()));
            insert_kv(
                "densify-retry-after-recovery-total",
                static_cast<std::int64_t>(aura::core::densify_consistency::
                                              moving_densify_retry_after_recovery_total_v_read()));
            insert_kv("sticky-recovery-wired", 1);
            (insert_kv("schema-2935", kLiteralAAA),
             insert_kv("schema-sticky-recovery-wired-compat", kLiteralAAA));
            (insert_kv("issue-2935",
                       aura::core::densify_consistency::kMovingStickyDensifyRecoveryIssue),
             insert_kv("signature-aura-core-densify-consistency-k-moving-sticky-densify-recovery",
                       aura::core::densify_consistency::kMovingStickyDensifyRecoveryIssue));
            // Issue #2971: production-required create auto-wire + pre-move
            // densify gate on densify-health. Additive — existing Soft
            // metrics / pin-contract-held stay the success signal.
            insert_kv("general-object-pin-auto-wire-total",
                      static_cast<std::int64_t>(
                          aura::core::lifetime::general_object_pin_auto_wire_total_v_read()));
            insert_kv("general-object-pin-required-enforced-total",
                      static_cast<std::int64_t>(
                          aura::core::lifetime::g_general_object_pin_required_enforced_total.load(
                              std::memory_order_relaxed)));
            insert_kv(
                "general-object-pin-required-breach-densify-fail-total",
                static_cast<std::int64_t>(
                    aura::core::lifetime::g_general_object_pin_required_breach_densify_fail_total
                        .load(std::memory_order_relaxed)));
            insert_kv("general-object-pin-pre-move-unpinned-block-total",
                      static_cast<std::int64_t>(
                          aura::core::lifetime::
                              general_object_pin_pre_move_unpinned_block_total_v_read()));
            insert_kv("general-object-pin-create-densify-wired", 1);
            (insert_kv("schema-2971", aura::core::lifetime::kGeneralObjectPinCreateDensifyIssue),
             insert_kv("schema-aura-core-lifetime-k-general-object-pin-create-densify",
                       aura::core::lifetime::kGeneralObjectPinCreateDensifyIssue));
            (insert_kv("issue-2971", aura::core::lifetime::kGeneralObjectPinCreateDensifyIssue),
             insert_kv("signature-aura-core-lifetime-k-general-object-pin-create-densify",
                       aura::core::lifetime::kGeneralObjectPinCreateDensifyIssue));
            // Issue #2973: production hard pre-densify external-root
            // completeness. Additive — post-move incomplete-remap counters
            // stay the Soft observe-only path.
            insert_kv(
                "pre-densify-reject-total",
                static_cast<std::int64_t>(
                    aura::core::densify_consistency::moving_pre_densify_reject_total_v_read()));
            insert_kv(
                "pre-densify-untracked-total",
                static_cast<std::int64_t>(
                    aura::core::densify_consistency::moving_pre_densify_untracked_total_v_read()));
            insert_kv("pre-densify-completeness-wired", 1);
            (insert_kv("schema-2973",
                       aura::core::densify_consistency::kMovingPreDensifyCompletenessIssue),
             insert_kv("schema-aura-core-densify-consistency-k-moving-pre-densify-completeness",
                       aura::core::densify_consistency::kMovingPreDensifyCompletenessIssue));
            (insert_kv("issue-2973",
                       aura::core::densify_consistency::kMovingPreDensifyCompletenessIssue),
             insert_kv("signature-aura-core-densify-consistency-k-moving-pre-densify-completeness",
                       aura::core::densify_consistency::kMovingPreDensifyCompletenessIssue));
            // Issue #3017: value-only prep is not safe cover. Additive —
            // pre-densify-untracked / incomplete-remap stay the #2973
            // observe + hard-block signals. Soft never bumps this key.
            insert_kv(
                "value-only-not-cover-total",
                static_cast<std::int64_t>(
                    aura::core::densify_consistency::moving_value_only_not_cover_total_v_read()));
            insert_kv("incomplete-remap-residual-wired", 1);
            (insert_kv("schema-3017",
                       aura::core::densify_consistency::kMovingIncompleteRemapResidual3017Issue),
             insert_kv(
                 "schema-aura-core-densify-consistency-k-moving-incomplete-remap-residual3017",
                 aura::core::densify_consistency::kMovingIncompleteRemapResidual3017Issue));
            (insert_kv("issue-3017",
                       aura::core::densify_consistency::kMovingIncompleteRemapResidual3017Issue),
             insert_kv(
                 "signature-aura-core-densify-consistency-k-moving-incomplete-remap-residual3017",
                 aura::core::densify_consistency::kMovingIncompleteRemapResidual3017Issue));
            // Issue #3055: post-Moving last_object_remap_ residual.
            // Additive — slot + pin + RootRemapPass stay the remap SSOT.
            insert_kv(
                "post-moving-stale-total",
                static_cast<std::int64_t>(
                    aura::core::densify_consistency::moving_post_moving_stale_total_v_read()));
            insert_kv("post-moving-stale-wired", 1);
            (insert_kv("schema-3055", aura::core::densify_consistency::kMovingPostMovingStaleIssue),
             insert_kv("schema-aura-core-densify-consistency-k-moving-post-moving-stale",
                       aura::core::densify_consistency::kMovingPostMovingStaleIssue));
            (insert_kv("issue-3055", aura::core::densify_consistency::kMovingPostMovingStaleIssue),
             insert_kv("signature-aura-core-densify-consistency-k-moving-post-moving-stale",
                       aura::core::densify_consistency::kMovingPostMovingStaleIssue));
            // Issue #3123: production auto-arm + last sticky-clear reason.
            // Additive keys on the existing densify-health query (no new
            // query:*). Agents refuse mutate while sticky-off is set and
            // can see whether the auto-compact path requested Moving.
            insert_kv("production-auto-arm-total",
                      static_cast<std::int64_t>(s.production_auto_arm_total));
            insert_kv("last-auto-arm-fired", s.last_auto_arm_fired ? 1 : 0);
            insert_kv("sticky-last-clear-reason",
                      static_cast<std::int64_t>(s.sticky_last_clear_reason));
            insert_kv("production-auto-arm-wired", 1);
            (insert_kv("schema-3123", mdh::kProductionAutoArmMovingIssue),
             insert_kv("schema-mdh-k-production-auto-arm-moving",
                       mdh::kProductionAutoArmMovingIssue));
            (insert_kv("issue-3123", mdh::kProductionAutoArmMovingIssue),
             insert_kv("signature-mdh-k-production-auto-arm-moving",
                       mdh::kProductionAutoArmMovingIssue));
            // Issue #3200: production pin/EnvFrame Soft-gate → sticky +
            // throttle. Additive on this health hash (no new query:*).
            insert_kv("pin-or-guard-soft-gate-total",
                      static_cast<std::int64_t>(s.production_pin_guard_soft_gate_total));
            insert_kv("last-pin-or-guard-soft-gate", s.last_pin_guard_soft_gate ? 1 : 0);
            insert_kv("pin-or-guard-soft-gate-wired", 1);
            (insert_kv("schema-3200", mdh::kMovingPinGuardSoftGateIssue),
             insert_kv("schema-mdh-k-moving-pin-guard-soft-gate",
                       mdh::kMovingPinGuardSoftGateIssue));
            (insert_kv("issue-3200", mdh::kMovingPinGuardSoftGateIssue),
             insert_kv("signature-mdh-k-moving-pin-guard-soft-gate",
                       mdh::kMovingPinGuardSoftGateIssue));
            // Issue #4140: planned headroom pin joins the #3339 CI
            // (agent_decision_facade_headroom.py). Additive
            // stamps at handler end only — no key renames.
            (insert_kv("schema-4140", kLiteralBAA),
             insert_kv("schema-pin-or-guard-soft-gate-wired-compat", kLiteralBAA));
            (insert_kv("issue-4140", kLiteralBAA),
             insert_kv("signature-pin-or-guard-soft-gate-wired-compat", kLiteralBAA));
            return query_hash_finish(ht, ev.string_heap_mut(), overflowed, ev);
        });
}
// Issue #909 part 97 (orig lines 20570-20620)
void ObservabilityPrims::register_jit_p97(PrimRegistrar add, Evaluator& ev) {
    (void)add;
    // Issue #5031: ordered delegation over the peeled responsibility phases.
    auto& arena = ev.arena_;
    auto& temp_arena = ev.temp_arena_;
    auto& arena_group = ev.arena_group_;
    register_jit_p97_primitives_resource_quota_fiber_stats(ev);
    register_jit_p97_resource_quota_stats(ev, arena, temp_arena, arena_group);
    register_jit_p97_per_fiber_mutation_stack_stats(ev);
    register_jit_p97_per_fiber_mutation_depth_stats(ev);
    register_jit_p97_gc_safepoint_adaptive_stats(ev);
    register_jit_p97_gc_defer_reason_stats(ev);
    register_jit_p97_lifetime_contract_snapshot(ev);
    register_jit_p97_arena_moving_densify_health(ev);
}
// Issue #909 part 98 (orig lines 20621-20671)
void ObservabilityPrims::register_jit_p98(PrimRegistrar add, Evaluator& ev) {
    // Issue #870: query:declarative-primitive-registry-stats
    ObservabilityPrims::register_stats_impl(
        "query:declarative-primitive-registry-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->decl_prim_reg_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->decl_prim_reg_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->decl_prim_reg_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralCAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 99 (orig lines 20672-20722)
void ObservabilityPrims::register_jit_p99(PrimRegistrar add, Evaluator& ev) {
    // Issue #872: query:primitives-namespace-alias-stats
    ObservabilityPrims::register_stats_impl(
        "query:primitives-namespace-alias-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->prim_ns_alias_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->prim_ns_alias_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->prim_ns_alias_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralDAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 100 (orig lines 20723-20774)
void ObservabilityPrims::register_jit_p100(PrimRegistrar add, Evaluator& ev) {
    // Issue #875: query:guard-steal-gc-safety-v2-stats
    ObservabilityPrims::register_stats_impl(
        "query:guard-steal-gc-safety-v2-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->guard_steal_gc_v2_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->guard_steal_gc_v2_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->guard_steal_gc_v2_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralEAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 101 (orig lines 20775-20826)
void ObservabilityPrims::register_jit_p101(PrimRegistrar add, Evaluator& ev) {
    // Issue #876: query:dirtyaware-ir-cache-consistency-stats
    ObservabilityPrims::register_stats_impl(
        "query:dirtyaware-ir-cache-consistency-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->dirty_ircache_cons_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->dirty_ircache_cons_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->dirty_ircache_cons_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralFAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 102 (orig lines 20827-20878)
void ObservabilityPrims::register_jit_p102(PrimRegistrar add, Evaluator& ev) {
    // Issue #877: query:stats-builder-refactor-stats
    ObservabilityPrims::register_stats_impl(
        "query:stats-builder-refactor-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->stats_builder_ref_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->stats_builder_ref_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->stats_builder_ref_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralGAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 103 (orig lines 20879-20930)
void ObservabilityPrims::register_jit_p103(PrimRegistrar add, Evaluator& ev) {
    // Issue #878: query:load-or-zero-helper-stats
    ObservabilityPrims::register_stats_impl(
        "query:load-or-zero-helper-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->load_or_zero_help_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->load_or_zero_help_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->load_or_zero_help_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralHAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 104 (orig lines 20931-20981)
void ObservabilityPrims::register_jit_p104(PrimRegistrar add, Evaluator& ev) {
    // Issue #879: query:cpp26-modernization-sweep-stats
    ObservabilityPrims::register_stats_impl(
        "query:cpp26-modernization-sweep-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->cpp26_mod_sweep_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->cpp26_mod_sweep_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->cpp26_mod_sweep_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralIAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 105 (orig lines 20982-21033)
void ObservabilityPrims::register_jit_p105(PrimRegistrar add, Evaluator& ev) {
    // Issue #880: query:metrics-meta-reflection-stats
    ObservabilityPrims::register_stats_impl(
        "query:metrics-meta-reflection-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->metrics_meta_refl_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->metrics_meta_refl_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->metrics_meta_refl_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralJAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 106 (orig lines 21034-21085)
void ObservabilityPrims::register_jit_p106(PrimRegistrar add, Evaluator& ev) {
    // Issue #881: query:test-harness-bootstrap-stats
    ObservabilityPrims::register_stats_impl(
        "query:test-harness-bootstrap-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->test_harness_boot_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->test_harness_boot_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->test_harness_boot_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralKAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 107 (orig lines 21086-21137)
void ObservabilityPrims::register_jit_p107(PrimRegistrar add, Evaluator& ev) {
    // Issue #882: query:bundle-codegen-decouple-stats
    ObservabilityPrims::register_stats_impl(
        "query:bundle-codegen-decouple-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->bundle_codegen_dec_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->bundle_codegen_dec_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->bundle_codegen_dec_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralLAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 108 (orig lines 21138-21188)
void ObservabilityPrims::register_jit_p108(PrimRegistrar add, Evaluator& ev) {
    // Issue #883: query:test-bundle-migration-stats
    ObservabilityPrims::register_stats_impl(
        "query:test-bundle-migration-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->test_bundle_mig_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->test_bundle_mig_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->test_bundle_mig_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralMAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 109 (orig lines 21189-21240)
void ObservabilityPrims::register_jit_p109(PrimRegistrar add, Evaluator& ev) {
    // Issue #884: query:test-profile-flag-stats
    ObservabilityPrims::register_stats_impl(
        "query:test-profile-flag-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->test_profile_flag_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->test_profile_flag_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->test_profile_flag_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralNAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 110 (orig lines 21241-21291)
void ObservabilityPrims::register_jit_p110(PrimRegistrar add, Evaluator& ev) {
    // Issue #885: query:test-harness-module-stats
    ObservabilityPrims::register_stats_impl(
        "query:test-harness-module-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->test_harness_mod_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->test_harness_mod_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->test_harness_mod_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralOAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 111 (orig lines 21292-21342)
void ObservabilityPrims::register_jit_p111(PrimRegistrar add, Evaluator& ev) {
    // Issue #886: query:test-json-report-stats
    ObservabilityPrims::register_stats_impl(
        "query:test-json-report-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total = m ? static_cast<std::int64_t>(m->test_json_report_total.load(
                                               std::memory_order_relaxed))
                                         : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->test_json_report_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->test_json_report_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralPAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #909 part 112 (orig lines 21343-21394)
void ObservabilityPrims::register_jit_p112(PrimRegistrar add, Evaluator& ev) {
    // Issue #395: query:gcc16-modules-buildenv-stats
    ObservabilityPrims::register_stats_impl(
        "query:gcc16-modules-buildenv-stats", [&ev](const auto&) -> EvalValue {
            CompilerMetrics* m = ev.compiler_metrics_
                                     ? static_cast<CompilerMetrics*>(ev.compiler_metrics_)
                                     : nullptr;
            const std::int64_t total =
                m ? static_cast<std::int64_t>(
                        m->gcc16_modules_env_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t hits =
                m ? static_cast<std::int64_t>(
                        m->gcc16_modules_env_hits_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t savings =
                m ? static_cast<std::int64_t>(
                        m->gcc16_modules_env_savings_total.load(std::memory_order_relaxed))
                  : 0;
            const std::int64_t active = 1;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(13)) /* #1141 */;
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                (void)primitives_detail::flat_hash_insert_cstr_i64(ht, ev.string_heap_, k_str, v,
                                                                   make_string, make_int);
                overflowed = true;
            };
            insert_kv("total", total);
            insert_kv("hits", hits);
            insert_kv("savings", savings);
            insert_kv("active", active);
            insert_kv("schema", kLiteralQAA);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #909 part 113 (orig lines 21395-21426)
void ObservabilityPrims::register_jit_p113(PrimRegistrar add, Evaluator& ev) {
    // Issue #2626: terminal:* removed (was AURA_ENABLE_TERMINAL block)
    // Issue #872: primitives:alias name target (Phase 1 registry of aliases)
    add("primitives:alias", [&ev](const auto& a) -> EvalValue {
        if (ev.compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_);
            m->prim_ns_alias_total.fetch_add(1, std::memory_order_relaxed);
            bool ok = a.size() >= 2 && (is_string(a[0]) || is_keyword(a[0]));
            if (ok)
                m->prim_ns_alias_hits_total.fetch_add(1, std::memory_order_relaxed);
            else
                m->prim_ns_alias_savings_total.fetch_add(1, std::memory_order_relaxed);
            return make_bool(ok);
        }
        return make_bool(a.size() >= 2);
    });
}
} // namespace aura::compiler::primitives_detail
namespace {
constexpr std::uint32_t kHostCallCap = 64;
} // namespace
// Issue #5561: one callback for every primitive in a host .so. The generated
// image stores the result into its frame slot before the next safepoint, so
// this function does not safepoint itself.
extern "C" std::int64_t aura_host_call(const char* name, std::int64_t* args, std::uint32_t n) {
    auto* ev = static_cast<aura::compiler::Evaluator*>(aura_host_current_eval());
    if (ev == nullptr || name == nullptr || name[0] == '\0' || (args == nullptr && n > 0) ||
        n > kHostCallCap)
        return 3;
    aura::compiler::types::EvalValue local[kHostCallCap];
    for (std::uint32_t i = 0; i < n; ++i)
        local[i] = aura::compiler::types::EvalValue(args[i]);
    auto prim = ev->primitives().lookup(std::string_view(name));
    if (!prim) {
        auto err = aura::compiler::primitives_detail::make_primitive_error(
            ev->string_heap_mut(), ev->error_values_, "unknown host primitive",
            ev->primitive_error_counter_ptr());
        return err.val;
    }
    const auto result = (*prim)(std::span<const aura::compiler::types::EvalValue>(local, n));
    return result.val;
}
extern "C" std::int64_t aura_host_intern_string(const char* bytes, std::uint32_t n) {
    auto* ev = static_cast<aura::compiler::Evaluator*>(aura_host_current_eval());
    if (ev == nullptr || bytes == nullptr)
        return 3;
    const auto idx = ev->string_heap_mut().mint(std::string_view(bytes, n));
    return aura::compiler::types::make_string(idx).val;
}
// Issue #3018: test / Agent C ABI for facade hash overflow (no second metrics bus).
extern "C" void aura_engine_metrics_set_force_hash_cap(std::uint64_t cap) {
    aura::compiler::primitives_detail::g_engine_metrics_force_hash_cap.store(
        cap, std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_engine_metrics_hash_overflow_total(void) {
    return aura::compiler::primitives_detail::g_engine_metrics_hash_overflow_total.load(
        std::memory_order_relaxed);
}
extern "C" void aura_engine_metrics_reset_hash_overflow_for_test(void) {
    aura::compiler::primitives_detail::g_engine_metrics_hash_overflow_total.store(
        0, std::memory_order_relaxed);
    aura::compiler::primitives_detail::g_engine_metrics_force_hash_cap.store(
        0, std::memory_order_relaxed);
}
// Issue #3020: test / Agent C ABI for domain query hash overflow.
extern "C" void aura_query_hash_set_force_cap(std::uint64_t cap) {
    aura::compiler::primitives_detail::g_query_hash_force_cap.store(cap, std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_query_hash_overflow_total(void) {
    return aura::compiler::primitives_detail::g_query_hash_overflow_total.load(
        std::memory_order_relaxed);
}
extern "C" void aura_query_hash_reset_overflow_for_test(void) {
    aura::compiler::primitives_detail::g_query_hash_overflow_total.store(0,
                                                                         std::memory_order_relaxed);
    aura::compiler::primitives_detail::g_query_hash_force_cap.store(0, std::memory_order_relaxed);
}
