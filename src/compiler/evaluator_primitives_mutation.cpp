// evaluator_primitives_mutation.cpp — P0 step 31: mutation-count / rollback primitives
// Issue #278: mutation-log:summary observability primitive.
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.

module;
#include "core/scale_constants.hh"

#include "runtime_shared.h"
#include "messaging_bridge.h"
#include "hash_meta.h" // FNV constants (#901)
#include "observability_metrics.h"
#include "security_capabilities.h" // Issue #2201: kEffectMutate gate on compact
#include "primitives_meta.h"       // kPrimSecSandboxed / kPrimSafetyMutates
#include "core/gc_hooks.h"
#include "core/provenance_tracker.hh" // #3792: occupancy stamp resolve (existing/collision-borrow)
#include "core/sandbox.hh"            // #3792: is_strict() consult-regime predicate
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>

module aura.compiler.evaluator;

import std;
#define AURA_HAVE_STD_MODULE 1 // Issue #5269: headers below skip std includes
import aura.core.ast;
import aura.compiler.value;

// Issue #3790: rollback / rollback-since acquire MutationBoundaryGuard
// via mutate_dispatch_try_acquire (same as mutate:*).
#include "compiler/mutate_dispatch.hh"

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;

// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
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
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;

void register_mutation_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #5033: registration order is the original single-function order.
    // One part per responsibility group; every part body is unchanged.
    RegSplitParts::register_mutation_counter_primitives(add, ev);
    RegSplitParts::register_mutation_log_compact_primitive(add, ev);
    RegSplitParts::register_mutation_log_pressure_primitives(add, ev);
    RegSplitParts::register_mutation_history_primitive(add, ev);
    RegSplitParts::register_mutation_rollback_primitives(add, ev);
    RegSplitParts::register_mutation_log_summary_primitive(add, ev);
    RegSplitParts::register_mutation_log_diff_primitive(add, ev);
    RegSplitParts::register_atomic_batch_stats_primitive(add, ev);
    RegSplitParts::register_atomic_batch_sv_stats_primitive(add, ev);
    RegSplitParts::register_atomic_batch_snapshot_stats_primitive(add, ev);

    // typed-mutate-atomic is registered in evaluator_primitives_mutate.cpp
    // (Issue #1415/#1442) — list + varargs forms. Do not re-register here.
}

// Issue #5033: mutation-count and mutation x GC safepoint telemetry.
void RegSplitParts::register_mutation_counter_primitives(PrimRegistrar add, Evaluator& ev) {
    ObservabilityPrims::register_stats_impl("mutation-count", [&ev](const auto&) {
        if (!ev.workspace_flat_)
            return make_int(0);
        return make_int(static_cast<std::int64_t>(ev.workspace_flat_->mutation_count()));
    });

    // Issue #1364: (query:safepoint-mutation-stats) — mutation × GC safepoint telemetry
    ObservabilityPrims::register_stats_impl(
        "query:safepoint-mutation-stats", [&ev](const auto&) -> EvalValue {
            auto* ht = FlatHashTable::create(::aura::scale::kBits16);
            if (!ht)
                return make_void();
            auto put = [&](const char* k, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                auto kidx = ev.string_heap_.mint(k);
                EvalValue key_ev = make_string(kidx);
                EvalValue val_ev = make_int(v);
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                auto hcap = ht->capacity;
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        keys[idx] = key_ev.val;
                        vals[idx] = val_ev.val;
                        ht->size++;
                        return;
                    }
                }
            };
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            put("in-gc-safepoint", aura::gc_hooks::in_gc_safepoint() ? 1 : 0);
            put("mutation-in-safepoint-total",
                m ? static_cast<std::int64_t>(
                        m->mutation_in_safepoint_total.load(std::memory_order_relaxed))
                  : 0);
            // Prefer process-wide fiber counter; also fold CompilerMetrics mirror.
            const auto yield_hooks =
                static_cast<std::int64_t>(aura::gc_hooks::safepoint_yield_on_mutation_total());
            const auto yield_metrics =
                m ? static_cast<std::int64_t>(
                        m->safepoint_yield_on_mutation_total.load(std::memory_order_relaxed))
                  : 0;
            put("safepoint-yield-on-mutation-total",
                yield_hooks > yield_metrics ? yield_hooks : yield_metrics);
            put("safepoint-collision-total",
                m ? static_cast<std::int64_t>(
                        m->safepoint_collision_total.load(std::memory_order_relaxed))
                  : 0);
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

// Issue #5033: mutation-log-compact (#1362/#2201).
void RegSplitParts::register_mutation_log_compact_primitive(PrimRegistrar add, Evaluator& ev) {
    // Issue #1362 / #2201: compact committed mutation log prefix.
    // (mutation-log-compact [keep-recent=1000] [keep-rolledback?=true]) → dropped
    // AC3: capability-gated like mutate ops (kEffectMutate).
    // Agent policy: compact before long composite txns / after N rounds
    // when pressure-flag=1 or pressure-score-bp ≥ 10000.
    add("mutation-log-compact", [&ev](std::span<const EvalValue> a) -> EvalValue {
        using ::aura::compiler::security::kEffectMutate;
        if (!ev.require_effect(kEffectMutate, "mutation-log-compact"))
            return make_int(-1); // denied
        if (!ev.workspace_flat_)
            return make_int(0);
        std::size_t keep_recent = ::aura::scale::kThousand;
        bool keep_rolledback = true;
        if (!a.empty() && is_int(a[0])) {
            auto k = as_int(a[0]);
            keep_recent = k < 0 ? 0 : static_cast<std::size_t>(k);
        }
        if (a.size() >= 2 && is_bool(a[1]))
            keep_rolledback = as_bool(a[1]);
        // Issue #4313: log drop is a FlatAST write. Same Guard as
        // (rollback) / mutate:*. Nested acquire under an outermost
        // Guard stays depth-only. Quota, schedule deny, and read-only
        // return before the log moves.
        if (ev.workspace_read_only_)
            return make_int(-1); // read-only; log untouched
        bool ok = true;
        auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r)
            return make_int(-1); // AdmissionRejected; log untouched
        auto guard = std::move(*guard_r);
        (void)guard;
        const auto before = ev.workspace_flat_->mutation_log_size();
        const auto dropped = ev.workspace_flat_->compact_mutation_log(keep_recent, keep_rolledback);
        const auto after = ev.workspace_flat_->mutation_log_size();
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            // Issue #2201: explicit Agent forced compact signal.
            m->mutation_log_forced_compact_total.fetch_add(1, std::memory_order_relaxed);
            m->mutation_log_last_compact_dropped.store(static_cast<std::uint64_t>(dropped),
                                                       std::memory_order_relaxed);
            auto hw = m->mutation_log_high_water.load(std::memory_order_relaxed);
            while (before > hw &&
                   !m->mutation_log_high_water.compare_exchange_weak(
                       hw, static_cast<std::uint64_t>(before), std::memory_order_relaxed)) {
            }
            const auto soft = m->mutation_log_soft_threshold.load(std::memory_order_relaxed);
            const auto soft_n = soft == 0 ? 5'000ull : soft;
            const auto score =
                soft_n == 0
                    ? 0ull
                    : std::min<std::uint64_t>(
                          10'000ull, (static_cast<std::uint64_t>(after) * 10'000ull) / soft_n);
            m->mutation_log_pressure_score_bp.store(score, std::memory_order_relaxed);
            m->mutation_log_pressure_flag.store(after >= soft_n ? 1 : 0, std::memory_order_relaxed);
        }
        return make_int(static_cast<std::int64_t>(dropped));
    });
    {
        ::aura::compiler::PrimMeta meta{};
        meta.pure = false;
        meta.required_effects = ::aura::compiler::security::kEffectMutate;
        meta.effect_enforced_in_body = true;
        meta.security_level = ::aura::compiler::kPrimSecSandboxed;
        meta.safety_flags = ::aura::compiler::kPrimSafetyMutates;
        meta.category = "security-gated";
        meta.doc = "mutation-log-compact (#1362/#2201); requires Mutate effect";
        ev.primitives().set_meta_for_name("mutation-log-compact", std::move(meta));
    }
}

// Issue #5033: compaction pressure observability hashes.
void RegSplitParts::register_mutation_log_pressure_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #1362 / #2201: compaction + pressure observability hash.
    // Do NOT reuse query:mutation-log-stats — that name is the #553
    // integer sum of atomic-batch + steal/rollback counters.
    // Alias query:mutation-log-pressure for Agent discoverability (#2201).
    auto mutation_log_pressure_stats = [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_flat_)
            return make_void();
        // Capacity power-of-two; #2201 adds pressure keys.
        auto* ht = FlatHashTable::create(64);
        if (!ht)
            return make_void();
        auto put = [&](const char* k, std::int64_t v) {
            std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
            for (const char* p = k; *p; ++p)
                h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
            const auto fp = ::aura::compiler::hash::fingerprint(h);
            auto kidx = ev.string_heap_.mint(k);
            EvalValue key_ev = make_string(kidx);
            EvalValue val_ev = make_int(v);
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            for (std::size_t at = 0; at < hcap; ++at) {
                auto idx = ((h >> 1) + at) & (hcap - 1);
                if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                    meta[idx] = fp;
                    keys[idx] = key_ev.val;
                    vals[idx] = val_ev.val;
                    ht->size++;
                    return;
                }
            }
        };
        auto* flat = ev.workspace_flat_;
        auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
        const auto log_sz = static_cast<std::uint64_t>(flat->mutation_log_size());
        // Live high-water / pressure stamp on every poll (Agent tick).
        std::uint64_t soft_n = 5'000;
        if (m) {
            soft_n = m->mutation_log_soft_threshold.load(std::memory_order_relaxed);
            if (soft_n == 0)
                soft_n = 5'000;
            auto hw = m->mutation_log_high_water.load(std::memory_order_relaxed);
            while (log_sz > hw && !m->mutation_log_high_water.compare_exchange_weak(
                                      hw, log_sz, std::memory_order_relaxed)) {
            }
            const auto score =
                soft_n == 0 ? 0ull
                            : std::min<std::uint64_t>(10'000ull, (log_sz * 10'000ull) / soft_n);
            m->mutation_log_pressure_score_bp.store(score, std::memory_order_relaxed);
            m->mutation_log_pressure_flag.store(log_sz >= soft_n ? 1 : 0,
                                                std::memory_order_relaxed);
        }
        const auto auto_th =
            static_cast<std::int64_t>(aura::ast::FlatAST::kMutationLogAutoCompactThreshold);
        put("log-size", static_cast<std::int64_t>(log_sz));
        put("mutation-log-size", static_cast<std::int64_t>(log_sz));
        put("compacted-records", static_cast<std::int64_t>(flat->mutation_log_compacted_records()));
        put("compact-ops", static_cast<std::int64_t>(flat->mutation_log_compact_ops()));
        put("auto-threshold", auto_th);
        put("guard-compact-threshold", static_cast<std::int64_t>(64 * 1024));
        // Issue #2201 pressure surface
        put("high-water", m ? static_cast<std::int64_t>(
                                  m->mutation_log_high_water.load(std::memory_order_relaxed))
                            : static_cast<std::int64_t>(log_sz));
        put("pressure-score-bp",
            m ? static_cast<std::int64_t>(
                    m->mutation_log_pressure_score_bp.load(std::memory_order_relaxed))
              : 0);
        put("pressure-flag", m ? static_cast<std::int64_t>(
                                     m->mutation_log_pressure_flag.load(std::memory_order_relaxed))
                               : 0);
        put("soft-threshold", static_cast<std::int64_t>(soft_n));
        put("forced-compact-total",
            m ? static_cast<std::int64_t>(
                    m->mutation_log_forced_compact_total.load(std::memory_order_relaxed))
              : 0);
        put("guard-compact-total",
            m ? static_cast<std::int64_t>(
                    m->mutation_log_guard_compact_total.load(std::memory_order_relaxed))
              : 0);
        put("last-compact-dropped",
            m ? static_cast<std::int64_t>(
                    m->mutation_log_last_compact_dropped.load(std::memory_order_relaxed))
              : 0);
        put("last-compact-bytes",
            m ? static_cast<std::int64_t>(
                    m->mutation_log_last_compact_bytes.load(std::memory_order_relaxed))
              : 0);
        put("bytes-saved-total",
            m ? static_cast<std::int64_t>(
                    m->mutation_log_compact_bytes_saved.load(std::memory_order_relaxed))
              : 0);
        put("mutation-log-pressure-wired", 1);
        put("schema", 2201); // lineage 1362 → 2201
        put("schema-1362", 1362);
        put("schema-2201", 2201);
        put("issue-2201", 2201);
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
    };
    ObservabilityPrims::register_stats_impl("query:mutation-log-compact-stats",
                                            mutation_log_pressure_stats);
    // Agent-discoverable alias (issue names mutation-log-pressure).
    ObservabilityPrims::register_stats_impl("query:mutation-log-pressure",
                                            mutation_log_pressure_stats);
}

// Issue #5033: mutation-history (#1054/#3792).
void RegSplitParts::register_mutation_history_primitive(PrimRegistrar add, Evaluator& ev) {
    // Issue #1054: bad-arg and empty-history both return void (list-or-void
    // contract). Never return make_int(0) on bad args (truthy, wrong type).
    ObservabilityPrims::register_stats_impl(
        "mutation-history", [&ev](std::span<const EvalValue> a) {
            if (a.empty() || !is_int(a[0]) || !ev.workspace_flat_)
                return make_void();
            auto node = static_cast<aura::ast::NodeId>(as_int(a[0]));
            auto hist = ev.workspace_flat_->mutation_history(node);
            // Issue #3792: under the consult regime (Strict, or Restricted+MT —
            // same predicate as require_effect_for_node_id #3722), filter rows
            // to the caller's occupancy tenant: a row ships only when its
            // target node is unstamped (caller-stampable, #2056 face) or
            // occupied by the caller. Foreign-occupied mids never cross the
            // production face — closes the cross-tenant mid oracle feeding
            // unguarded (rollback N) (#3722/#3790). Filter-over-deny: Agents
            // keep same-tenant memory. Soft/Off: zero extra (full dump). No
            // new query key (AC4).
            const auto mode = ev.effect_sandbox_mode();
            const bool strict = mode == 2 || ::aura::core::sandbox::is_strict();
            const bool restricted = mode == 1;
            const bool mt = ::aura::core::provenance::hard_capture_tenant_active() ||
                            ::aura::core::provenance::multi_tenant_env_active();
            const bool consult = strict || (restricted && mt);
            const auto caller = ev.capability_tenant_id();
            // #3792: occupancy tenant resolve — same chain as
            // require_effect_for_node_id (existing stamp → #2384 last-hygiene
            // fallback → #3641 same-slot collision borrow). 0 = unset.
            auto occ_tenant = [](aura::ast::NodeId target) -> std::uint64_t {
                auto existing = ::aura::core::provenance::existing_stamp_for_node(
                    static_cast<std::uint32_t>(target));
                if (existing == 0) {
                    const auto& hs = ::aura::core::provenance::g_provenance_tracker().last_hygiene;
                    if (hs.tenant_id != 0 && hs.node_id == static_cast<std::uint32_t>(target))
                        existing = hs.tenant_id;
                }
                if (existing == 0) {
                    const auto occ = ::aura::core::provenance::occupying_stamp_for_node(
                        static_cast<std::uint32_t>(target));
                    if (occ.node_id != 0 && occ.node_id != static_cast<std::uint32_t>(target))
                        existing = occ.tenant_id;
                }
                return existing;
            };
            EvalValue result = make_void();
            for (auto it = hist.rbegin(); it != hist.rend(); ++it) {
                auto& rec = *it;
                if (consult) {
                    const auto occ = occ_tenant(rec.target_node);
                    if (occ != 0 && occ != caller)
                        continue; // #3792: foreign-occupied — mid stays behind the face
                }
                auto sid = static_cast<std::uint64_t>(ev.push_string_heap(std::format(
                    "[{}] {}: {}{}", rec.mutation_id, rec.operator_name, rec.summary,
                    rec.status == aura::ast::MutationStatus::RolledBack ? " [rolled-back]" : "")));
                auto pair_id = ev.pairs_.size();
                ev.pairs_.push_back({make_string(sid), result});
                result = make_pair(pair_id);
            }
            return result;
        });
}

// Issue #5033: rollback / rollback-since (#3722/#3790).
void RegSplitParts::register_mutation_rollback_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #3722: rollback / rollback-since are FlatAST writes — under
    // Restricted/Strict they MUST take the same Mutate + isolation join as
    // mutate:* BEFORE any topology write. Issue #3790: then acquire
    // MutationBoundaryGuard via mutate_dispatch_try_acquire so steal/GC
    // cannot tear mid-restore (same contract as mutate:*). The gate resolves mid → target
    // node and routes through require_effect_for_node_id (the #2942
    // mandated helper): capability check + #2490 auto-isolation + #3415/
    // #3641 occupancy consult fire together, and #2384 stamps the live
    // Mutation-epoch mid onto the SE so denies/allows stay joinable
    // (#2156). Deny → #f / 0 with zero topology change. Soft/Off keeps
    // the require_effect zero-cost short-circuit. No second capability
    // model, no new query key (#3722 AC6).
    add("rollback", [&ev](std::span<const EvalValue> a) {
        using ::aura::compiler::security::kEffectMutate;
        if (a.empty() || !is_int(a[0]) || !ev.workspace_flat_)
            return make_bool(false);
        const auto mid = static_cast<std::uint64_t>(as_int(a[0]));
        const auto& log = ev.workspace_flat_->all_mutations();
        const aura::ast::MutationRecord* rec = nullptr;
        for (const auto& r : log) {
            if (r.mutation_id == mid) {
                rec = &r;
                break;
            }
        }
        if (rec == nullptr)
            return make_bool(false);
        if (rec->target_node == aura::ast::NULL_NODE) {
            // Degenerate record (no node target): capability-only join via
            // on_ref with an unstamped ref — no bare 2-arg literal (#2942).
            aura::ast::FlatAST::StableNodeRef empty_ref{};
            if (!ev.require_effect_on_ref(kEffectMutate, "rollback", empty_ref))
                return make_bool(false);
        } else if (!ev.require_effect_for_node_id(kEffectMutate, "rollback", rec->target_node)) {
            // #3722 AC1/AC2: EffectDeny / IsolationDeny before any write.
            return make_bool(false);
        }
        // Issue #3790: acquire outermost MutationBoundaryGuard before FlatAST
        // restore so concurrent steal/GC cannot observe torn children_/parent_
        // and StableNodeRef gens restamp on exit (same contract as mutate:*).
        // Soft/Off: try_acquire returns inert/no-op Guard (existing Soft face).
        bool ok = true;
        auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r)
            return make_bool(false); // AdmissionRejected / hold SLO
        auto guard = std::move(*guard_r);
        const bool ok_rb = ev.workspace_flat_->rollback(mid);
        if (!ok_rb)
            guard->mark_failed();
        return make_bool(ok_rb);
    });

    add("rollback-since", [&ev](std::span<const EvalValue> a) {
        using ::aura::compiler::security::kEffectMutate;
        if (a.empty() || !is_int(a[0]) || !ev.workspace_flat_)
            return make_int(0);
        const auto since_id = static_cast<std::uint64_t>(as_int(a[0]));
        // Deny-first (#3722 AC2): rollback_since reverts a RANGE — gate
        // every committed record in the revert set BEFORE any write so a
        // foreign mid vetoes the whole batch (no partial undo).
        for (const auto& r : ev.workspace_flat_->all_mutations()) {
            if (r.mutation_id < since_id || r.status != aura::ast::MutationStatus::Committed)
                continue;
            if (r.target_node == aura::ast::NULL_NODE) {
                aura::ast::FlatAST::StableNodeRef empty_ref{};
                if (!ev.require_effect_on_ref(kEffectMutate, "rollback-since", empty_ref))
                    return make_int(0);
            } else if (!ev.require_effect_for_node_id(kEffectMutate, "rollback-since",
                                                      r.target_node)) {
                return make_int(0);
            }
        }
        // Issue #3790: same Guard + restamp contract as (rollback N).
        bool ok = true;
        auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r)
            return make_int(0);
        auto guard = std::move(*guard_r);
        const auto n = ev.workspace_flat_->rollback_since(since_id);
        return make_int(static_cast<std::int64_t>(n));
    });
}

// Issue #5033: mutation-log:summary (#278).
void RegSplitParts::register_mutation_log_summary_primitive(PrimRegistrar add, Evaluator& ev) {
    // (query :mutation-log-summary) — Issue #278: aggregate stats over the
    // workspace mutation log. Returns a hash with:
    //   total                — total mutations recorded
    //   committed            — mutations with status=Committed
    //   rolled-back          — mutations with status=RolledBack
    //   by-operator          — hash {operator_name: count}
    //   last-mutation-id     — highest mutation_id seen
    //   last-operator        — operator_name of the latest mutation ("" if none)
    //   last-target-node     — target_node of the latest mutation (NULL_NODE if none)
    // Returns a void value if no workspace is loaded.
    //
    // This is the FOUNDATION primitive for the #278 Aura-layer
    // mutation observability (lib/std/mutate.aura wraps it as
    // (mutate:summary) + (mutate:by-operator)). Future work:
    // time-window filtering, by-status filtering, large-log
    // streaming for >10k records.
    ev.primitives().add_hidden("qr:mutation-log-summary", [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_flat_)
            return make_void();
        const auto& log = ev.workspace_flat_->all_mutations();
        std::uint64_t total = log.size();
        std::uint64_t committed = 0;
        std::uint64_t rolled_back = 0;
        std::unordered_map<std::string, std::uint64_t, aura::core::TransparentStringHash,
                           std::equal_to<>>
            by_op;
        std::uint64_t last_id = 0;
        std::string last_op;
        aura::ast::NodeId last_target = aura::ast::NULL_NODE;
        for (const auto& rec : log) {
            if (rec.status == aura::ast::MutationStatus::Committed)
                ++committed;
            else
                ++rolled_back;
            ++by_op[rec.operator_name];
            if (rec.mutation_id >= last_id) {
                last_id = rec.mutation_id;
                last_op = rec.operator_name;
                last_target = rec.target_node;
            }
        }
        // Build the inner by-operator hash first.
        // Issue #258: 16-slot capacity (we typically have <10 operator
        // names in a single workspace; reserve some slack).
        auto* op_ht = FlatHashTable::create(::aura::scale::kBits16);
        if (!op_ht)
            return make_void();
        {
            auto meta = op_ht->metadata();
            auto keys = op_ht->keys();
            auto vals = op_ht->values();
            auto cap = op_ht->capacity;
            for (auto& [k, v] : by_op) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (char c : k)
                    h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                auto kidx = ev.string_heap_.mint(k);
                EvalValue key_ev = make_string(kidx);
                bool inserted = false;
                for (std::size_t at = 0; at < cap; ++at) {
                    auto idx = ((h >> 1) + at) & (cap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        keys[idx] = key_ev.val;
                        vals[idx] = make_int(static_cast<std::int64_t>(v)).val;
                        op_ht->size++;
                        inserted = true;
                        break;
                    }
                }
                if (!inserted) {
                    FlatHashTable::destroy(op_ht);
                    return make_void();
                }
            }
        }
        std::size_t op_hidx = 0;
        {
            // Issue #4860: unlocked size()+push_back raced a concurrent publish
            // (double free). Index read, push and stamp are one critical section.
            std::scoped_lock hlock(ev.hash_tables_mutex());
            std::scoped_lock slock(ev.alloc_storage_lock_);
            op_hidx = g_hash_tables.size();
            g_hash_tables.push_back(op_ht);
        }
        EvalValue op_hash_ev = make_hash(op_hidx);

        // Build the outer summary hash.
        // 7 fields → 8-slot capacity is enough.
        auto* ht = FlatHashTable::create(8);
        if (!ht)
            return make_void();
        // Pre-compute the EvalValue for last-operator (string).
        // Push key string first, then value string, so we can
        // build correct key/val EvalValues.
        std::size_t last_op_key_idx = ev.string_heap_.mint("last-operator");
        std::size_t last_op_val_idx = ev.string_heap_.mint(last_op);
        EvalValue last_op_key_ev = make_string(last_op_key_idx);
        EvalValue last_op_val_ev = make_string(last_op_val_idx);

        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"total", make_int(static_cast<std::int64_t>(total))},
            {"committed", make_int(static_cast<std::int64_t>(committed))},
            {"rolled-back", make_int(static_cast<std::int64_t>(rolled_back))},
            {"by-operator", op_hash_ev},
            {"last-mutation-id", make_int(static_cast<std::int64_t>(last_id))},
            {"last-target-node",
             make_int(static_cast<std::int64_t>(static_cast<std::int64_t>(last_target)))},
            // last-operator is special: a string. We re-route via
            // make_string for the value to ensure the correct string
            // heap index is used.
            {"", last_op_val_ev},
        };
        // The last-operator entry uses last_op_key_ev as the key and
        // last_op_val_ev as the value. Replace the placeholder above
        // by inserting it directly.
        {
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto cap = ht->capacity;
            // First insert the 6 integer-typed entries from kv[0..5].
            for (std::size_t i = 0; i < 6; ++i) {
                auto& entry = kv[i];
                const std::string& k = entry.first;
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (char c : k)
                    h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                auto kidx = ev.string_heap_.mint(k);
                EvalValue key_ev = make_string(kidx);
                bool inserted = false;
                for (std::size_t at = 0; at < cap; ++at) {
                    auto idx = ((h >> 1) + at) & (cap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        keys[idx] = key_ev.val;
                        vals[idx] = entry.second.val;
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
            // Then insert the last-operator entry (string-typed value).
            // The key string "last-operator" is already in the heap at
            // last_op_key_idx; we reuse it via last_op_key_ev.
            // Compute fingerprint for "last-operator".
            std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
            for (char c : std::string("last-operator"))
                h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
            const auto fp = ::aura::compiler::hash::fingerprint(h);
            bool inserted = false;
            for (std::size_t at = 0; at < cap; ++at) {
                auto idx = ((h >> 1) + at) & (cap - 1);
                if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                    meta[idx] = fp;
                    keys[idx] = last_op_key_ev.val;
                    vals[idx] = last_op_val_ev.val;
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
    });
}

// Issue #5033: mutation-log:diff (#278 follow-up).
void RegSplitParts::register_mutation_log_diff_primitive(PrimRegistrar add, Evaluator& ev) {
    // Issue #278 follow-up #1: (query :mutation-log-diff from-id to-id) —
    // return a list of MutationRecords with mutation_id in the
    // half-open range [from_id, to_id]. Returns () if from_id > to_id
    // or no records match. from_id = 0 means "from the beginning";
    // to_id = -1 (or any value > max_id) means "to the end".
    //
    // Use case: AI agent debugging "what happened between
    // mutations N and M?" — gets the diff in one call instead
    // of iterating the log manually.
    ev.primitives().add_hidden(
        "qr:mutation-log-diff", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (!ev.workspace_flat_)
                return make_void();
            if (a.size() != 2 || !is_int(a[0]) || !is_int(a[1]))
                return make_void();
            auto from_id = static_cast<std::uint64_t>(as_int(a[0]));
            auto to_id_raw = static_cast<std::int64_t>(as_int(a[1]));
            // -1 (or any negative) means "to the end".
            const auto& log = ev.workspace_flat_->all_mutations();
            std::uint64_t max_id = log.empty() ? 0 : log.back().mutation_id;
            std::uint64_t to_id = (to_id_raw < 0) ? max_id : static_cast<std::uint64_t>(to_id_raw);
            if (from_id > to_id)
                return make_void();
            EvalValue result = make_void();
            std::vector<EvalValue> entries;
            for (const auto& rec : log) {
                if (rec.mutation_id < from_id)
                    continue;
                if (rec.mutation_id > to_id)
                    break;
                // Each entry is a hash with the key fields
                // (mutation_id, operator, target_node, status, summary).
                // Push the key + value strings first.
                std::string op_str = rec.operator_name;
                std::string sum_str = rec.summary;
                std::size_t op_idx = ev.string_heap_.mint(op_str);
                std::size_t sum_idx = ev.string_heap_.mint(sum_str);
                std::size_t k_id = ev.string_heap_.mint("mutation-id");
                std::size_t k_op = ev.string_heap_.mint("operator");
                std::size_t k_tgt = ev.string_heap_.mint("target-node");
                std::size_t k_st = ev.string_heap_.mint("status");
                std::size_t k_sum = ev.string_heap_.mint("summary");
                // 8-slot capacity is enough for 5 fields.
                auto* ht = FlatHashTable::create(8);
                if (!ht)
                    continue;
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"mutation-id", make_int(static_cast<std::int64_t>(rec.mutation_id))},
                    {"operator", make_string(op_idx)},
                    {"target-node", make_int(static_cast<std::int64_t>(rec.target_node))},
                    {"status", make_int(static_cast<std::int64_t>(
                                   rec.status == aura::ast::MutationStatus::Committed ? 1 : 0))},
                    {"summary", make_string(sum_idx)},
                };
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                auto cap = ht->capacity;
                bool ok = true;
                for (auto& [k, v] : kv) {
                    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                    for (char c : k)
                        h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
                    const auto fp = ::aura::compiler::hash::fingerprint(h);
                    EvalValue key_ev = make_string(k == "mutation-id"   ? k_id
                                                   : k == "operator"    ? k_op
                                                   : k == "target-node" ? k_tgt
                                                   : k == "status"      ? k_st
                                                                        : k_sum);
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
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    FlatHashTable::destroy(ht);
                    continue;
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
                entries.push_back(make_hash(hidx));
            }
            for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
                auto cons_pair = ev.pairs_.size();
                ev.pairs_.push_back({*it, result});
                result = make_pair(cons_pair);
            }
            return result;
        });
}

// Issue #5033: query:atomic-batch-stats-hash (#622).
void RegSplitParts::register_atomic_batch_stats_primitive(PrimRegistrar add, Evaluator& ev) {
    // Issue #622: high-level Aura primitives for atomic / batched
    // mutates. **IMPORTANT — discovery before this PR:
    // (mutate :atomic-batch ops-list "summary") already exists
    // (#192 / #213, evaluator_primitives_mutate.cpp:2645) and
    // provides a list-call form. Likewise, (atomic-batch:stats)
    // (#192, evaluator_primitives_observability.cpp:1586) and
    // (query:atomic-batch-stats) (#437, evaluator_primitives_
    // compile.cpp:2098) and (query:atomic-batch-rollback-stats)
    // (#529, evaluator_primitives_query.cpp:3772) already cover
    // the observability surface. So instead of duplicating
    // primitives with split-name forms (mutate:atomic-begin/
    // commit/rollback) and a duplicate query:atomic-batch-stats
    // hash, **#622 ships one new Aura primitive** — a
    // structured-hash companion to the existing flat-int
    // (query:atomic-batch-stats) from #437 — that surfaces
    // per-batch runtime state (active flag, current batch's
    // suppressed-bumps count) that's NOT in either
    // (atomic-batch:stats) or (query:atomic-batch-stats).
    //
    // The remaining #622 AC2 (Guard nesting-depth + per-batch
    // impact_nodes + rollback_success_rate) + AC4 (in-batch
    // StableRef refresh) are invasive Guard-internal / observability
    // changes that need benchmarking + perf regression coverage
    // alongside the MutateBoundary stack work in #619 — separate
    // follow-ups.

    // (query:atomic-batch-stats-hash) — Agent-discoverable
    // structured companion to (query:atomic-batch-stats) (which
    // returns an int). 4-field hash:
    //   - active                    bool: is a batch in progress?
    //                                 FlatAST::atomic_batch_active()
    //   - commits-total             lifetime # of successful
    //                                 commits (atomic_batch_commits_)
    //   - bumps-saved-last-batch    # of suppressed gen bumps
    //                                 in the most recent batch
    //                                 (atomic_batch_bumps_saved_,
    //                                 reset on each begin)
    //   - schema == 622             sentinel for Agent drift
    //                                 detection (mirrors #618's
    //                                 sentinel + #620's + #621's)
    //
    // Note: (atomic-batch:stats) from #192 already exposes
    // batch-count / ops-total / rollback-count / ops-per-batch
    // / bumps-saved-total. The fields above complement that
    // observability surface with the per-batch runtime state
    // (which batch is currently open, how much bumps the current
    // batch would emit if committed).
    ObservabilityPrims::register_stats_impl(
        "query:atomic-batch-stats-hash", [&ev](const auto&) -> EvalValue {
            std::uint64_t commits = 0;
            std::uint64_t bumps_saved = 0;
            bool active = false;
            if (ev.workspace_flat_) {
                commits = ev.workspace_flat_->atomic_batch_commits();
                bumps_saved = ev.workspace_flat_->atomic_batch_bumps_saved();
                active = ev.workspace_flat_->atomic_batch_active();
            }
            // Issue #1878 / #1893 / #1899 / #1913: capacity 64 for atomicity +
            // metadata + dispatch + index-sync inventory fields.
            auto* ht = FlatHashTable::create(::aura::scale::kBits64);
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
            insert_kv("active", active ? 1 : 0);
            insert_kv("commits-total", static_cast<std::int64_t>(commits));
            insert_kv("bumps-saved-last-batch", static_cast<std::int64_t>(bumps_saved));
            insert_kv("schema", 622); // #622 base; #1878/#1893/#1899 extend via schema-* keys
            // Issue #1878: fold atomicity-mode into existing stats-hash
            // (no new query:* name — primitive freeze). 1 = strong default.
            insert_kv("atomicity-mode", 1);
            insert_kv("weak-atomicity-used",
                      static_cast<std::int64_t>(ev.atomic_batch_weak_atomicity_used_total()));
            insert_kv("strong-atomicity-commits",
                      static_cast<std::int64_t>(ev.atomic_batch_strong_atomicity_commits_total()));
            insert_kv("tenant-isolation-denials",
                      static_cast<std::int64_t>(ev.atomic_batch_tenant_isolation_denials_total()));
            (insert_kv("schema-1878", 1878),
             insert_kv("schema-tenant-isolation-denials-compat", 1878));
            // Issue #3301: batch-level MacroIntroduced fail-closed denials
            // (bumped at batch entry when a target node is MacroIntroduced
            // and no :allow-macro? / global opt-out applies). Additive key;
            // Soft/Off stays 0 because the batch audit is production-gated.
            insert_kv("hygiene-violations",
                      static_cast<std::int64_t>(ev.atomic_batch_hygiene_violations_total()));
            (insert_kv("schema-3301", 3301), insert_kv("schema-hygiene-violations-compat", 3301));
            // Issue #1893: marker/provenance/dirty metadata snapshot/restore.
            std::int64_t meta_cap = 0, meta_rest = 0;
            if (ev.workspace_flat_) {
                meta_cap = static_cast<std::int64_t>(
                    ev.workspace_flat_->atomic_batch_metadata_captured_total());
                meta_rest = static_cast<std::int64_t>(
                    ev.workspace_flat_->atomic_batch_metadata_restored_total());
            }
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                meta_cap = static_cast<std::int64_t>(std::max(
                    static_cast<std::uint64_t>(meta_cap),
                    m->atomic_batch_metadata_captured_total.load(std::memory_order_relaxed)));
                meta_rest = static_cast<std::int64_t>(std::max(
                    static_cast<std::uint64_t>(meta_rest),
                    m->atomic_batch_metadata_restored_total.load(std::memory_order_relaxed)));
            }
            insert_kv("metadata-captured-total", meta_cap);
            insert_kv("metadata-restored-total", meta_rest);
            insert_kv("atomic_batch_metadata_restored_total", meta_rest);
            insert_kv("metadata-snapshot-wired", 1);
            insert_kv("flatast-copy-metadata-wired", 1);
            (insert_kv("schema-1893", 1893),
             insert_kv("schema-flatast-copy-metadata-wired-compat", 1893));
            // Issue #1899 Option A close-out: data-driven lockless table
            // (13 ops) + STRONG default + no inter-op yield in batch loop.
            // Keep atomicity-mode=1 (strong). Append-only table size is the
            // extensibility contract (was brittle if/else).
            insert_kv("dispatch-table-size", 13);
            insert_kv("dispatch-table-data-driven", 1);
            insert_kv("strong-atomicity-default", 1);
            insert_kv("no-inter-op-yield", 1);
            insert_kv("lockless-ops-covered", 13);
            (insert_kv("schema-1899", 1899), insert_kv("schema-lockless-ops-covered-compat", 1899));
            // Issue #1913: atomic-batch ↔ tag_arity_index / query:pattern E2E.
            // Prefer existing stats-hash (no new public primitive name).
            std::int64_t idx_sync =
                static_cast<std::int64_t>(ev.get_atomic_batch_index_sync_hits());
            std::int64_t idx_skip =
                static_cast<std::int64_t>(ev.get_atomic_batch_index_rebuild_skipped());
            std::int64_t idx_full =
                static_cast<std::int64_t>(ev.get_atomic_batch_index_full_rebuilds());
            std::int64_t idx_calls =
                static_cast<std::int64_t>(ev.get_atomic_batch_index_sync_calls());
            std::int64_t pat_lat =
                static_cast<std::int64_t>(ev.get_pattern_query_after_batch_latency_us_max());
            std::int64_t pat_samples = 0;
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                idx_sync = static_cast<std::int64_t>(
                    std::max(static_cast<std::uint64_t>(idx_sync),
                             m->atomic_batch_index_sync_hits.load(std::memory_order_relaxed)));
                idx_skip = static_cast<std::int64_t>(std::max(
                    static_cast<std::uint64_t>(idx_skip),
                    m->atomic_batch_index_rebuild_skipped.load(std::memory_order_relaxed)));
                idx_full = static_cast<std::int64_t>(
                    std::max(static_cast<std::uint64_t>(idx_full),
                             m->atomic_batch_index_full_rebuilds.load(std::memory_order_relaxed)));
                idx_calls = static_cast<std::int64_t>(
                    std::max(static_cast<std::uint64_t>(idx_calls),
                             m->atomic_batch_index_sync_calls.load(std::memory_order_relaxed)));
                pat_lat = static_cast<std::int64_t>(std::max(
                    static_cast<std::uint64_t>(pat_lat),
                    m->pattern_query_after_batch_latency_us_max.load(std::memory_order_relaxed)));
                pat_samples = static_cast<std::int64_t>(
                    m->pattern_query_after_batch_samples.load(std::memory_order_relaxed));
            }
            insert_kv("atomic_batch_index_sync_hits", idx_sync);
            insert_kv("atomic-batch-index-sync-hits", idx_sync);
            insert_kv("atomic_batch_index_rebuild_skipped", idx_skip);
            insert_kv("atomic-batch-index-rebuild-skipped", idx_skip);
            insert_kv("atomic_batch_index_full_rebuilds", idx_full);
            insert_kv("atomic-batch-index-full-rebuilds", idx_full);
            insert_kv("atomic_batch_index_sync_calls", idx_calls);
            insert_kv("pattern_query_after_batch_latency", pat_lat);
            insert_kv("pattern-query-after-batch-latency", pat_lat);
            insert_kv("pattern_query_after_batch_latency_us", pat_lat);
            insert_kv("pattern-query-after-batch-samples", pat_samples);
            insert_kv("sync-query-index-default",
                      ev.atomic_batch_sync_query_index_default() ? 1 : 0);
            insert_kv("index-sync-wired", 1);
            insert_kv("dirty-fraction-policy-wired", 1);
            (insert_kv("schema-1913", 1913),
             insert_kv("schema-dirty-fraction-policy-wired-compat", 1913));
            insert_kv("issue", 1913);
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

// Issue #5033: query:atomic-batch-sv-stats-hash (#632).
void RegSplitParts::register_atomic_batch_sv_stats_primitive(PrimRegistrar add, Evaluator& ev) {
    // Issue #632: query:atomic-batch-sv-stats-hash — Agent-
    // discoverable structured SV-specific observability dashboard
    // for the atomic batch layer. Companion / extension of the
    // existing query:atomic-batch-stats-hash (#622, 4-field
    // generic) + query:atomic-batch-rollback-stats (#529) +
    // atomic-batch:stats (#192, 5-field). Specifically covers
    // AC4 from the issue body.
    //
    // Fields (5):
    //   - active-sv-batches          synthetic: same as
    //                                (query:atomic-batch-stats-hash
    //                                active) today — 0/1. Marked
    //                                -sv- to signal the Agent that
    //                                once AC2+AC3 wire-up lands
    //                                this field will track SV-
    //                                tagged batches independently
    //                                of generic batches.
    //   - suppressed-bumps-on-sv    synthetic: bumps-saved-last-
    //                                batch from existing #622
    //                                counter (the per-batch bump
    //                                count). Marked -sv- similarly
    //                                with future split pending.
    //   - rollback-success-sv       new atomic_batch_sv_rollback_
    //                                total counter (foundation for
    //                                AC2 — Guard aggregates a
    //                                single rollback entry per SV
    //                                batch abort).
    //   - batch-impact-sv-nodes      new atomic_batch_sv_impact_
    //                                nodes_total counter (foundation
    //                                for AC3 — per-batch SV
    //                                node-count aggregator).
    //   - schema == 632              sentinel for Agent drift
    //                                detection (mirrors #618+
    //                                #620+#621+#622+#623+#624+
    //                                #625+#626+#630+#631 sentinels).
    //
    // Discovery before this PR (no duplication): the atomic batch
    // infrastructure exists in flat via
    // begin_atomic_batch / commit_atomic_batch /
    // rollback_atomic_batch + atomic_batch_commits +
    // atomic_batch_active + atomic_batch_bumps_saved (added by
    // #250/#255/#622); observability primitives `atomic-batch:stats`
    // (#192, 5-field) + `query:atomic-batch-stats` (#437, int) +
    // `query:atomic-batch-stats-hash` (#622, 4-field structured) +
    // `query:atomic-batch-rollback-stats` (#529, int-sum). What
    // AC4 specifies by **exact name + fields** —
    // `query:atomic-batch-sv-stats` with
    // {active_sv_batches, suppressed_bumps_on_sv,
    // rollback_success_sv, batch_impact_sv_nodes} — was not
    // shipped. So #632 ships ONE new Aura primitive + 2 new
    // atomics that are foundation scaffolding for the future AC2
    // + AC3 enforcement work.
    //
    // The remaining #632 AC1 + AC2 + AC3 work (high-level
    // atomic-batch SV mutate primitive, Guard nesting-depth +
    // suppressed-bump-count tracking inside, StableNodeRef
    // auto-refresh on capture with suppressed-gen awareness for
    // SV nodes) is invasive C++ + hot-path EDA + Guard-internal
    // work that needs benchmarking + perf regression coverage —
    // separate follow-ups.
    ObservabilityPrims::register_stats_impl(
        "query:atomic-batch-sv-stats-hash", [&ev](const auto&) -> EvalValue {
            std::uint64_t commits = 0;
            std::uint64_t bumps_saved = 0;
            bool active = false;
            if (ev.workspace_flat_) {
                commits = ev.workspace_flat_->atomic_batch_commits();
                bumps_saved = ev.workspace_flat_->atomic_batch_bumps_saved();
                active = ev.workspace_flat_->atomic_batch_active();
            }
            const std::uint64_t rollback_sv =
                ev.compiler_metrics()
                    ? static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics())
                          ->atomic_batch_sv_rollback_total.load(std::memory_order_relaxed)
                    : 0;
            const std::uint64_t impact_sv =
                ev.compiler_metrics()
                    ? static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics())
                          ->atomic_batch_sv_impact_nodes_total.load(std::memory_order_relaxed)
                    : 0;
            auto* ht = FlatHashTable::create(8);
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
            insert_kv("active-sv-batches", active ? 1 : 0);
            insert_kv("suppressed-bumps-on-sv", static_cast<std::int64_t>(bumps_saved));
            insert_kv("rollback-success-sv", static_cast<std::int64_t>(rollback_sv));
            insert_kv("batch-impact-sv-nodes", static_cast<std::int64_t>(impact_sv));
            insert_kv("schema", 632);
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

// Issue #5033: query:atomic-batch-snapshot-stats-hash (#737).
void RegSplitParts::register_atomic_batch_snapshot_stats_primitive(PrimRegistrar add,
                                                                   Evaluator& ev) {
    // Issue #737: query:atomic-batch-snapshot-stats-hash — end-to-end
    // atomic batch + snapshot + StableNodeRef pinning observability
    // for multi-round AI Agent edit loops. Complements #622 (per-
    // batch runtime state) and #529 (rollback stats).
    //
    // Fields (7):
    //   - batch-commits              Evaluator atomic_batch_domain_.count
    //   - rollback-triggers        Evaluator atomic_batch_domain_.rollbacks
    //   - pinned-refs-last-batch     current pinned ref set size
    //   - pinned-refs-total          lifetime pinned ref captures
    //   - snapshot-captures          batches that took :snapshot?
    //   - snapshot-rollbacks         ast:restore on batch failure
    //   - suppressed-bumps-total     atomic_batch_domain_.bumps_saved_total
    //   - schema == 737
    ObservabilityPrims::register_stats_impl(
        "query:atomic-batch-snapshot-stats-hash", [&ev](const auto&) -> EvalValue {
            auto* ht = FlatHashTable::create(::aura::scale::kBits16);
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
            insert_kv("batch-commits", static_cast<std::int64_t>(ev.atomic_batch_count()));
            insert_kv("rollback-triggers", static_cast<std::int64_t>(ev.atomic_batch_rollbacks()));
            insert_kv("pinned-refs-last-batch",
                      static_cast<std::int64_t>(ev.atomic_batch_pinned_ref_count()));
            insert_kv("pinned-refs-total",
                      static_cast<std::int64_t>(ev.atomic_batch_pinned_refs_total()));
            insert_kv("snapshot-captures",
                      static_cast<std::int64_t>(ev.atomic_batch_snapshot_captures()));
            insert_kv("snapshot-rollbacks",
                      static_cast<std::int64_t>(ev.atomic_batch_snapshot_rollbacks()));
            insert_kv("suppressed-bumps-total",
                      static_cast<std::int64_t>(ev.atomic_batch_bumps_saved_total()));
            insert_kv("schema", 737);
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

} // namespace aura::compiler::primitives_detail
