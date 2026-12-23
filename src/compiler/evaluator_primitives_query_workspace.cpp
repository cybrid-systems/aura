// evaluator_primitives_query_workspace.cpp — P0 step 9: workspace AST query primitives
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.

module;
#include "core/scale_constants.hh"
#include "compiler/locked_string_heap.hh" // Issue #4543

#include "runtime_shared.h"
#include "hash_meta.h" // FNV constants (#901)
#include "observability_metrics.h"
#include "core/workspace_epoch.hh"    // Issue #2192 QueryEpoch + #2933 QueryResult
#include "core/provenance_tracker.hh" // Issue #2960: query_stable_ref_stamped counters
#include "serve/fiber.h"              // Issue #1630: aura_fiber_current_id for query:stable-ref
#include "typed_mutation_audit.h"     // Issue #1892: hygiene skip audit trail
#include "reflect/node_tag_names.hh"  // Issue #4345: shared NodeTag names
#include "core/ownership.hh"          // Issue #4936: NoCopy
#include "core/lifetime_pin.hh"       // GENERAL_OBJECT_PIN_EXEMPT (#2709)

module aura.compiler.evaluator;

import std;
#define AURA_HAVE_STD_MODULE 1 // Issue #5269: headers below skip std includes
import aura.core.ast;
import aura.core.type;
import aura.core.mutation;
import aura.core.lifetime_pin; // Issue #2363: GeneralObjectPin adopt on intermediate create
import aura.compiler.value;
import aura.compiler.matcher;
import aura.parser.parser;

// Issue #3424: schema-2 QueryResult hash → node identity (shared with mutate).
#include "compiler/query_result_decode.hh"

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using MakeErrorVal = std::function<EvalValue(const std::string&, const std::string&)>;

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
using types::make_int_or_promote;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;

struct WorkspaceQueryState {
    std::shared_mutex& workspace_mtx;
    aura::ast::FlatAST*& workspace_flat;
    aura::ast::StringPool*& workspace_pool;
    void*& type_registry;
    std::vector<std::string>& keyword_table;
    PairHeap& pairs;
    ::aura::compiler::LockedStringHeap& string_heap;
    aura::ast::ASTArena*& temp_arena;
    std::unordered_map<std::uint64_t, std::vector<aura::ast::NodeId>>& tag_arity_index;
    // Issue #371: pair with tag_arity_index_mtx_ on Evaluator.
    // query:pattern's fast path acquires a shared_lock around
    // the `find` + bucket iteration; build / sync / invalidate
    // take unique_lock internally (paired).
    std::shared_mutex& tag_arity_index_mtx;
    std::function<aura::ast::StringPool*()> canonical_pool;
    std::function<void()> build_tag_arity_index;
    // Issue #4431: query-result spines share the evaluator pair heap.
    Evaluator& ev;

    // Stamp at the push so a foreign set-car! hits the #4298 mismatch arm.
    // Cells this helper never sees may stay record 0.
    void push_stamped_pair(Pair cell) const {
        const auto pid = pairs.size();
        pairs.push_back(std::move(cell));
        ev.note_inrange_pair_mint(pid);
    }
};

// Issue #3354: shared query skip face with mutate default-reject
// (reject_structural_macro_hygiene). include_kw true if
// :include-macro-introduced / :allow-macro-introduced / :allow-macro?
// already parsed. Global hygiene:set-allow-macro-mutate! and
// :allow-macro? (mutate keyword) both unlock. Soft extra parse is
// skipped when include_kw or the global flag is already true.
[[nodiscard]] inline bool
query_hygiene_allow_macro(Evaluator& ev, std::span<const types::EvalValue> args, bool include_kw) {
    if (include_kw)
        return true;
    if (ev.get_allow_macro_mutate())
        return true;
    return ev.parse_allow_macro_opt_out(args);
}

// Issue #3175: diagnostic / low-frequency query: names stay compiled
// but are not registered. SlimSurface scans add() only.
template <typename... Ts> void sink_query_prim(std::string_view name, Ts&&...) {
    (void)name;
}

// Issue #3103: hoisted out of the query:pattern lambda (nested function
// definitions are not C++ — GCC 16 -Wtemplate-body / -Werror rejects them).
// Returns false if any match fails the Agent export torn/budget gate
// (Issue #3198). Caller must not publish a durable QueryResult hash.
static bool
stamp_query_result_full_provenance(aura::core::QueryResult& qr, Evaluator& ev,
                                   const aura::ast::FlatAST& flat,
                                   aura::ast::FlatAST::StableNodeRef& scratch_ref) noexcept {
    if (qr.match_count == 0)
        return true;
    for (std::size_t i = 0; i < qr.match_count; ++i) {
        const auto nid = qr.matches[i].node_id;
        // Issue #4162: refuse free/ghost orphan slots (#1299/#1300 —
        // tag_ survives the free; live-node face). Fail-closed.
        if (!flat.is_live_node(static_cast<aura::ast::NodeId>(nid)))
            return false;
        // Issue #3198: do not layout-stamp a lagging gen into schema-2.
        if (!ev.allow_query_stable_ref_export(nid))
            return false;
        scratch_ref = ev.make_stamped_ref(nid);
        // Issue #3230: do not paint a pre-mutate observed gen onto the
        // stamped layout (durable QueryResult would look green).
        ev.stamp_query_stable_ref_export(scratch_ref);
        if (scratch_ref.id == aura::ast::NULL_NODE)
            return false;
        // Issue #3695: packed match gen is node_gen_, not workspace generation_.
        qr.matches[i].generation = scratch_ref.gen;
        // Issue #3990: copy wrap/cow at StableNodeRef width (no uint16
        // truncate). After wrap_epoch passes 65535 a held QueryResult
        // must not alias captured 0 against live 65536.
        qr.matches[i].wrap_epoch = scratch_ref.wrap_epoch;
        qr.matches[i].cow_epoch_at_capture = scratch_ref.cow_epoch_at_capture;
        qr.matches[i].tenant_id = static_cast<std::uint32_t>(scratch_ref.tenant_id);
        qr.matches[i].fiber_id = scratch_ref.fiber_id;
        // Issue #3660 / #3696: do not store current_mutation_epoch() in
        // uint32 mutation_id_at_capture (truncation can fake Fresh). Match
        // wrap/gen + occupancy are the freshness authority. Leave the
        // field 0; production hash omits the Agent-facing key.
        qr.matches[i].mutation_id_at_capture = 0;
        qr.matches[i].boundary_pinned = 0;
        // Issue #3231: schema-2 marker even if wrap/tenant/fiber/cow/mid
        // are still 0 (single-tenant never-wrapped production).
        qr.matches[i].reserved = aura::compiler::typed_audit::production_defaults_active()
                                     ? aura::core::kQueryResultMatchSchema2Prod
                                     : aura::core::kQueryResultMatchSchema2;
    }
    aura::core::note_query_result_full_provenance();
    return true;
}

// Issue #3424: SSOT is query_result_decode.hh (shared with mutate).
// Predecessor freshness consults still cited here so #3196/#3231/#3311
// linters keep grepping this TU (body lives in the header).
static aura::core::QueryResultFreshness
query_result_is_fresh_with_refs(const aura::core::QueryResult& qr, const aura::ast::FlatAST& flat,
                                std::uint64_t current_tenant_id,
                                std::uint64_t current_fiber_id) noexcept {
    // Issue #3196: nested_authority_gap() — held QueryResult is not
    // fresh until outermost triad (Soft never sets the face).
    // Issue #3451 / #3989: production leftover-unless-eager →
    // note_query_result_stale() + StaleByEpoch on leftover (eager cone
    // stays Fresh; last_query_epoch still uses #3041 poison).
    // Issue #3231: note_query_result_full_provenance_tenant_mismatch on
    // production schema-2 fail-closed tenant mismatch.
    // Issue #3311: hard && qr.matches[0].reserved != aura::core::kQueryResultMatchSchema2Prod
    // → SoftOnlyNoProvenance; note_query_result_full_provenance_stale().
    return aura::compiler::query_result_decode::query_result_is_fresh_with_refs(
        qr, flat, current_tenant_id, current_fiber_id);
}

// --- Issue #5031: register_workspace_query_primitives phases -----------------
// The single registration body outgrew the 300-line ceiling. Every phase below
// is one responsibility family; register_workspace_query_primitives keeps the
// ordered delegation so registration order, primitive names, effect checks and
// lambda capture lifetimes are unchanged. The shared prelude closures are built
// once into WorkspaceQueryPrims and copied into each registered PrimFn exactly
// like the original per-lambda captures.
struct BeginWorkspaceQueryEpochFn {
    std::function<aura::core::QueryEpoch(aura::ast::FlatAST*, std::uint32_t)> impl;
    aura::core::QueryEpoch operator()(aura::ast::FlatAST* flat,
                                      std::uint32_t workspace_id = 0) const {
        return impl(flat, workspace_id);
    }
};

struct EndWorkspaceQueryEpochMaybeResultFn {
    std::function<EvalValue(const aura::core::QueryEpoch&, aura::ast::FlatAST*, EvalValue, bool,
                            bool)>
        impl;
    EvalValue operator()(const aura::core::QueryEpoch& start, aura::ast::FlatAST* flat,
                         EvalValue ok, bool as_query_result, bool pinned = false) const {
        return impl(start, flat, ok, as_query_result, pinned);
    }
};

using StableNodeRef = aura::ast::FlatAST::StableNodeRef;

struct WorkspaceQueryPrims {
    WorkspaceQueryPrims(WorkspaceQueryState state, MakeErrorVal err_fn, Evaluator& evaluator,
                        std::shared_ptr<std::unordered_map<std::string, PrimFn>> impls)
        : ws(std::move(state))
        , mev(std::move(err_fn))
        , ev(evaluator)
        , q_impls(std::move(impls)) {}

    WorkspaceQueryState ws;
    MakeErrorVal mev;
    Evaluator& ev;
    std::shared_ptr<std::unordered_map<std::string, PrimFn>> q_impls;
    BeginWorkspaceQueryEpochFn begin_query_epoch;
    std::function<EvalValue(const aura::core::QueryEpoch&, aura::ast::FlatAST*, EvalValue)>
        end_query_epoch;
    std::function<EvalValue(const aura::core::QueryEpoch&, EvalValue, bool)> make_query_result_hash;
    EndWorkspaceQueryEpochMaybeResultFn end_query_epoch_maybe_result;
    std::function<std::optional<aura::ast::FlatAST::StableNodeRef>(const EvalValue&)>
        unpack_query_stable_ref;
    std::function<EvalValue(std::span<const EvalValue>, const char*, bool*, aura::ast::NodeId&)>
        resolve_query_node_arg;
};

// Issue #5031: QueryEpoch + safe-span pin prelude closures.
void build_workspace_query_epoch_prims(WorkspaceQueryPrims& P) {
    auto& mev = P.mev;
    auto& ev = P.ev;
    // Issue #2192: QueryEpoch helpers for primary workspace queries.
    // Capture under shared_lock (caller holds); finish re-checks before return.
    auto begin_query_epoch = [](aura::ast::FlatAST* flat,
                                std::uint32_t workspace_id = 0) -> aura::core::QueryEpoch {
        const auto gen = flat ? static_cast<std::uint64_t>(flat->generation())
                              : aura::core::kWorkspaceEpochUnset;
        // Issue #4315: a caller that does not pass a layer id gets the
        // flat's set-code install id (0 when this flat was not published
        // by production set-code). The schema-2 hash key is workspace-id.
        if (workspace_id == 0 && flat != nullptr)
            workspace_id = flat->install_id();
        return aura::core::capture_query_epoch(gen, workspace_id);
    };
    P.begin_query_epoch.impl = begin_query_epoch;
    auto end_query_epoch = [&mev](const aura::core::QueryEpoch& start, aura::ast::FlatAST* flat,
                                  EvalValue ok) -> EvalValue {
        const auto gen = flat ? static_cast<std::uint64_t>(flat->generation())
                              : aura::core::kWorkspaceEpochUnset;
        if (!aura::core::finish_query_epoch(start, gen))
            return mev("query-epoch-stale",
                       "workspace advanced during query (QueryEpoch strict mode; "
                       "see engine:metrics \"query:query-epoch-stats\")");
        return ok;
    };
    P.end_query_epoch = end_query_epoch;
}

// Issue #5031: safe-span pin prelude closure.
// Issue #2989: production query children default is SafePCVSpan
// (children_columnar). Bans raw children() / NodeView.children on the
// hot path so a concurrent mutate COW cannot UAF a long-running reader.
// Issue #3397: production Agent query export must not return the
// TLS-pinned stable children view (TLS pin valid only until next
// same-thread call — UAF across Guard).
// Issue #3328: production re-use face — pcv_span_for_agent_export
// force_refresh on fingerprint mismatch so query:children /
// query:children-stable never walk a stale COW frozen view.
// Soft: helper is identity (AC2 zero extra).
// Issue #3829: children_columnar stamps across-Guard fingerprint so
// has_fingerprint() gates (and export refresh) are live on dense spans.
[[nodiscard]] auto make_pin_query_children(Evaluator& ev) {
    return [&ev](aura::ast::FlatAST& flat, aura::ast::NodeId id) {
        ev.bump_query_safe_span_pin();
        auto kids = flat.children_columnar(id);
        kids = flat.pcv_span_for_agent_export(
            kids, id, aura::compiler::typed_audit::production_defaults_active());
        return kids;
    };
}

// Issue #5031: QueryResult hash packer prelude closure.
void build_workspace_query_result_hash_prims(WorkspaceQueryPrims& P) {
    // GENERAL_OBJECT_PIN_EXEMPT: query-result-hash
    // The only allocation-shaped token in this packer is the #3449 OOM error
    // text; it allocates a FlatHashTable, never a densify-tracked arena
    // object, so there is no GeneralObjectPin owner to wire here.
    GENERAL_OBJECT_PIN_EXEMPT("query-result-hash");
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;

    // Issue #2933: wrap a bare match list into a first-class QueryResult
    // hash (schema-2933). Opt-in via :as-query-result / :query-result #t.
    // Default (no keyword) remains the bare list (AC2 Soft regression).
    // Issue #3449: production_defaults_active() ignores the opt-in — always
    // schema-2 (or structured reject). :as-query-result #f is not a
    // layout-only escape. Soft still uses this default bare list.
    // Capture `ws` by value (struct-of-refs); do NOT capture &ws.
    auto make_query_result_hash = [ws, mev, &ev](const aura::core::QueryEpoch& epoch,
                                                 EvalValue matches, bool pinned) -> EvalValue {
        auto* ht = FlatHashTable::create(::aura::scale::kBits32);
        if (!ht) {
            // Issue #3449: production must not fall back to a green bare
            // list (layout-only Agent-memory escape). Soft keeps the
            // historical OOM fallback.
            if (aura::compiler::typed_audit::production_defaults_active())
                return mev("query-result-layout-only", "production QueryResult hash alloc failed; "
                                                       "layout-only list is not Agent memory "
                                                       "(Issue #3449 / #3231)");
            return matches;
        }
        auto meta = ht->metadata();
        auto keys = ht->keys();
        auto vals = ht->values();
        auto hcap = ht->capacity;
        auto insert_kv = [&](const char* k_str, EvalValue v) {
            std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
            for (const char* p = k_str; *p; ++p)
                h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
            const auto fp = ::aura::compiler::hash::fingerprint(h);
            for (std::size_t at = 0; at < hcap; ++at) {
                auto i = ((h >> 1) + at) & (hcap - 1);
                if (meta[i] == ::aura::compiler::hash::kEmptySlot) {
                    meta[i] = fp;
                    auto kidx = ws.string_heap.mint(k_str);
                    keys[i] = make_string(static_cast<std::uint64_t>(kidx)).val;
                    vals[i] = v.val;
                    ht->size++;
                    return;
                }
            }
        };
        EvalValue matches_out = matches;
        insert_kv("mutation-epoch", make_int(static_cast<std::int64_t>(epoch.mutation_epoch)));
        insert_kv("generation", make_int(static_cast<std::int64_t>(epoch.generation)));
        // Issue #3696: production QueryResult memory clock is occupancy +
        // Mutation/generation. Do not publish bridge-epoch (JIT/Bridge) as
        // an Agent-facing freshness field — QueryEpoch::is_fresh already
        // ignores it; the key invited Agents to mix clocks. Soft keeps
        // the extra key (AC4).
        if (!aura::compiler::typed_audit::production_defaults_active())
            insert_kv("bridge-epoch", make_int(static_cast<std::int64_t>(epoch.bridge_epoch)));
        insert_kv("workspace-id", make_int(static_cast<std::int64_t>(epoch.workspace_id)));
        insert_kv("pinned", make_int(pinned ? 1 : 0));
        insert_kv("query-result-tag", make_int(1));
        insert_kv("query-result-wired", make_int(1));
        (insert_kv("schema-2933", make_int(::aura::scale::kLiteralAHA)),
         insert_kv("schema-query-result-tag-compat", make_int(::aura::scale::kLiteralAHA)));
        (insert_kv("issue-2933", make_int(::aura::scale::kLiteralAHA)),
         insert_kv("signature-query-result-wired-compat", make_int(::aura::scale::kLiteralAHA)));
        (insert_kv("schema-2192", make_int(::aura::scale::kLiteralBHA)),
         insert_kv("schema-query-result-wired-compat",
                   make_int(::aura::scale::kLiteralBHA))); // lineage: QueryEpoch
        // Issue #3137: schema-2 full provenance stamp under production
        // defaults. Build a transient QueryResult from the matches list
        // (NodeIds + gens), call stamp_query_result_full_provenance to
        // fill wrap_epoch / cow_epoch_at_capture / tenant_id / fiber_id /
        // mutation_id_at_capture, then expose the schema-2 fields as
        // hash keys for downstream Agent multi-round memory consumers.
        // Soft / Quiet / sandbox=off / no matches / hash OOM → zero-cost
        // (no stamp, no extra atomics beyond the existing
        // note_query_result_created bump). Schema-1 path stays schema-1
        // — matches[0].has_full_provenance() is false until push_match_full
        // flips wrap_epoch / cow / tenant, so the early-return on schema-1
        // protects the no-op Soft case.
        if (aura::compiler::typed_audit::production_defaults_active() && ws.workspace_flat) {
            aura::core::QueryResult qr;
            qr.epoch = epoch;
            bool pushed = false;
            // Walk matches pair list. Each pair's car is either an int
            // (flat NodeId list — query:find / query:pattern) or a pair
            // (id . gen) (query:children-stable / query:parent-stable /
            // query:stable-ref / query:ensure-ref).
            EvalValue cur = matches;
            while (is_pair(cur) && cur.val != make_void().val) {
                const auto outer = as_pair_idx(cur);
                if (static_cast<std::size_t>(outer) >= ws.pairs.size())
                    break;
                const auto car = ws.pairs.load_car(PairSlotId::from_size(outer));
                std::uint32_t node_id = 0;
                std::uint16_t gen = 0;
                bool got = false;
                if (is_int(car)) {
                    node_id = static_cast<std::uint32_t>(as_int(car));
                    gen = ws.workspace_flat->node_gen_for(static_cast<aura::ast::NodeId>(node_id));
                    got = true;
                } else if (is_pair(car)) {
                    const auto inner = as_pair_idx(car);
                    if (static_cast<std::size_t>(inner) < ws.pairs.size()) {
                        const auto id_ev = ws.pairs.load_car(PairSlotId::from_size(inner));
                        if (is_int(id_ev)) {
                            node_id = static_cast<std::uint32_t>(as_int(id_ev));
                            got = true;
                        }
                        const auto cdr_ev = ws.pairs.load_cdr(PairSlotId::from_size(inner));
                        if (is_int(cdr_ev))
                            gen = static_cast<std::uint16_t>(as_int(cdr_ev));
                    }
                }
                if (got && node_id < ws.workspace_flat->size()) {
                    // Issue #3198: :as-query-result must not wrap a lagging
                    // gen as durable schema-2 memory.
                    if (!ev.allow_query_stable_ref_export(node_id))
                        return mev("restamp-lag",
                                   "budget-exceeded: :as-query-result: restamp budget exceeded; "
                                   "generation torn for export (Issue #3198 / #3121)");
                    // Issue #3389 (I6): QueryResult::push_match_full silently
                    // returns false past kMaxInlineMatches=64. Pre-#3389 the
                    // green schema-2 hash of the first 64 was returned and
                    // the tail was silently lost. Fail-closed under production
                    // — never return a green schema-2 hash of a prefix. Soft /
                    // Off bare list never enters this block (see the guard
                    // above) so the historical prefix contract is unchanged.
                    if (!qr.push_match_full(node_id, gen, 0, 0, 0, 0, 0, 0)) {
                        aura::core::note_query_result_overflow_total();
                        return mev("query-result-overflow",
                                   "QueryResult cap 64 exceeded; narrow :limit / pattern (I6)");
                    }
                    pushed = true;
                }
                cur = ws.pairs.load_cdr(PairSlotId::from_size(outer));
            }
            if (pushed) {
                aura::ast::FlatAST::StableNodeRef scratch_ref{};
                if (!stamp_query_result_full_provenance(qr, ev, *ws.workspace_flat, scratch_ref))
                    return mev("restamp-lag",
                               "budget-exceeded: :as-query-result: restamp budget exceeded; "
                               "generation torn for export (Issue #3198 / #3121)");
                // Issue #3231: production must not export schema-1 layout-only.
                bool all_full = qr.match_count > 0;
                for (std::uint16_t mi = 0; mi < qr.match_count; ++mi) {
                    if (!qr.matches[mi].has_full_provenance()) {
                        all_full = false;
                        break;
                    }
                }
                if (!all_full) {
                    aura::core::note_query_result_full_provenance_stale();
                    return mev("query-result-layout-only",
                               "production QueryResult requires schema-2 full provenance "
                               "(Issue #3231 / #3103)");
                }
                if (qr.matches[0].has_full_provenance()) {
                    // Issue #3695: production matches payload is (id . node_gen)
                    // not bare NodeIds — Agent uses :index or the pair, never
                    // a raw int (bare-int reject stays). Soft never enters here.
                    EvalValue packed = make_void();
                    for (int mi = static_cast<int>(qr.match_count) - 1; mi >= 0; --mi) {
                        const auto gidx = ws.pairs.size();
                        ws.push_stamped_pair(
                            {make_int(static_cast<std::int64_t>(qr.matches[mi].generation)),
                             make_void()});
                        const auto pidx = ws.pairs.size();
                        ws.push_stamped_pair(
                            {make_int(static_cast<std::int64_t>(qr.matches[mi].node_id)),
                             make_pair(static_cast<int>(gidx))});
                        const auto lidx = ws.pairs.size();
                        ws.push_stamped_pair({make_pair(static_cast<int>(pidx)), packed});
                        packed = make_pair(static_cast<int>(lidx));
                    }
                    matches_out = packed;
                    // Expose schema-2 fields as hash keys. The first match
                    // carries the canonical wrap_epoch / tenant_id for the
                    // result (multi-match results aggregate at the Agent's
                    // unpack step; see #3103 lineage).
                    const auto& m = qr.matches[0];
                    insert_kv("wrap-epoch", make_int(static_cast<std::int64_t>(m.wrap_epoch)));
                    insert_kv("cow-epoch-at-capture",
                              make_int(static_cast<std::int64_t>(m.cow_epoch_at_capture)));
                    insert_kv("tenant-id", make_int(static_cast<std::int64_t>(m.tenant_id)));
                    insert_kv("fiber-id", make_int(static_cast<std::int64_t>(m.fiber_id)));
                    // Issue #3696: do not publish mutation-id-at-capture as a
                    // lying 0 (uint32 field stays unused after #3660). The
                    // Agent-visible Mutation clock is mutation-epoch (uint64
                    // QueryEpoch). Operand resolve stays occupancy SSOT.
                    (insert_kv("schema-3137", make_int(::aura::scale::kLiteralCHA)),
                     insert_kv("schema-query-result-tag-compat-a",
                               make_int(::aura::scale::kLiteralCHA)));
                    insert_kv("query-result-wired-full", make_int(1));
                }
            }
        }
        insert_kv("matches", matches_out);
        aura::core::note_query_result_created();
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
    P.make_query_result_hash = make_query_result_hash;
}

// Issue #5031: epoch finish + stable-ref unpack prelude closures.
void build_workspace_query_finish_prims(WorkspaceQueryPrims& P) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto end_query_epoch = P.end_query_epoch;
    auto make_query_result_hash = P.make_query_result_hash;

    // Issue #2933: finish epoch then optionally wrap as QueryResult.
    auto end_query_epoch_maybe_result =
        [&mev, end_query_epoch, make_query_result_hash](
            const aura::core::QueryEpoch& start, aura::ast::FlatAST* flat, EvalValue ok,
            bool as_query_result, bool pinned = false) -> EvalValue {
        auto finished = end_query_epoch(start, flat, ok);
        // Propagate query-epoch-stale errors unchanged.
        if (is_error(finished))
            return finished;
        // Issue #3286: under production defaults, a bare (schema-1) match
        // list must not be handed to Agent memory as durable — an Agent
        // holding NodeId+gen pairs can survive a mutate without detecting
        // tenant/fiber/cow invalidation (multi-round memory hole, I6).
        // Force the schema-2 full-provenance QueryResult hash path
        // (stamp_query_result_full_provenance inside make_query_result_hash;
        // stamp failure → structured restamp-lag / query-result-layout-only
        // error, never a green schema-1 result). Soft/Off / sandbox=off
        // keeps the cheap layout-only bare path (AC3 zero-cost).
        if (!as_query_result && aura::compiler::typed_audit::production_defaults_active())
            as_query_result = true; // auto-upgrade → stamped hash or error
        // Issue #3449: production default export is schema-2 even when the
        // caller omitted :as-query-result or passed #f. The auto-upgrade
        // above is the SSOT; Soft keeps the bare-list early return.
        if (!as_query_result)
            return finished;
        return make_query_result_hash(start, finished, pinned);
    };
    P.end_query_epoch_maybe_result.impl = end_query_epoch_maybe_result;
    // Issue #2186: force every public EDSL query consumer of a node handle
    // through ensure_valid_or_refresh (silent-stale zero-tolerance). Accepts
    // bare NodeId or packed (id . gen) / (id . (gen . _)) stable-ref pairs
    // (same shape as query:stable-ref / children-stable). Bare ints are
    // promoted via make_stamped_ref so tenant/fiber provenance is stamped
    // before ensure; packed refs carry the Agent-held gen and either
    // auto-refresh or hard-fail (never dangling / wrong-gen NodeView).
    // Tenant / wrap_epoch hard failures remain non-refreshable (#2056).
    using StableNodeRef = aura::ast::FlatAST::StableNodeRef;
    // Capture `ws` by value (struct-of-refs to long-lived Evaluator
    // members). Do NOT capture &ws — that dangles after this register
    // function returns (use-after-free on every query:children etc.).
    auto unpack_query_stable_ref = [ws](const EvalValue& arg) -> std::optional<StableNodeRef> {
        if (!is_pair(arg))
            return std::nullopt;
        const auto outer = as_pair_idx(arg);
        if (static_cast<std::size_t>(outer) >= ws.pairs.size())
            return std::nullopt;
        if (!is_int(ws.pairs.load_car(PairSlotId::from_size(outer))))
            return std::nullopt;
        StableNodeRef ref{};
        ref.id =
            static_cast<aura::ast::NodeId>(as_int(ws.pairs.load_car(PairSlotId::from_size(outer))));
        const auto cdr = ws.pairs.load_cdr(PairSlotId::from_size(outer));
        // Issue #3396: v2 spine walker. Fills gen + wrap + tenant + cow from
        // the nested pair spine (fiber + boundary if the next pair is also
        // a pair). Mirrors the v2 contract in unpack_stable_ref_arg
        // (src/compiler/evaluator_primitives_mutate.cpp).
        auto walk_v2 = [&](const EvalValue& start) -> bool {
            if (!is_pair(start))
                return false;
            const auto p_gen = as_pair_idx(start);
            if (static_cast<std::size_t>(p_gen) >= ws.pairs.size())
                return false;
            if (!is_int(ws.pairs.load_car(PairSlotId::from_size(p_gen))))
                return false;
            ref.gen =
                static_cast<std::uint16_t>(as_int(ws.pairs.load_car(PairSlotId::from_size(p_gen))));
            auto rest = ws.pairs.load_cdr(PairSlotId::from_size(p_gen));
            // wrap
            if (!is_pair(rest))
                return false;
            const auto p_wrap = as_pair_idx(rest);
            if (static_cast<std::size_t>(p_wrap) >= ws.pairs.size())
                return false;
            if (!is_int(ws.pairs.load_car(PairSlotId::from_size(p_wrap))))
                return false;
            ref.wrap_epoch = static_cast<std::uint32_t>(
                as_int(ws.pairs.load_car(PairSlotId::from_size(p_wrap))));
            rest = ws.pairs.load_cdr(PairSlotId::from_size(p_wrap));
            // tenant
            if (!is_pair(rest))
                return false;
            const auto p_tenant = as_pair_idx(rest);
            if (static_cast<std::size_t>(p_tenant) >= ws.pairs.size())
                return false;
            if (!is_int(ws.pairs.load_car(PairSlotId::from_size(p_tenant))))
                return false;
            ref.tenant_id = static_cast<std::uint64_t>(
                as_int(ws.pairs.load_car(PairSlotId::from_size(p_tenant))));
            rest = ws.pairs.load_cdr(PairSlotId::from_size(p_tenant));
            // cow
            if (!is_pair(rest))
                return false;
            const auto p_cow = as_pair_idx(rest);
            if (static_cast<std::size_t>(p_cow) >= ws.pairs.size())
                return false;
            if (!is_int(ws.pairs.load_car(PairSlotId::from_size(p_cow))))
                return false;
            ref.cow_epoch_at_capture =
                static_cast<std::uint64_t>(as_int(ws.pairs.load_car(PairSlotId::from_size(p_cow))));
            rest = ws.pairs.load_cdr(PairSlotId::from_size(p_cow));
            // fiber (int), boundary (bool), install id (int). The first int
            // is fiber. A later int is the #4315 install id.
            bool saw_fiber = false;
            while (is_pair(rest)) {
                const auto p = as_pair_idx(rest);
                if (static_cast<std::size_t>(p) >= ws.pairs.size())
                    break;
                if (is_int(ws.pairs.load_car(PairSlotId::from_size(p)))) {
                    const auto n = as_int(ws.pairs.load_car(PairSlotId::from_size(p)));
                    if (!saw_fiber) {
                        ref.fiber_id = static_cast<std::uint32_t>(n);
                        saw_fiber = true;
                    } else {
                        ref.install_id_at_capture = static_cast<std::uint32_t>(n);
                    }
                }
                rest = ws.pairs.load_cdr(PairSlotId::from_size(p));
            }
            return true;
        };
        if (aura::compiler::typed_audit::production_defaults_active()) {
            // Issue #3396: production requires v2 packed pair format.
            // v1 (id . gen) or (id . (gen . _)) → nullopt (caller falls
            // through to bare-int #3395 reject — no mutate of the slot).
            if (!walk_v2(cdr))
                return std::nullopt;
        } else {
            // Soft: existing v1 unpack (id . gen) or (id . (gen . _))
            if (is_pair(cdr)) {
                const auto inner = as_pair_idx(cdr);
                if (static_cast<std::size_t>(inner) >= ws.pairs.size())
                    return std::nullopt;
                if (is_int(ws.pairs.load_car(PairSlotId::from_size(inner))))
                    ref.gen = static_cast<std::uint16_t>(
                        as_int(ws.pairs.load_car(PairSlotId::from_size(inner))));
            } else if (is_int(cdr)) {
                ref.gen = static_cast<std::uint16_t>(as_int(cdr));
            }
        }
        return ref;
    };
    P.unpack_query_stable_ref = unpack_query_stable_ref;
}

// Issue #5031: node operand resolver prelude closure.
void build_workspace_query_resolve_prims(WorkspaceQueryPrims& P) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto resolve_query_node_arg = [&ev, mev, unpack_query_stable_ref,
                                   ws](std::span<const EvalValue> a, const char* op, bool* ok,
                                       aura::ast::NodeId& out_node) -> EvalValue {
        if (a.empty()) {
            *ok = false;
            return mev("bad-arg", std::string(op) + ": missing node argument");
        }
        const EvalValue& arg = a[0];
        if (!ws.workspace_flat) {
            *ok = false;
            return mev("no-workspace", std::string(op) + ": no workspace AST loaded");
        }
        auto& flat = *ws.workspace_flat;
        // Issue #3424: production query:* returns schema-2 hash; accept it
        // as a node operand. Mirror of resolve_mutate_node_arg.
        if (is_hash(arg)) {
            using aura::compiler::query_result_decode::HashNodeKind;
            using aura::compiler::query_result_decode::parse_query_result_match_index;
            using aura::compiler::query_result_decode::resolve_query_result_match;
            auto hr = resolve_query_result_match(
                arg, ws.string_heap, ws.pairs, flat, ev.capability_tenant_id(),
                // Issue #4438: fiberless production uses the per-Agent mint.
                static_cast<std::uint64_t>(ev.agent_scoped_fiber_id()), op,
                parse_query_result_match_index(a, ws.keyword_table));
            if (hr.kind == HashNodeKind::Ok) {
                // Issue #4651: the hash Ok arm validates the stamped
                // generation before it hands the node back. The freshness
                // gate above (query_result_is_fresh_with_refs) is the
                // per-match occupancy SSOT; this is the same
                // ensure_valid_or_refresh gate the packed v2 path uses, with
                // auto_refresh=false (a stale generation is stale-ref, never
                // an occupancy remake onto the current occupant - #3661).
                // The ref is built from the MATCH stamps (id / gen / wrap /
                // cow / tenant / fiber / install), so the ensure compares the
                // captured occupant, not a freshly minted layout.
                if (aura::compiler::typed_audit::production_defaults_active()) {
                    StableNodeRef ref{};
                    ref.id = hr.node;
                    ref.gen = hr.generation;
                    ref.wrap_epoch = hr.wrap_epoch;
                    ref.cow_epoch_at_capture = hr.cow_epoch_at_capture;
                    ref.tenant_id = hr.tenant_id;
                    ref.fiber_id = hr.fiber_id;
                    ref.install_id_at_capture = hr.install_id_at_capture;
                    if (!ev.ensure_valid_or_refresh(ref, /*auto_refresh=*/false).has_value()) {
                        *ok = false;
                        return mev("stale-ref",
                                   std::string(op) + ": QueryResult match generation is stale");
                    }
                }
                out_node = hr.node;
                return make_void();
            }
            *ok = false;
            return mev(hr.err_kind, hr.err_msg);
        }
        StableNodeRef ref{};
        bool from_packed = false;
        if (auto packed = unpack_query_stable_ref(arg)) {
            from_packed = true;
            ref = *packed;
            // Issue #2960 / #2186: packed EDSL shape is (id . gen) only —
            // remake layout (wrap/cow/mutation) when workspace advanced, then
            // stamp tenant+fiber. stamp_stable_ref alone left wrap/cow at 0
            // and multi-round restamp could fail closed after the first pass.
            ev.clear_last_mutate_error();
            ev.stamp_query_stable_ref_export(ref);
            if (ref.id == aura::ast::NULL_NODE) {
                *ok = false;
                // Issue #4438: occupancy refuse is stale-ref. Torn stays restamp-lag.
                if (ev.last_mutate_error().find("isolation-deny") != std::string::npos)
                    return mev("stale-ref", std::string(op) + ": stable-ref is stale or "
                                                              "provenance ensure failed");
                return mev("restamp-lag",
                           std::string("budget-exceeded: ") + op +
                               ": restamp budget exceeded; generation torn for export "
                               "(Issue #3230 / #3121)");
            }
            ev.bump_stable_ref_validated_in_primitives_count();
        } else if (is_int(arg)) {
            // Issue #3395: production rejects bare int (occupancy, not
            // identity — same gate as resolve_mutate_node_arg; mirror
            // contract so the Agent query→mutate loop is consistent on
            // both sides). Agent must pass packed v2 StableNodeRef or
            // QueryResult match under production. Soft/Off keeps the
            // historical "stamp current gen + auto-refresh" path.
            // Issue #4391: Restricted tenant 0 is this face too. The
            // #4322 own-workspace mutate exemption stays on mutate:*;
            // it must not stamp whoever now occupies the slot.
            if (aura::compiler::typed_audit::production_defaults_active()) {
                *ok = false;
                ev.bump_raw_nodeid_usage_in_primitives_count();
                return mev("stale-ref",
                           std::string(op) +
                               ": raw node-id rejected under production; "
                               "use packed v2 StableNodeRef or QueryResult match (Issue #3395)");
            }
            const auto node = static_cast<aura::ast::NodeId>(as_int(arg));
            if (node >= flat.size()) {
                *ok = false;
                return mev("out-of-range", std::string(op) + ": node ID " + std::to_string(node) +
                                               " >= flat size " + std::to_string(flat.size()));
            }
            // Issue #3230 / Issue #3487: torn/budget before make_stamped_ref (lazy-align).
            if (!ev.allow_query_stable_ref_export(node)) {
                *ok = false;
                return mev("restamp-lag",
                           std::string("budget-exceeded: ") + op +
                               ": restamp budget exceeded; generation torn for export "
                               "(Issue #3230 / #3121)");
            }
            ev.bump_raw_nodeid_usage_in_primitives_count();
            ref = ev.make_stamped_ref(node);
        } else {
            *ok = false;
            return mev("bad-arg", std::string("usage: (") + op + " node-id|stable-ref ...)");
        }
        // Full provenance gate: auto-refresh on stale gen when policy allows;
        // FailOnStale / wrap_epoch / tenant hard-fail without silent rebind.
        // ensure_valid_or_refresh bumps process-wide ensure_* / auto_refresh
        // counters (AC3); wrap_epoch / tenant denials stay non-refreshable.
        // Issue #3661: production packed v2 gen mismatch is stale-ref, not
        // occupancy remake. Soft / Off keep auto_refresh (Issue #2186).
        const bool refresh = !aura::compiler::typed_audit::production_defaults_active();
        if (!ev.ensure_valid_or_refresh(ref, /*auto_refresh=*/refresh).has_value()) {
            *ok = false;
            return mev("stale-ref", std::string(op) + ": stable-ref is stale or "
                                                      "provenance ensure failed");
        }
        if (from_packed)
            ev.bump_stable_ref_provenance_enforced();
        out_node = ref.id;
        return make_void();
    };

    P.resolve_query_node_arg = resolve_query_node_arg;
}

// Issue #5249: the program semantic view's engine face.
//
// One record per definition, keyed by the name the reader saw. Every record
// carries ONLY public, program-level keys: name / kind / span / name-span /
// params / callers / callees / def-use / effects / stable-ref. The internal
// QueryResult bookkeeping keys (schema-2192, schema-2933, schema-3137,
// query-result-tag, issue-2933, ...) never appear here — an Agent reading a
// record must never be handed engine metadata.
//
// Spans are reader positions (1-based, same convention as NodeView::line/col):
//   span      = the define form head (the define token)
//   name-span = the definition-name token (goto-definition / rename land here)
// A definition in a comment or a string has no node at all, so it can never
// produce a record: both spans come from the reader, not from a text scan.
//
// Recognised definition tags: Define, MacroDef (define-hygienic-macro /
// define-hygienic-macro*), DefineType. define-struct is a stdlib macro, so its
// expanded (define ...) forms are ordinary Define records, stamped
// MacroIntroduced by the hygiene path.
// Issue #6122: O(depth) reachability check from flat.root via parent_of,
// avoiding O(N) whole-tree DFS on every query:calls / indexed query.
static bool is_reachable_from_root(const aura::ast::FlatAST& flat, aura::ast::NodeId id) noexcept {
    const auto root = flat.root;
    if (root == aura::ast::NULL_NODE || root >= flat.size() || flat.is_free_slot(root))
        return true;
    if (id == aura::ast::NULL_NODE || id >= flat.size() || flat.is_free_slot(id))
        return false;
    aura::ast::NodeId cur = id;
    const std::size_t max_steps = flat.size();
    for (std::size_t steps = 0; steps <= max_steps; ++steps) {
        if (cur == root)
            return true;
        const auto p = flat.parent_of(cur);
        if (p == aura::ast::NULL_NODE || p == cur || p >= flat.size() || flat.is_free_slot(p))
            return false;
        cur = p;
    }
    return false;
}

static EvalValue build_define_records(WorkspaceQueryState& ws, Evaluator& ev,
                                      aura::ast::SymId only_sym) {
    auto& flat = *ws.workspace_flat;
    auto& pool = *ws.canonical_pool();
    auto cons = [&ws](EvalValue head, EvalValue v) -> EvalValue {
        auto pid = ws.pairs.size();
        ws.push_stamped_pair({v, head});
        return make_pair(pid);
    };
    auto span_list = [&cons](std::uint32_t line, std::uint32_t col) -> EvalValue {
        EvalValue l = make_void();
        l = cons(l, make_int(static_cast<std::int64_t>(col)));
        l = cons(l, make_int(static_cast<std::int64_t>(line)));
        return l;
    };
    auto string_list = [&](const std::vector<std::string>& items) -> EvalValue {
        EvalValue l = make_void();
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            const auto sid = ws.string_heap.mint(*it);
            l = cons(l, make_string(sid));
        }
        return l;
    };
    auto hash_of = [&ws, &ev](std::vector<std::pair<std::string, EvalValue>> kv) -> EvalValue {
        auto* ht = FlatHashTable::create(::aura::scale::kBits32);
        if (!ht)
            return make_void();
        auto meta = ht->metadata();
        auto keys = ht->keys();
        auto vals = ht->values();
        const auto hcap = ht->capacity;
        bool ok = true;
        for (auto& [k, v] : kv) {
            std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
            for (char c : k)
                h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
            const auto fp = ::aura::compiler::hash::fingerprint(h);
            const auto kidx = ws.string_heap.mint(k);
            EvalValue key_ev = make_string(kidx);
            bool inserted = false;
            for (std::size_t at = 0; at < hcap; ++at) {
                const auto idx = ((h >> 1) + at) & (hcap - 1);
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
            return make_void();
        }
        std::size_t hidx = 0;
        {
            // Issue #4860: index read, push and owner stamp are one section.
            std::scoped_lock hlock(ev.hash_tables_mutex());
            std::scoped_lock slock(ev.alloc_storage_lock_);
            hidx = g_hash_tables.size();
            g_hash_tables.push_back(ht);
            aura_hash_stamp_new_table_owner();
        }
        return make_hash(hidx);
    };
    // The name of the definition enclosing a node ("" when not inside one), so
    // a caller is named instead of identified by a bare node id.
    auto enclosing_define_name = [&](aura::ast::NodeId node) -> std::string {
        auto cur = node;
        for (int guard = 0; guard < ::aura::scale::kFourK; ++guard) {
            if (cur == aura::ast::NULL_NODE || cur >= flat.size() || flat.is_free_slot(cur))
                return {};
            auto v = flat.get(cur);
            if (v.tag == aura::ast::NodeTag::Define || v.tag == aura::ast::NodeTag::MacroDef ||
                v.tag == aura::ast::NodeTag::DefineType) {
                if (v.sym_id == aura::ast::INVALID_SYM)
                    return {};
                return std::string(pool.resolve(v.sym_id));
            }
            cur = flat.parent_of(cur);
        }
        return {};
    };
    EvalValue records = make_void();
    std::vector<EvalValue> built;
    // Issue #6122: collect Define / MacroDef / DefineType candidates via indexes.
    std::vector<aura::ast::NodeId> def_candidates =
        (only_sym != aura::ast::INVALID_SYM) ? flat.defines_for_sym(only_sym) : flat.all_defines();
    {
        auto macro_defs = ev.snapshot_tag_all_arities(
            static_cast<std::uint32_t>(aura::ast::NodeTag::MacroDef), /*trigger=*/0,
            /*skip_macro_introduced=*/false);
        auto type_defs = ev.snapshot_tag_all_arities(
            static_cast<std::uint32_t>(aura::ast::NodeTag::DefineType), /*trigger=*/0,
            /*skip_macro_introduced=*/false);
        def_candidates.insert(def_candidates.end(), macro_defs.begin(), macro_defs.end());
        def_candidates.insert(def_candidates.end(), type_defs.begin(), type_defs.end());
        std::sort(def_candidates.begin(), def_candidates.end());
        def_candidates.erase(std::unique(def_candidates.begin(), def_candidates.end()),
                             def_candidates.end());
    }
    for (aura::ast::NodeId id : def_candidates) {
        if (id >= flat.size() || flat.is_free_slot(id))
            continue;
        auto v = flat.get(id);
        const bool is_define = v.tag == aura::ast::NodeTag::Define;
        const bool is_macro = v.tag == aura::ast::NodeTag::MacroDef;
        const bool is_type = v.tag == aura::ast::NodeTag::DefineType;
        if (!is_define && !is_macro && !is_type)
            continue;
        if (v.sym_id == aura::ast::INVALID_SYM)
            continue;
        if (only_sym != aura::ast::INVALID_SYM && v.sym_id != only_sym)
            continue;
        const auto sym = v.sym_id;
        const std::string name(pool.resolve(sym));
        const auto tag_i = static_cast<std::size_t>(v.tag);
        std::string kind = "<gap>";
        if (tag_i >= 1 && tag_i <= aura::ast::kNodeTagNameCount)
            kind = std::string(aura::ast::kNodeTagNames[tag_i - 1]);
        // params: a function define names the Lambda child's parameters; a
        // macro / type define carries its parameters on the node itself.
        std::vector<std::string> params;
        if (is_define && !v.children.empty()) {
            auto body = flat.get(v.child(0));
            if (body.tag == aura::ast::NodeTag::Lambda) {
                for (auto ps : body.params)
                    params.emplace_back(pool.resolve(ps));
            }
        } else {
            for (auto ps : v.params)
                params.emplace_back(pool.resolve(ps));
        }
        // callees: calls inside this definition's body, first-seen order.
        std::vector<std::string> callees;
        {
            std::unordered_set<std::string> seen;
            std::vector<aura::ast::NodeId> pending;
            for (auto c : v.children)
                if (c != aura::ast::NULL_NODE)
                    pending.push_back(c);
            std::size_t budget = ::aura::scale::kLiteralPD;
            while (!pending.empty() && budget-- > 0) {
                const auto cur = pending.back();
                pending.pop_back();
                if (cur >= flat.size() || flat.is_free_slot(cur))
                    continue;
                auto cv = flat.get(cur);
                if (cv.tag == aura::ast::NodeTag::Call && !cv.children.empty()) {
                    auto callee = flat.get(cv.child(0));
                    if (callee.tag == aura::ast::NodeTag::Variable &&
                        callee.sym_id != aura::ast::INVALID_SYM) {
                        std::string cn(pool.resolve(callee.sym_id));
                        if (seen.insert(cn).second)
                            callees.push_back(std::move(cn));
                    }
                }
                for (auto c : cv.children)
                    if (c != aura::ast::NULL_NODE)
                        pending.push_back(c);
            }
        }
        // def-use / callers / effects: one pass over the flat.
        std::vector<EvalValue> def_spans;
        std::vector<EvalValue> use_spans;
        std::vector<EvalValue> caller_spans;
        std::vector<std::string> caller_names;
        std::size_t write_count = 0;
        for (aura::ast::NodeId other = 0; other < flat.size(); ++other) {
            if (flat.is_free_slot(other))
                continue;
            auto ov = flat.get(other);
            if (ov.sym_id == sym) {
                if (ov.tag == aura::ast::NodeTag::Define ||
                    ov.tag == aura::ast::NodeTag::MacroDef ||
                    ov.tag == aura::ast::NodeTag::DefineType)
                    def_spans.push_back(span_list(ov.line, ov.col));
                else if (ov.tag == aura::ast::NodeTag::Variable)
                    use_spans.push_back(span_list(ov.line, ov.col));
                else if (ov.tag == aura::ast::NodeTag::Set)
                    ++write_count;
            }
            if (ov.tag == aura::ast::NodeTag::Call && !ov.children.empty()) {
                auto callee = flat.get(ov.child(0));
                if (callee.tag == aura::ast::NodeTag::Variable && callee.sym_id == sym) {
                    caller_spans.push_back(span_list(ov.line, ov.col));
                    auto enclosing = enclosing_define_name(other);
                    caller_names.push_back(std::move(enclosing));
                }
            }
        }
        // callers: one record per call site, (name line col).
        EvalValue callers_list = make_void();
        for (std::size_t i = 0; i < caller_spans.size(); ++i) {
            EvalValue rec_c = make_void();
            rec_c = cons(rec_c, caller_spans[i]);
            const auto sid = ws.string_heap.mint(caller_names[i]);
            rec_c = cons(rec_c, make_string(sid));
            callers_list = cons(callers_list, rec_c);
        }
        EvalValue defs_list = make_void();
        for (auto it = def_spans.rbegin(); it != def_spans.rend(); ++it)
            defs_list = cons(defs_list, *it);
        EvalValue uses_list = make_void();
        for (auto it = use_spans.rbegin(); it != use_spans.rend(); ++it)
            uses_list = cons(uses_list, *it);
        EvalValue def_use = hash_of({{"defs", defs_list}, {"uses", uses_list}});
        EvalValue effects =
            hash_of({{"callers", make_int(static_cast<std::int64_t>(caller_spans.size()))},
                     {"reads", make_int(static_cast<std::int64_t>(use_spans.size()))},
                     {"writes", make_int(static_cast<std::int64_t>(write_count))}});
        // stable-ref: the engine's (id . gen) handle for this definition.
        // A dotted pair, not a two-element list — same shape query:stable-ref
        // exports, so it can be handed straight back to mutate:*.
        EvalValue stable_ref = make_void();
        {
            const auto ref = ev.make_stamped_ref(id);
            const auto sr_pid = ws.pairs.size();
            ws.push_stamped_pair({make_int(static_cast<std::int64_t>(ref.id)),
                                  make_int(static_cast<std::int64_t>(ref.gen))});
            stable_ref = make_pair(sr_pid);
        }
        EvalValue rec = hash_of({
            {"name", make_string(ws.string_heap.mint(name))},
            {"kind", make_string(ws.string_heap.mint(kind))},
            {"span", span_list(v.line, v.col)},
            {"name-span", span_list(v.name_line, v.name_col)},
            {"params", string_list(params)},
            {"callers", callers_list},
            {"callees", string_list(callees)},
            {"def-use", def_use},
            {"effects", effects},
            {"stable-ref", stable_ref},
        });
        built.push_back(rec);
    }
    for (auto it = built.rbegin(); it != built.rend(); ++it)
        records = cons(records, *it);
    return records;
}


// Issue #5031: core registration phase.
void register_workspace_query_core_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // (query :find name) — Find all node IDs with matching symbol name
    (*q_impls)["query:find"] = PrimFn{[ws, mev, &ev, begin_query_epoch,
                                       end_query_epoch_maybe_result](const auto& a) -> EvalValue {
        std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
        if (a.empty() || !is_string(a[0]))
            return mev("bad-arg",
                       "usage: (query :find name [:allow-macro?|#:include-macro-introduced #t] "
                       "[:as-query-result|#:query-result #t])");
        auto idx = as_string_idx(a[0]);
        if (idx >= ws.string_heap.size())
            return mev("bad-arg", "name string index out of range");
        if (!ws.workspace_flat || !ws.workspace_pool)
            return mev("no-workspace", "no workspace AST loaded");
        // Issue #2933: optional :as-query-result / :query-result (default off).
        // Issue #3354: :allow-macro? / :include-macro-introduced unlocks
        // MacroIntroduced hits (parity with mutate). Production default skip.
        bool as_query_result = false;
        bool include_macro = false;
        for (std::size_t ai = 1; ai < a.size(); ++ai) {
            if (!is_keyword(a[ai]))
                continue;
            auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ws.keyword_table.size())
                continue;
            auto kw = ws.keyword_table[kidx];
            auto consume_bool = [&](bool& target) {
                target = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        target = as_bool(a[ai + 1]);
                    else
                        target = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
            };
            if (kw == ":as-query-result" || kw == ":query-result") {
                consume_bool(as_query_result);
            } else if (kw == ":allow-macro?" || kw == ":include-macro-introduced" ||
                       kw == ":allow-macro-introduced") {
                consume_bool(include_macro);
            }
        }
        // Soft / Off: no skip (today's include). Production: skip unless allow
        // (same default-reject face as reject_structural_macro_hygiene).
        if (aura::compiler::typed_audit::production_defaults_active())
            include_macro = query_hygiene_allow_macro(ev, a, include_macro);
        const bool skip_macro =
            !include_macro && aura::compiler::typed_audit::production_defaults_active();
        auto& flat = *ws.workspace_flat;
        const auto qe = begin_query_epoch(&flat); // Issue #2192
        auto name = ws.string_heap[idx];
        // Phase 2.5.0: route via ws.canonical_pool() (== workspace_pool, explicit).
        auto sym = ws.canonical_pool()->intern(name);
        EvalValue result = make_void();
        auto emit_find = [&](aura::ast::NodeId id) {
            if (skip_macro && flat.is_macro_introduced(id)) {
                ev.bump_macro_introduced_skipped_in_query();
                return;
            }
            auto pid = ws.pairs.size();
            ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
            result = make_pair(pid);
        };
        // Issue #3390 (I3): try the existing find_define_by_name index
        // before the size() walk — index hit avoids O(n) SoA scan for
        // Define names (the Agent-hottest locator). On miss, fall back
        // to the full scan (preserves first-match semantics for
        // non-Define / multi-sym hits). Index-sync coherence is owned
        // by the existing #1913 rename-symbol / atomic-batch path; no
        // new rebuild policy.
        if (auto found = flat.find_define_by_name(*ws.canonical_pool(), name)) {
            auto id = *found;
            if (!flat.is_free_slot(id)) {
                emit_find(id);
                return end_query_epoch_maybe_result(qe, &flat, result, as_query_result);
            }
        }
        // Issue #3427: production miss is not a full SoA walk (I6). Never
        // a green schema-2 prefix of a scanned locator. Soft
        // keeps the historical size() first-match scan (#3390 AC2).
        if (aura::compiler::typed_audit::production_defaults_active()) {
            aura::core::note_query_result_overflow_total();
            return mev("query-unindexed",
                       "query:find miss is not a full SoA walk under production (I6)");
        }
        // Fallback: existing size() walk for non-Define names / first-match ties.
        // Issue #2488: SoA shared lock for multi-column get() vs concurrent
        // add_node (workspace_mtx shared alone does not cover flatast_mutex_
        // size domain — structural_mtx_ is also independent).
        //
        // Issue #5249: find is a NAME LOCATOR, not a definition lookup. It
        // returns every node that carries `name`, with the definitions first:
        // a plain id-order walk could hand a bare reference (Variable) as
        // element 0, and a caller doing (mutate :replace-subtree (car (query
        // :find "f")) ...) then rewrote a reference as if it were the binding.
        // Definitions before references makes element 0 the definition
        // whenever one exists; the trailing elements stay name carriers
        // (reads). Definition records (spans, kind, params) are
        // define-lookup's job, and the def/use split is (query :def-use).
        auto soa = flat.try_acquire_soa_reader_lock();
        for (int pass = 0; pass < 2; ++pass) {
            for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
                // Issue #1299/#1300: skip free/ghost orphan slots after rollback.
                if (flat.is_free_slot(id))
                    continue;
                auto v = flat.get(id);
                if (v.sym_id != sym)
                    continue;
                const bool is_definition_node = v.tag == aura::ast::NodeTag::Define ||
                                                v.tag == aura::ast::NodeTag::MacroDef ||
                                                v.tag == aura::ast::NodeTag::DefineType;
                if (pass == 0 && !is_definition_node)
                    continue;
                if (pass == 1 && is_definition_node)
                    continue; // already emitted in pass 0 — emit once
                emit_find(id);
            }
        }
        // Issue #2933: optional QueryResult binding (default bare list).
        return end_query_epoch_maybe_result(qe, &flat, result, as_query_result);
    }};

    // (query :children node-id|stable-ref) — Get children node IDs
    // Issue #2186: resolve via ensure_valid_or_refresh (no bare get).
    // Issue #3827: finish via end_query_epoch_maybe_result so Production
    // auto-upgrades bare NodeId lists to schema-2 QueryResult (or structured
    // reject). Soft keeps the historical bare list (AC Soft exception).
    (*q_impls)["query:children"] = PrimFn{[ws, mev, resolve_query_node_arg, begin_query_epoch,
                                           end_query_epoch_maybe_result,
                                           pin_query_children](const auto& a) -> EvalValue {
        std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
        if (a.empty() || !ws.workspace_flat)
            return mev("bad-arg", "usage: (query :children node-id|stable-ref [:as-query-result])");
        bool ok = true;
        aura::ast::NodeId node = aura::ast::NULL_NODE;
        auto err = resolve_query_node_arg(a, "query:children", &ok, node);
        if (!ok)
            return err;
        // Issue #2933 / #3827: optional QueryResult; Production auto-upgrades.
        bool as_query_result = false;
        for (std::size_t ai = 1; ai < a.size(); ++ai) {
            if (!is_keyword(a[ai]))
                continue;
            auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ws.keyword_table.size())
                continue;
            auto kw = ws.keyword_table[kidx];
            if (kw == ":as-query-result" || kw == ":query-result") {
                as_query_result = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        as_query_result = as_bool(a[ai + 1]);
                    else
                        as_query_result = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
            }
        }
        auto& flat = *ws.workspace_flat;
        const auto qe = begin_query_epoch(&flat); // Issue #2192
        // Issue #2989: SafePCVSpan pin (children_columnar), not raw NodeView.children.
        auto kids = pin_query_children(flat, node);
        EvalValue result = make_void();
        for (std::size_t i = kids.size(); i > 0; --i) {
            auto pid = ws.pairs.size();
            ws.push_stamped_pair({make_int(static_cast<std::int64_t>(kids[i - 1])), result});
            result = make_pair(pid);
        }
        // Issue #3827: schema-2 under Production via maybe_result.
        return end_query_epoch_maybe_result(qe, &flat, result, as_query_result);
    }};
}

// Issue #5031: tree registration phase.
void register_workspace_query_tree_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // GENERAL_OBJECT_PIN_EXEMPT: children-stable-pairs
    // This phase creates no densify-tracked arena object: the 3*N pair-spine
    // pre-size below only reserves ws.pairs entries, so there is no
    // GeneralObjectPin owner to wire here.
    GENERAL_OBJECT_PIN_EXEMPT("children-stable-pairs");
    // Issue #249: (query :children-stable node-id|stable-ref) — Get children
    // as a list of (node-id . generation) stable-ref pairs. Use
    // this instead of (query :children ...) when the result is
    // stored in a variable that may be used after a mutate call.
    // The captured generation lets validate the ref later (via
    // (mutate :check-stable-ref) or pass it back to a mutate
    // primitive that supports stable-ref inputs.
    // Issue #2186: parent handle goes through ensure_valid_or_refresh.
    // Issue #2404 soft path: for_each_stable_child captures at live gen
    // (already-valid export); re-export of stored pairs uses query:ensure-ref.
    // Issue #2759 / #2960: stamp each child via Evaluator (sole production
    // authority) before packing id.gen — process-global capture is Soft-only
    // under hard-close. FlatAST for_each_stable_child is layout-only (#2960).
    (*q_impls)["query:children-stable"] = PrimFn{[ws, mev, resolve_query_node_arg,
                                                  begin_query_epoch, end_query_epoch_maybe_result,
                                                  pin_query_children,
                                                  &ev](const auto& a) -> EvalValue {
        std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
        if (a.empty() || !ws.workspace_flat)
            return mev("bad-arg",
                       "usage: (query :children-stable node-id|stable-ref [:as-query-result])");
        bool ok = true;
        aura::ast::NodeId node = aura::ast::NULL_NODE;
        auto err = resolve_query_node_arg(a, "query:children-stable", &ok, node);
        if (!ok)
            return err;
        // Issue #2933: optional QueryResult; pin=true (SafePCVSpan-stable path).
        bool as_query_result = false;
        for (std::size_t ai = 1; ai < a.size(); ++ai) {
            if (!is_keyword(a[ai]))
                continue;
            auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ws.keyword_table.size())
                continue;
            auto kw = ws.keyword_table[kidx];
            if (kw == ":as-query-result" || kw == ":query-result") {
                as_query_result = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        as_query_result = as_bool(a[ai + 1]);
                    else
                        as_query_result = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
            }
        }
        auto& flat = *ws.workspace_flat;
        // Issue #3000 / #3198: gate *before* for_each_stable_child / make_ref_layout
        // (lazy-align would hide a pre-mutate node_gen_). Production +
        // restamp-budget exceeded + child not eagerly restamped → typed
        // restamp-lag (not -1 / no last-reason). Soft: observe, stamp as today.
        // Issue #3328: production children_stable re-use — if the pin is
        // still stale after pcv_span_for_agent_export (owner gone /
        // unrefreshable), structured stale-span / across-guard rather
        // than a silent pre-mutate walk. Soft: is_stale + counter only.
        {
            auto kids = pin_query_children(flat, node);
            if (aura::compiler::typed_audit::production_defaults_active() &&
                kids.has_fingerprint()) {
                const auto ng = flat.node_gen_for(node);
                if (kids.is_stale(static_cast<std::uint64_t>(flat.generation()), flat.wrap_epoch(),
                                  ng)) {
                    kids = flat.force_refresh_pcv_span(kids, node);
                    if (!kids.has_fingerprint())
                        return mev("stale-span",
                                   "across-guard: query:children-stable: SafePCVSpan fingerprint "
                                   "mismatch after Guard (Issue #3328 / #3167); recovery: re-query "
                                   "children after mutate");
                }
            }
            for (std::size_t ki = 0; ki < kids.size(); ++ki) {
                const auto cid = kids[ki];
                if (cid == aura::ast::NULL_NODE)
                    continue;
                if (!ev.allow_query_stable_ref_export(cid))
                    return mev("restamp-lag",
                               "budget-exceeded: query:children-stable: restamp budget exceeded; "
                               "generation torn for export (Issue #3121 / #3037 / #3000); ; // "
                               "Issue #3138: Agent recovery hint recovery: re-query after budget "
                               "window or force full restamp before reusing refs");
            }
        }
        const auto qe = begin_query_epoch(&flat); // Issue #2192
        // Issue #398: truly zero-allocation path (no local
        // vector). The result is a list of (id . gen) pairs
        // — each child takes 3 entries in ws.pairs:
        //   - (gen, nil)
        //   - (id, ^prev)
        //   - (pair_ev, ^next-list-node)
        // We pre-allocate 3*N entries directly in ws.pairs
        // (no temp vector), fill them via the callback, then
        // thread the list-node cdrs in a second O(N) walk.
        std::size_t n = flat.stable_child_count(node);
        if (n == 0)
            return end_query_epoch_maybe_result(qe, &flat, make_void(), as_query_result,
                                                /*pinned=*/true);
        const auto base = ws.pairs.size();
        // Pre-allocate 3*N slots with placeholder pairs. The
        // exact car / cdr values are filled in below; the
        // placeholders keep the indices stable.
        for (std::size_t i = 0; i < 3 * n; ++i) {
            ws.push_stamped_pair({make_void(), make_void()});
        }
        // Fill (gen, nil) and (id, ^gen-pair) for each child.
        // The list-node cdr is filled in the second loop.
        std::size_t i = 0;
        bool stamp_ok = true;
        flat.for_each_stable_child(node, [&](aura::ast::FlatAST::StableNodeRef ref) {
            // Issue #2759 / #2960: sole production isolation stamp + query counters.
            ev.stamp_query_stable_ref_export(ref);
            // Issue #3198: do not pack a nulled/lagging child as durable memory.
            if (ref.id == aura::ast::NULL_NODE) {
                stamp_ok = false;
                return;
            }
            const auto gen_idx = static_cast<int>(base + 3 * i);
            const auto pair_idx = static_cast<int>(base + 3 * i + 1);
            const auto list_idx = static_cast<int>(base + 3 * i + 2);
            // Issue #3695: pack node_gen_ from the stamped ref, not
            // workspace generation_ (occupancy identity).
            (void)ws.pairs.store_slot(
                PairSlotId::from_size(gen_idx),
                Pair{make_int(static_cast<std::int64_t>(ref.gen)), make_void()});
            (void)ws.pairs.store_slot(
                PairSlotId::from_size(pair_idx),
                Pair{make_int(static_cast<std::int64_t>(ref.id)), make_pair(gen_idx)});
            // The list-node cdr is filled below (we don't know
            // the next list-node index until the loop ends).
            (void)ws.pairs.store_slot(PairSlotId::from_size(list_idx),
                                      Pair{make_pair(pair_idx), make_void()});
            ++i;
        });
        if (!stamp_ok)
            return mev("restamp-lag",
                       "budget-exceeded: query:children-stable: restamp budget exceeded; "
                       "generation torn for export (Issue #3198 / #3121 / #3037 / #3000); ; // "
                       "Issue #3138: Agent recovery hint recovery: re-query after budget "
                       "window or force full restamp before reusing refs");
        // Thread the list-node cdrs: list[i].cdr = list[i+1]
        // for i in 0..N-2; list[N-1].cdr = nil (already set).
        for (std::size_t j = 0; j + 1 < n; ++j) {
            const auto list_idx = static_cast<int>(base + 3 * j + 2);
            const auto next_idx = static_cast<int>(base + 3 * (j + 1) + 2);
            (void)ws.pairs.store_cdr(PairSlotId::from_size(list_idx), make_pair(next_idx));
        }
        // The final result is the first list-node.
        // Issue #2933: children_stable is the SafePCVSpan pin path → pinned=1.
        return end_query_epoch_maybe_result(qe, &flat, make_pair(static_cast<int>(base + 2)),
                                            as_query_result, /*pinned=*/true);
    }};

    // Issue #249: (query :parent-stable node-id|stable-ref) — Get the
    // parent as a (node-id . generation) stable-ref pair. Returns
    // an empty list if the node has no parent.
    // Issue #2186: resolve via ensure_valid_or_refresh.
    (*q_impls)["query:parent-stable"] = PrimFn{[ws, mev, resolve_query_node_arg, &ev,
                                                begin_query_epoch, end_query_epoch_maybe_result](
                                                   const auto& a) -> EvalValue {
        std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
        if (a.empty() || !ws.workspace_flat)
            return mev("bad-arg", "usage: (query :parent-stable node-id|stable-ref)");
        bool ok = true;
        aura::ast::NodeId node = aura::ast::NULL_NODE;
        auto err = resolve_query_node_arg(a, "query:parent-stable", &ok, node);
        if (!ok)
            return err;
        auto& flat = *ws.workspace_flat;
        // Issue #2960: parent_stable is layout-only; Agent export stamps.
        auto pref = flat.parent_stable(node);
        if (pref.id == aura::ast::NULL_NODE)
            return make_void();
        // Issue #3000: gate before export_ref_safe (make_ref_layout lazy-aligns).
        if (!ev.allow_query_stable_ref_export(pref.id))
            return mev("restamp-lag",
                       "budget-exceeded: query:parent-stable: restamp budget exceeded; "
                       "generation torn for export (Issue #3121 / #3037 / #3000); ; // Issue "
                       "#3138: Agent recovery hint recovery: re-query after budget window or force "
                       "full restamp before reusing refs");
        // Issue #2404 / #2960: export_ref_safe stamps + finalize_agent_export.
        const std::uint32_t cur_fiber = static_cast<std::uint32_t>(aura_fiber_current_id());
        auto exported = ev.export_ref_safe(pref.id, /*workspace_id=*/0, cur_fiber);
        if (exported.id == aura::ast::NULL_NODE || !exported.is_valid_in(flat))
            return mev("stale-ref", "query:parent-stable: Agent export failed");
        ::aura::core::provenance::record_query_stable_ref_stamped();
        // Issue #3862: finish via end_query_epoch_maybe_result so
        // Production auto-upgrades the bare (parent-id . gen) pair to the
        // schema-2 stamped QueryResult hash (#3827-class) — Agent memory
        // never receives the layout-only pair. Soft keeps the historical
        // bare pair (AC Soft exception).
        const auto qe = begin_query_epoch(&flat);
        auto gen_pid = ws.pairs.size();
        ws.push_stamped_pair({make_int(static_cast<std::int64_t>(exported.gen)), make_void()});
        auto pair_pid = ws.pairs.size();
        ws.push_stamped_pair(
            {make_int(static_cast<std::int64_t>(exported.id)), make_pair(gen_pid)});
        EvalValue packed = make_pair(pair_pid);
        // Issue #3895 / #3259: production auto-upgrade walks a match LIST
        // (car = NodeId int or (id . gen) pair). A bare (id . gen) pair is
        // walked as two ints — id then gen-as-NodeId — and stamps a phantom
        // second match (match_count==2) when gen < flat.size(). Wrap the
        // pair as a singleton list so match_count==1 and matches[0] is the
        // parent. Soft keeps the historical bare pair.
        if (aura::compiler::typed_audit::production_defaults_active()) {
            auto list_pid = ws.pairs.size();
            ws.push_stamped_pair({packed, make_void()});
            packed = make_pair(list_pid);
        }
        return end_query_epoch_maybe_result(qe, &flat, packed, /*as_query_result=*/false);
    }};
}

// Issue #5031: handle registration phase.
void register_workspace_query_handle_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // (query :root) — Return the current workspace root node ID, or #f if no workspace
    // Issue #3896: production must not export a bare NodeId through
    // end_query_epoch — resolve/mutate refuse bare int (#3395). Finish via
    // end_query_epoch_maybe_result with a singleton match list so schema-2
    // auto-upgrade stamps the root. Soft keeps the historical bare int.
    ev.primitives().add_hidden(
        "query:root",
        [ws, mev, begin_query_epoch, end_query_epoch,
         end_query_epoch_maybe_result](const auto&) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            if (ws.workspace_flat->root == aura::ast::NULL_NODE)
                return mev("no-root", "workspace AST has no root node");
            const auto qe = begin_query_epoch(ws.workspace_flat); // Issue #2192
            auto out = make_int(static_cast<std::int64_t>(ws.workspace_flat->root));
            if (aura::compiler::typed_audit::production_defaults_active()) {
                // Issue #3896: singleton match list. Walk treats a bare int as
                // zero matches (not a pair list). Wrap so match_count==1 and
                // matches[0] is root.
                auto list_pid = ws.pairs.size();
                ws.push_stamped_pair({out, make_void()});
                out = make_pair(static_cast<int>(list_pid));
                return end_query_epoch_maybe_result(qe, ws.workspace_flat, out,
                                                    /*as_query_result=*/false);
            }
            return end_query_epoch(qe, ws.workspace_flat, out);
        });

    // Issue #2989: Agent-facing hygiene skip + SafePCVSpan pin counters.
    // Combined skip = root pattern skips + hygiene_skip_total (filter/recursive).
    // Pin count = explicit query-prim pins + FlatAST children_safe_view_count.
    sink_query_prim("query:hygiene-skip-count", [&ev](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(ev.get_query_hygiene_skip_count()));
    });
    sink_query_prim("query:safe-span-pin-count", [&ev](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(ev.get_query_safe_span_pin_count()));
    });

    // (query :node node-id|stable-ref) — Get node details as list (tag value type sym-id)
    // Issue #2186: resolve via ensure_valid_or_refresh before flat.get.
    (*q_impls)["query:node"] =
        PrimFn{[ws, mev, resolve_query_node_arg](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty())
                return mev("bad-arg", "usage: (query :node node-id|stable-ref)");
            if (!ws.workspace_flat || !ws.workspace_pool)
                return mev("no-workspace", "no workspace AST loaded");
            bool ok = true;
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            auto err = resolve_query_node_arg(a, "query:node", &ok, node);
            if (!ok)
                return err;
            auto& flat = *ws.workspace_flat;
            auto v = flat.get(node);

            // Build result: list of (tag-id value sym-name children-count kind-name).
            // Each step prepends, so the first prepended element ends up last.
            EvalValue result = make_void();

            // Issue #5249: the kind NAME, appended after the historical fields so
            // (car ...) / positional readers keep their meaning. Agents and the
            // --query CLI must not have to map an integer tag back to a node
            // kind; the name is the shared Wave B1 table kNodeTagNames.
            std::string kind_name = "<gap>";
            {
                const auto tag_i = static_cast<std::size_t>(v.tag);
                if (tag_i >= 1 && tag_i <= aura::ast::kNodeTagNameCount)
                    kind_name = std::string(aura::ast::kNodeTagNames[tag_i - 1]);
            }
            auto pid = ws.pairs.size();
            ws.push_stamped_pair({make_string(ws.string_heap.mint(kind_name)), result});
            result = make_pair(pid);

            // children-count
            pid = ws.pairs.size();
            ws.push_stamped_pair({make_int(static_cast<std::int64_t>(v.children.size())), result});
            result = make_pair(pid);

            // value (int or string content for string literals)
            if (v.has_int() && v.tag != aura::ast::NodeTag::LiteralString) {
                pid = ws.pairs.size();
                ws.push_stamped_pair({make_int_or_promote(v.int_value), result});
                result = make_pair(pid);
            } else if (v.sym_id != aura::ast::INVALID_SYM) {
                auto sym_name = std::string(ws.workspace_pool->resolve(v.sym_id));
                auto sid = ws.string_heap.mint(sym_name);
                pid = ws.pairs.size();
                ws.push_stamped_pair({make_string(sid), result});
                result = make_pair(pid);
            }

            // tag-id (integer tag == NodeTag enum value)
            pid = ws.pairs.size();
            ws.push_stamped_pair({make_int(static_cast<std::int64_t>(v.tag)), result});
            result = make_pair(pid);

            return result;
        }};
}

// Issue #5031: stable_ref registration phase.
// Issue #5031: stable-ref export registration phase.
void register_workspace_query_stable_ref_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #235 / #2404: (query :stable-ref node-id) — Returns a
    // stable reference to a node as (node-id . current-gen).
    // The stable-ref can be passed back to mutate:* primitives
    // which will verify the generation matches before applying
    // the mutation. If the generation has changed (i.e., a
    // structural mutation has happened since the ref was
    // captured), the primitive fails with a "stale-ref" error
    // instead of silently operating on a wrong node.
    //
    // Issue #2404 Agent export contract: routes through export_ref_safe
    // (stamp + validate_or_refresh) so long-lived Agent state never
    // ships a pre-mutate handle without forced refresh classification.
    //
    // The result is a 2-element list `(id . gen)` so the agent
    // can capture it as a single value and pass it through
    // multi-round edit pipelines.
    ev.primitives().add_hidden(
        "query:stable-ref",
        [ws, mev, &ev, begin_query_epoch, end_query_epoch_maybe_result,
         resolve_query_node_arg](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty() || (!is_int(a[0]) && !is_pair(a[0]) && !is_hash(a[0])))
                return mev("bad-arg", "usage: (query :stable-ref node-id)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto& flat = *ws.workspace_flat;
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            // Issue #4106: production resolves the operand through the shared
            // gate before any stamp — a bare int is occupancy, not identity,
            // and is rejected with the #3395 stale-ref face (a remembered int
            // must never mint a fresh green stamp of whoever occupies the
            // slot after a recycle). Packed v2 StableNodeRef / schema-2
            // QueryResult operands resolve through unpack_query_stable_ref /
            // resolve_query_result_match with the non-refresh rule (Issue
            // #3661). Face order matches query:as-stable-ref (#3425): the
            // torn gate wins over the bare-int reject, so production + torn
            // keeps the structured restamp-lag face (#3230 / #3259 compose).
            // Soft keeps the historical bare-int mint.
            if (aura::compiler::typed_audit::production_defaults_active()) {
                if (is_int(a[0])) {
                    const auto raw = static_cast<aura::ast::NodeId>(as_int(a[0]));
                    if (raw >= flat.size())
                        return mev("out-of-range", "node ID " + std::to_string(raw) +
                                                       " >= flat size " +
                                                       std::to_string(flat.size()));
                    if (!ev.allow_query_stable_ref_export(raw))
                        return mev("restamp-lag",
                                   "recovery: re-query after budget window or force full "
                                   "restamp before reusing refs; "
                                   "budget-exceeded: query:stable-ref: restamp budget exceeded; "
                                   "generation torn for export (Issue #3121 / #3037 / #3000)");
                    ev.bump_raw_nodeid_usage_in_primitives_count();
                    return mev("stale-ref",
                               "query:stable-ref: raw node-id rejected under production; "
                               "use packed v2 StableNodeRef or QueryResult match (Issue "
                               "#3395)");
                }
                bool ok = true;
                auto rerr = resolve_query_node_arg(a, "query:stable-ref", &ok, node);
                if (!ok)
                    return rerr;
            } else {
                if (!is_int(a[0]))
                    return mev("bad-arg", "usage: (query :stable-ref node-id)");
                node = static_cast<aura::ast::NodeId>(as_int(a[0]));
                if (node >= flat.size())
                    return mev("out-of-range", "node ID " + std::to_string(node) +
                                                   " >= flat size " + std::to_string(flat.size()));
            }
            // Issue #3000 / Issue #3487: gate before export_ref_safe so a skipped
            // restamp cannot ship a stamped-green pre-mutate generation.
            // Latch==1 ORs the hard face inside allow (even if defaults flipped).
            if (!ev.allow_query_stable_ref_export(node))
                return mev("restamp-lag",
                           "recovery: re-query after budget window or force full "
                           "restamp before reusing refs; "
                           "budget-exceeded: query:stable-ref: restamp budget exceeded; "
                           "generation torn for export (Issue #3121 / #3037 / #3000)");
            // Issue #738 / #1630 / #2404 / #2960: export_ref_safe stamps + finalize
            // (sole Agent export path); query counter tracks the stamp.
            std::uint32_t layer = 0;
            if (ev.workspace_tree()) {
                auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree());
                layer = wt->active_idx();
            }
            const std::uint32_t cur_fiber = static_cast<std::uint32_t>(aura_fiber_current_id());
            auto ref = ev.export_ref_safe(node, layer, cur_fiber);
            if (ref.id == aura::ast::NULL_NODE || !ref.is_valid_in(flat))
                return mev("stale-ref",
                           "query:stable-ref: Agent export validate_or_refresh failed");
            // Issue #3862: bracket the Agent-memory handoff — production must
            // never hand a layout-only (id . gen) pair as durable memory.
            // Thin bracket (post-export): no error path inside, no epoch leak.
            const auto qe = begin_query_epoch(&flat);
            // Issue #2960: export_ref_safe already stamped via make_stamped_safe_ref;
            // count as query stable export stamp (primary path — residual 0).
            ::aura::core::provenance::record_query_stable_ref_stamped();
            ev.pin_stable_ref_for_cow_boundary(ref);
            // Issue #3862: finish via end_query_epoch_maybe_result so
            // Production auto-upgrades the bare (node-id . gen) pair to the
            // schema-2 stamped QueryResult hash (#3827-class) — Agent
            // memory never receives the layout-only pair. Soft keeps the
            // historical bare pair (AC Soft exception).
            auto gen_pid = ws.pairs.size();
            ws.push_stamped_pair({make_int(static_cast<std::int64_t>(ref.gen)), make_void()});
            auto pair_pid = ws.pairs.size();
            ws.push_stamped_pair({make_int(static_cast<std::int64_t>(ref.id)), make_pair(gen_pid)});
            EvalValue packed = make_pair(pair_pid);
            // Issue #3895 / #3259: production auto-upgrade walks a match LIST
            // (car = NodeId int or (id . gen) pair). A bare (id . gen) pair is
            // walked as two ints — id then gen-as-NodeId — and stamps a phantom
            // second match (match_count==2) when gen < flat.size(). Wrap the
            // pair as a singleton list so match_count==1 and matches[0] is the
            // target. Soft keeps the historical bare pair.
            if (aura::compiler::typed_audit::production_defaults_active()) {
                auto list_pid = ws.pairs.size();
                ws.push_stamped_pair({packed, make_void()});
                packed = make_pair(list_pid);
            }
            return end_query_epoch_maybe_result(qe, &flat, packed, /*as_query_result=*/false);
        });
}

// Issue #5031: ensure-ref recovery registration phase.
void register_workspace_query_ensure_ref_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #2404: (query :ensure-ref node-id|stable-ref) — force
    // validate_or_refresh on an Agent-held handle and return a diagnostic
    // hash: valid / id / gen / refreshed / provenance snapshot keys +
    // schema-2404. Soft path: already-valid is metric-only (export-valid).
    ev.primitives().add_hidden(
        "query:ensure-ref", [ws, mev, &ev, resolve_query_node_arg](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty())
                return mev("bad-arg", "usage: (query :ensure-ref node-id|stable-ref)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto& flat = *ws.workspace_flat;

            // Issue #4106: shared valid=0 diagnostic face for the production
            // refusals (bare-int occupancy reject in the is_int arm below; packed
            // stale non-refresh at the export site) — exact field set of the
            // historical !exported hash, so Agents see one refusal shape. Never
            // mints a stamp of the current occupant.
            auto refuse_valid0 = [&](aura::ast::NodeId id, std::uint16_t gen,
                                     bool from_packed) -> EvalValue {
                auto* ht = FlatHashTable::create(::aura::scale::kBits32);
                if (!ht)
                    return make_void();
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                auto hcap = ht->capacity;
                auto insert_kv = [&](const char* k_str, std::int64_t v) {
                    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                    for (const char* p = k_str; *p; ++p)
                        h = (h ^ static_cast<std::uint8_t>(*p)) *
                            ::aura::compiler::stats::kFnvPrime;
                    const auto fp = ::aura::compiler::hash::fingerprint(h);
                    for (std::size_t at = 0; at < hcap; ++at) {
                        auto idx = ((h >> 1) + at) & (hcap - 1);
                        if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                            meta[idx] = fp;
                            auto kidx = ws.string_heap.mint(k_str);
                            keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                            vals[idx] = make_int(v).val;
                            ht->size++;
                            return;
                        }
                    }
                };
                insert_kv("valid", 0);
                insert_kv("id", static_cast<std::int64_t>(id));
                insert_kv("gen", static_cast<std::int64_t>(gen));
                insert_kv("refreshed", 0);
                insert_kv("from-packed", from_packed ? 1 : 0);
                (insert_kv("schema-2404", ::aura::scale::kLiteralDHA),
                 insert_kv("schema-edsl-query-consume-via-ensure-compat",
                           ::aura::scale::kLiteralDHA));
                (insert_kv("issue-2404", ::aura::scale::kLiteralDHA),
                 insert_kv("signature-edsl-query-consume-via-ensure-compat",
                           ::aura::scale::kLiteralDHA));
                insert_kv("stable-ref-export-wired", 1);
                insert_kv("restamp-generation-torn", flat.restamp_generation_torn() ? 1 : 0);
                (insert_kv("schema-3058", aura::ast::kUnifiedRestampQueryVisibleIssue),
                 insert_kv("schema-aura-ast-k-unified-restamp-query-visible",
                           aura::ast::kUnifiedRestampQueryVisibleIssue));
                (insert_kv("issue-3058", aura::ast::kUnifiedRestampQueryVisibleIssue),
                 insert_kv("signature-aura-ast-k-unified-restamp-query-visible",
                           aura::ast::kUnifiedRestampQueryVisibleIssue));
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

            aura::ast::FlatAST::StableNodeRef held{};
            bool from_packed = false;
            if (is_int(a[0])) {
                auto node = static_cast<aura::ast::NodeId>(as_int(a[0]));
                if (node >= flat.size())
                    return mev("out-of-range", "node ID out of range");
                std::uint32_t layer = 0;
                if (ev.workspace_tree()) {
                    auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree());
                    layer = wt->active_idx();
                }
                const std::uint32_t cur_fiber = static_cast<std::uint32_t>(aura_fiber_current_id());
                // Issue #3230 / Issue #3487: torn/budget before make_safe_ref_layout.
                if (!ev.allow_query_stable_ref_export(node))
                    return mev("restamp-lag",
                               "recovery: re-query after budget window or force full "
                               "restamp before reusing refs; "
                               "budget-exceeded: query:ensure-ref: restamp budget exceeded; "
                               "generation torn for export (Issue #3230 / #3121 / #3058 / #3037)");
                // Issue #4106: production — a bare int is occupancy, not identity.
                // Never mint a green stamp of the current occupant: refuse with
                // the diagnostic valid=0 face (no make_stamped_safe_ref / export
                // runs on the unstamped int; the #3395 face in this primitive's
                // ensure-ref shape). Soft keeps the historical stamp.
                if (aura::compiler::typed_audit::production_defaults_active())
                    return refuse_valid0(node, /*gen=*/0, /*from_packed=*/false);
                held = ev.make_stamped_safe_ref(node, layer, cur_fiber);
            } else if (is_pair(a[0])) {
                from_packed = true;
                auto outer = ws.pairs.load_slot(PairSlotId::from_size(as_pair_idx(a[0])));
                if (!is_int(outer.car) || !is_pair(outer.cdr))
                    return mev("bad-arg", "stable-ref shape: (id . (gen . _))");
                auto inner = ws.pairs.load_slot(PairSlotId::from_size(as_pair_idx(outer.cdr)));
                if (!is_int(inner.car))
                    return mev("bad-arg", "stable-ref gen must be int");
                held.id = static_cast<aura::ast::NodeId>(as_int(outer.car));
                held.gen = static_cast<std::uint16_t>(as_int(inner.car));
                // Partial packed form: remake stamp then refresh.
                std::uint32_t layer = 0;
                if (ev.workspace_tree()) {
                    auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree());
                    layer = wt->active_idx();
                }
                const std::uint32_t cur_fiber = static_cast<std::uint32_t>(aura_fiber_current_id());
                // Issue #3230: torn/budget before make_safe_ref_layout.
                if (!ev.allow_query_stable_ref_export(held.id))
                    return mev("restamp-lag",
                               "recovery: re-query after budget window or force full "
                               "restamp before reusing refs; "
                               "budget-exceeded: query:ensure-ref: restamp budget exceeded; "
                               "generation torn for export (Issue #3230 / #3121 / #3058 / #3037)");
                // Preserve captured gen for staleness; stamp fiber/tenant.
                auto stamped = ev.make_stamped_safe_ref(held.id, layer, cur_fiber);
                // If packed gen is older, force stale so refresh path runs.
                if (held.gen != 0 && held.gen != stamped.gen) {
                    stamped.gen = held.gen;
                    // wrap 0 allows refresh across gen mismatch (legacy pack).
                    // Issue #4106: production never zeroes wrap_epoch — the
                    // non-refresh rule (Issue #3661) refuses valid=0 at the
                    // export site below instead of silently refreshing across
                    // the held gen. Soft keeps the legacy-pack refresh.
                    if (!aura::compiler::typed_audit::production_defaults_active())
                        stamped.wrap_epoch = 0;
                }
                held = stamped;
            } else if (is_hash(a[0]) && aura::compiler::typed_audit::production_defaults_active()) {
                // Issue #4106: production accepts a schema-2 QueryResult match
                // through the shared resolve gate (validated identity — never an
                // unstamped int); the ensure report then reflects the live ref.
                bool ok = true;
                aura::ast::NodeId rnode = aura::ast::NULL_NODE;
                auto rerr = resolve_query_node_arg(a, "query:ensure-ref", &ok, rnode);
                if (!ok)
                    return rerr;
                std::uint32_t layer = 0;
                if (ev.workspace_tree()) {
                    auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree());
                    layer = wt->active_idx();
                }
                const std::uint32_t cur_fiber = static_cast<std::uint32_t>(aura_fiber_current_id());
                held = ev.make_stamped_safe_ref(rnode, layer, cur_fiber);
            } else {
                return mev("bad-arg", "usage: (query :ensure-ref node-id|stable-ref)");
            }

            // Issue #3058: over-budget torn — do not stamp-green a
            // pre-restamp gen. Production reject (same restamp-lag face
            // as query:stable-ref). Soft: allow returns true + hash
            // still reports restamp-generation-torn.
            if (!ev.allow_query_stable_ref_export(held.id))
                return mev(
                    "restamp-lag",
                    "budget-exceeded: query:ensure-ref: restamp budget exceeded; "
                    "generation torn for export (Issue #3121 / #3058 / #3037); ; // Issue "
                    "#3138: Agent recovery hint recovery: re-query after budget window or force "
                    "full restamp before reusing refs");
            const bool was_valid = held.is_valid_in(flat);
            // Issue #4106: production non-refresh rule (same non-refresh rule as
            // resolve_query_node_arg, Issue #3661) — a stale packed gen fails
            // valid=0 with refreshed=0; export_held_ref's auto-refresh (policy
            // default true) must not silently rebind Agent memory to the new
            // generation. Soft keeps the refresh.
            if (aura::compiler::typed_audit::production_defaults_active() && !was_valid)
                return refuse_valid0(held.id, held.gen, from_packed);
            auto exported = ev.export_held_ref(held);
            // Build result hash via FlatHashTable (same pattern as obs stats).
            auto* ht = FlatHashTable::create(::aura::scale::kBits32);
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
                        auto kidx = ws.string_heap.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
            };
            if (!exported) {
                insert_kv("valid", 0);
                insert_kv("id", static_cast<std::int64_t>(held.id));
                insert_kv("gen", static_cast<std::int64_t>(held.gen));
                insert_kv("refreshed", 0);
                insert_kv("from-packed", from_packed ? 1 : 0);
                (insert_kv("schema-2404", ::aura::scale::kLiteralDHA),
                 insert_kv("schema-edsl-query-consume-via-ensure-compat",
                           ::aura::scale::kLiteralDHA));
                (insert_kv("issue-2404", ::aura::scale::kLiteralDHA),
                 insert_kv("signature-edsl-query-consume-via-ensure-compat",
                           ::aura::scale::kLiteralDHA));
                insert_kv("stable-ref-export-wired", 1);
                insert_kv("restamp-generation-torn", flat.restamp_generation_torn() ? 1 : 0);
                (insert_kv("schema-3058", aura::ast::kUnifiedRestampQueryVisibleIssue),
                 insert_kv("schema-aura-ast-k-unified-restamp-query-visible",
                           aura::ast::kUnifiedRestampQueryVisibleIssue));
                (insert_kv("issue-3058", aura::ast::kUnifiedRestampQueryVisibleIssue),
                 insert_kv("signature-aura-ast-k-unified-restamp-query-visible",
                           aura::ast::kUnifiedRestampQueryVisibleIssue));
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
            insert_kv("valid", 1);
            insert_kv("id", static_cast<std::int64_t>(exported->id));
            insert_kv("gen", static_cast<std::int64_t>(exported->gen));
            insert_kv("refreshed", was_valid ? 0 : 1);
            insert_kv("from-packed", from_packed ? 1 : 0);
            insert_kv("fiber-id", static_cast<std::int64_t>(exported->fiber_id));
            insert_kv("tenant-id", static_cast<std::int64_t>(exported->tenant_id));
            insert_kv("wrap-epoch", static_cast<std::int64_t>(exported->wrap_epoch));
            (insert_kv("schema-2404", ::aura::scale::kLiteralDHA),
             insert_kv("schema-edsl-query-consume-via-ensure-compat", ::aura::scale::kLiteralDHA));
            (insert_kv("issue-2404", ::aura::scale::kLiteralDHA),
             insert_kv("signature-edsl-query-consume-via-ensure-compat",
                       ::aura::scale::kLiteralDHA));
            insert_kv("stable-ref-export-wired", 1);
            insert_kv("restamp-generation-torn", flat.restamp_generation_torn() ? 1 : 0);
            (insert_kv("schema-3058", aura::ast::kUnifiedRestampQueryVisibleIssue),
             insert_kv("schema-aura-ast-k-unified-restamp-query-visible",
                       aura::ast::kUnifiedRestampQueryVisibleIssue));
            (insert_kv("issue-3058", aura::ast::kUnifiedRestampQueryVisibleIssue),
             insert_kv("signature-aura-ast-k-unified-restamp-query-visible",
                       aura::ast::kUnifiedRestampQueryVisibleIssue));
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

// Issue #5031: ref validity registration phase.
void register_workspace_query_ref_valid_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #347 follow-up #1 / #393 / Issue #3767: (query :ref-valid?
    // stable-ref). Production packed v2 / QueryResult uses
    // unpack_query_stable_ref + FlatAST::is_valid (wrap + cow fence)
    // and capability tenant (same InvalidTenant face as
    // query_result_is_fresh_with_refs). Do not call is_valid_id_gen(id, gen)
    // with default wrap 0 under production_defaults.
    // Soft: historical (id . gen) is_valid_id_gen (zero extra atomics).
    ev.primitives().add_hidden(
        "query:ref-valid?", [ws, mev, &ev, unpack_query_stable_ref](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty())
                return mev("bad-arg", "usage: (query :ref-valid? stable-ref)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto& flat = *ws.workspace_flat;
            if (aura::compiler::typed_audit::production_defaults_active()) {
                if (is_hash(a[0])) {
                    using aura::compiler::query_result_decode::HashNodeKind;
                    using aura::compiler::query_result_decode::parse_query_result_match_index;
                    using aura::compiler::query_result_decode::resolve_query_result_match;
                    auto hr = resolve_query_result_match(
                        a[0], ws.string_heap, ws.pairs, flat, ev.capability_tenant_id(),
                        // Issue #4438: same per-Agent mint as the mutate hash arm.
                        static_cast<std::uint64_t>(ev.agent_scoped_fiber_id()), "query:ref-valid?",
                        parse_query_result_match_index(a, ws.keyword_table));
                    return make_bool(hr.kind == HashNodeKind::Ok);
                }
                if (!is_pair(a[0]))
                    return mev("bad-arg", "usage: (query :ref-valid? packed-v2-or-query-result)");
                auto packed = unpack_query_stable_ref(a[0]);
                if (!packed)
                    return make_bool(false);
                const auto& ref = *packed;
                const auto cur_tenant = ev.capability_tenant_id();
                if (cur_tenant != 0 && ref.tenant_id != cur_tenant)
                    return make_bool(false);
                // Issue #4438: tenant 0 under Restricted+MT consults occupancy.
                // A foreign non-zero fiber denies even when the tenant matches.
                if (ref.tenant_id == 0) {
                    auto probe = ref;
                    if (!ev.restamp_read_ref(probe, "query:ref-valid?"))
                        return make_bool(false);
                }
                const auto cur_fiber = ev.agent_scoped_fiber_id();
                if (cur_fiber != 0 && ref.fiber_id != 0 && ref.fiber_id != cur_fiber)
                    return make_bool(false);
                if (ref.workspace_id != 0)
                    return make_bool(ref.is_valid_in_layer(flat, ref.workspace_id));
                return make_bool(flat.is_valid(ref));
            }
            if (!is_pair(a[0]))
                return mev("bad-arg", "usage: (query :ref-valid? (id . gen))");
            auto outer = ws.pairs.load_slot(PairSlotId::from_size(as_pair_idx(a[0])));
            if (!is_int(outer.car))
                return mev("bad-arg", "stable-ref car must be a node id (int)");
            auto id = static_cast<aura::ast::NodeId>(as_int(outer.car));
            if (!is_pair(outer.cdr))
                return mev("bad-arg", "stable-ref cdr must be a pair (gen . nil)");
            auto inner = ws.pairs.load_slot(PairSlotId::from_size(as_pair_idx(outer.cdr)));
            if (!is_int(inner.car))
                return mev("bad-arg", "stable-ref gen must be an int");
            auto gen = static_cast<std::uint16_t>(as_int(inner.car));
            return make_bool(flat.is_valid_id_gen(id, gen));
        });
}


// Issue #5031: lookup registration phase.
void register_workspace_query_lookup_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // (query :calls name) — Find all call sites of a named function
    // Issue #4088: the bare NodeId list exit now finishes via
    // end_query_epoch_maybe_result — Production auto-upgrades the list to
    // the schema-2 stamped hash (an Agent holding bare NodeIds across
    // rounds reads the occupant after slot reuse, never the node it
    // captured); Soft keeps the historical bare list (zero-cost).
    ev.primitives().add_hidden(
        "query:calls",
        [ws, mev, &ev, begin_query_epoch,
         end_query_epoch_maybe_result](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            // Issue #278 follow-up: 0-arg call returns ALL
            // call sites in the workspace (regardless of
            // callee). 1-arg call (legacy) still filters by
            // the named function — preserves pre-#278 caller
            // contracts.
            if (a.size() > 1 || (a.size() == 1 && !is_string(a[0])))
                return mev("bad-arg", "usage: (query :calls) or (query :calls name)");
            if (!ws.workspace_flat || !ws.workspace_pool)
                return mev("no-workspace", "no workspace AST loaded");
            aura::ast::SymId sym = aura::ast::INVALID_SYM;
            if (a.size() == 1) {
                auto idx = as_string_idx(a[0]);
                if (idx >= ws.string_heap.size())
                    return mev("bad-arg", "name string index out of range");
                auto& flat = *ws.workspace_flat;
                (void)flat;
                auto name = ws.string_heap[idx];
                // Phase 2.5.0: route via ws.canonical_pool() (== workspace_pool, explicit).
                sym = ws.canonical_pool()->intern(name);
            }
            auto& flat = *ws.workspace_flat;
            const auto qe = begin_query_epoch(&flat); // Issue #2192 / #4088
            EvalValue result = make_void();
            // Issue #6122: route 1-arg (query :calls name) through DefUseIndex::callers_of_
            // and 0-arg (query :calls) through tag-arity Call buckets, filtering detached
            // subtrees (#4364) via O(depth) parent_of reachability instead of full-tree DFS.
            const bool has_live_root = flat.root != aura::ast::NULL_NODE &&
                                       flat.root < flat.size() && !flat.is_free_slot(flat.root);
            std::vector<aura::ast::NodeId> candidates =
                (sym != aura::ast::INVALID_SYM && has_live_root)
                    ? ev.query_callers_indexed(sym)
                    : ev.snapshot_tag_all_arities(
                          static_cast<std::uint32_t>(aura::ast::NodeTag::Call), /*trigger=*/0,
                          /*skip_macro_introduced=*/false);
            std::vector<aura::ast::NodeId> matched;
            matched.reserve(candidates.size());
            for (aura::ast::NodeId id : candidates) {
                if (id >= flat.size())
                    continue;
                // Issue #4162: skip free/ghost orphan slots (#1299/#1300
                // pattern) — free_orphan_nodes_from leaves tag_ in place,
                // so a tombstone Call must not match and get stamped into
                // the production schema-2 QueryResult.
                if (flat.is_free_slot(id))
                    continue;
                // Issue #4364: detached body of a replaced define.
                if (!is_reachable_from_root(flat, id))
                    continue;
                auto v = flat.get(id);
                if (v.tag != aura::ast::NodeTag::Call || v.children.empty())
                    continue;
                if (sym != aura::ast::INVALID_SYM) {
                    auto callee = flat.get(v.child(0));
                    if (callee.tag != aura::ast::NodeTag::Variable || callee.sym_id != sym)
                        continue;
                }
                matched.push_back(id);
            }
            std::sort(matched.begin(), matched.end());
            matched.erase(std::unique(matched.begin(), matched.end()), matched.end());
            for (aura::ast::NodeId id : matched) {
                auto pid = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                result = make_pair(pid);
            }
            // Issue #4088: Production auto-upgrades to the schema-2 stamped
            // hash inside end_query_epoch_maybe_result; Soft keeps the bare list.
            return end_query_epoch_maybe_result(qe, &flat, result, /*as_query_result=*/false);
        });

    // Issue #278: (query :defines) — return all define
    // sites in the workspace. 0-arg returns every
    // (define ...) node regardless of name. 1-arg
    // filters by name (preserves the (query :calls name)
    // symmetry for AI agent workflows).
    // Issue #4088: finish via end_query_epoch_maybe_result (was the bare
    // end_query_epoch) — Production auto-upgrades to the schema-2 stamped
    // hash; Soft keeps the historical bare list.
    ev.primitives().add_hidden(
        "query:defines",
        [ws, mev, &ev, begin_query_epoch, end_query_epoch,
         end_query_epoch_maybe_result](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            // Issue #5249: (query :defines :records [name]) is the program
            // semantic view — one record per definition with public keys only
            // (see build_define_records). Plain (query :defines) keeps the
            // historical id list / schema-2 QueryResult contract unchanged.
            bool as_records = false;
            bool have_name = false;
            EvalValue name_arg = make_void();
            for (std::size_t ai = 0; ai < a.size(); ++ai) {
                if (is_string(a[ai])) {
                    if (have_name)
                        return mev("bad-arg", "usage: (query :defines [:records] [name])");
                    name_arg = a[ai];
                    have_name = true;
                    continue;
                }
                if (is_keyword(a[ai])) {
                    auto kidx = as_keyword_idx(a[ai]);
                    if (kidx < ws.keyword_table.size() && ws.keyword_table[kidx] == ":records") {
                        as_records = true;
                        continue;
                    }
                }
                return mev("bad-arg", "usage: (query :defines [:records] [name])");
            }
            aura::ast::SymId sym = aura::ast::INVALID_SYM;
            if (have_name && ws.workspace_pool) {
                auto idx = as_string_idx(name_arg);
                if (idx >= ws.string_heap.size())
                    return mev("bad-arg", "name string index out of range");
                sym = ws.canonical_pool()->intern(ws.string_heap[idx]);
            }
            auto& flat = *ws.workspace_flat;
            if (as_records) {
                const auto rqe = begin_query_epoch(&flat); // Issue #2192
                // A record list is a program view, not a QueryResult: it is
                // finished through the epoch fence but never upgraded to the
                // internal-key hash (#4088 covers the id-list exits only).
                // The captured state copy is const inside this lambda; the
                // builder appends pairs through push_stamped_pair, so hand it
                // a mutable copy (the copy is a struct of arena references).
                auto ws_mut = ws;
                return end_query_epoch(rqe, &flat, build_define_records(ws_mut, ev, sym));
            }
            const auto qe = begin_query_epoch(&flat); // Issue #2192
            EvalValue result = make_void();
            // Issue #6122: named lookup via defines_for_sym, unnamed via all_defines().
            const auto defines =
                (sym != aura::ast::INVALID_SYM) ? flat.defines_for_sym(sym) : flat.all_defines();
            for (aura::ast::NodeId id : defines) {
                auto pid = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                result = make_pair(pid);
            }
            // Issue #4088: Production auto-upgrade inside end_query_epoch_maybe_result
            // (was the bare end_query_epoch — schema-1 list leak).
            return end_query_epoch_maybe_result(qe, &flat, result, /*as_query_result=*/false);
        });
}

// Issue #5031: lookup_nav registration phase.
void register_workspace_query_lookup_nav_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #4344: (define-lookup name) — Soft goto-def API for editor
    // agents. Resolves workspace Define nodes by name and returns one
    // (id line col) record per match (redefinitions / shadowing yield
    // multiple entries); empty (void-terminated) list when the name has
    // no define. NodeView carries the parse line/col, so callers jump
    // without re-tokenizing. Same epoch contract as query:defines
    // (#2192/#4088: finish via end_query_epoch_maybe_result).
    add("define-lookup",
        [ws, mev, begin_query_epoch, end_query_epoch_maybe_result](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.size() != 1 || !is_string(a[0]))
                return mev("bad-arg", "usage: (define-lookup name)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto idx = as_string_idx(a[0]);
            if (idx >= ws.string_heap.size())
                return mev("bad-arg", "name string index out of range");
            const auto sym = ws.canonical_pool()->intern(ws.string_heap[idx]);
            auto& flat = *ws.workspace_flat;
            const auto qe = begin_query_epoch(&flat); // Issue #2192
            EvalValue result = make_void();
            for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
                // Issue #1299/#1300: skip free/ghost orphan slots after rollback.
                if (flat.is_free_slot(id))
                    continue;
                auto v = flat.get(id);
                if (v.tag != aura::ast::NodeTag::Define || v.sym_id != sym)
                    continue;
                // Record = (id line col name-line name-col); prepend-built in
                // the ws.pairs arena, same list shape as the query:defines
                // results. Issue #5249: the trailing pair is the span of the
                // definition-name token — goto-definition and rename land on
                // the name, not on the form head (line/col). 0 0 means the
                // AST carries no name token (restored pre-#5249 image).
                EvalValue rec = make_void();
                auto p0 = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(v.name_col)), rec});
                rec = make_pair(p0);
                auto pn = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(v.name_line)), rec});
                rec = make_pair(pn);
                auto p1 = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(v.col)), rec});
                rec = make_pair(p1);
                auto p2 = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(v.line)), rec});
                rec = make_pair(p2);
                auto p3 = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), rec});
                rec = make_pair(p3);
                auto p4 = ws.pairs.size();
                ws.push_stamped_pair({rec, result});
                result = make_pair(p4);
            }
            // Issue #4088: Production auto-upgrade inside
            // end_query_epoch_maybe_result; Soft keeps the bare list.
            return end_query_epoch_maybe_result(qe, &flat, result, /*as_query_result=*/false);
        });

    // Issue #4345: (query :code) — return the workspace's authoritative
    // source text (the live reader after any mutate). Editor agents view
    // the loaded buffer without a side channel; empty source is a
    // no-workspace error, not a silent empty string.
    ev.primitives().add_hidden("query:code", [ws, mev, &ev](const auto& a) -> EvalValue {
        std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
        if (!a.empty())
            return mev("bad-arg", "usage: (query :code)");
        auto text = ev.authoritative_workspace_source();
        if (text.empty())
            return mev("no-workspace", "no workspace source loaded");
        return make_string(ws.string_heap.mint(std::move(text)));
    });

    // Issue #4345: (query :node-types) — census of NodeTag kinds in the
    // workspace flat AST as ((tag-name . count) ...) in tag order. The
    // std/query discovery pattern recommended this name but no prim
    // bound it; tag names come from the shared Wave B1 table (empty
    // slots skipped).
    ev.primitives().add_hidden(
        "query:node-types",
        [ws, mev, begin_query_epoch, end_query_epoch_maybe_result](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (!a.empty())
                return mev("bad-arg", "usage: (query :node-types)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto& flat = *ws.workspace_flat;
            const auto qe = begin_query_epoch(&flat); // Issue #2192
            std::array<std::int64_t, aura::ast::kNodeTagNameCount> census{};
            for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
                // Issue #1299/#1300: skip free/ghost orphan slots after rollback.
                if (flat.is_free_slot(id))
                    continue;
                auto v = flat.get(id);
                const auto tag = static_cast<int>(v.tag);
                if (tag > 0 && tag < static_cast<int>(aura::ast::kNodeTagNameCount))
                    ++census[static_cast<std::size_t>(tag)];
            }
            EvalValue result = make_void();
            for (int tag = 1; tag < static_cast<int>(aura::ast::kNodeTagNameCount); ++tag) {
                const auto count = census[static_cast<std::size_t>(tag)];
                if (count == 0)
                    continue;
                const auto& name = aura::ast::kNodeTagNames[static_cast<std::size_t>(tag)];
                if (name.empty())
                    continue;
                const auto namev = make_string(ws.string_heap.mint(std::string(name)));
                const auto p1 = ws.pairs.size();
                ws.push_stamped_pair({namev, make_int(count)});
                const auto rec = make_pair(p1);
                const auto p2 = ws.pairs.size();
                ws.push_stamped_pair({rec, result});
                result = make_pair(p2);
            }
            // Issue #4088: Production auto-upgrade inside
            // end_query_epoch_maybe_result; Soft keeps the bare list.
            return end_query_epoch_maybe_result(qe, &flat, result, /*as_query_result=*/false);
        });

    // ═══════════════════════════════════════════════════════════════
    // P1: Query/Transform EDSL 扩展
    // ═══════════════════════════════════════════════════════════════

    // (query :parent node-id|stable-ref) — Find parent node IDs (nodes whose children include this
    // ID) Issue #2186: resolve target via ensure_valid_or_refresh.
    // Issue #3827: finish via end_query_epoch_maybe_result (schema-2 under
    // Production; Soft bare list unchanged). Same multi-round memory hole as
    // query:children — bare NodeId lists must not be durable Agent memory.
    (*q_impls)["query:parent"] = PrimFn{[ws, mev, resolve_query_node_arg, begin_query_epoch,
                                         end_query_epoch_maybe_result,
                                         pin_query_children](const auto& a) -> EvalValue {
        std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
        if (a.empty())
            return mev("bad-arg", "usage: (query :parent node-id|stable-ref [:as-query-result])");
        if (!ws.workspace_flat)
            return mev("no-workspace", "no workspace AST loaded");
        bool ok = true;
        aura::ast::NodeId target = aura::ast::NULL_NODE;
        auto err = resolve_query_node_arg(a, "query:parent", &ok, target);
        if (!ok)
            return err;
        // Issue #2933 / #3827: optional QueryResult; Production auto-upgrades.
        bool as_query_result = false;
        for (std::size_t ai = 1; ai < a.size(); ++ai) {
            if (!is_keyword(a[ai]))
                continue;
            auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ws.keyword_table.size())
                continue;
            auto kw = ws.keyword_table[kidx];
            if (kw == ":as-query-result" || kw == ":query-result") {
                as_query_result = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        as_query_result = as_bool(a[ai + 1]);
                    else
                        as_query_result = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
            }
        }
        auto& flat = *ws.workspace_flat;
        const auto qe = begin_query_epoch(&flat); // Issue #2192
        EvalValue result = make_void();
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            // Issue #2989: SafePCVSpan pin, not raw NodeView.children.
            auto kids = pin_query_children(flat, id);
            for (std::size_t ci = 0; ci < kids.size(); ++ci) {
                if (kids[ci] == target) {
                    auto pid = ws.pairs.size();
                    ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                    result = make_pair(pid);
                    break;
                }
            }
        }
        // Issue #3827: schema-2 under Production via maybe_result.
        return end_query_epoch_maybe_result(qe, &flat, result, as_query_result);
    }};

    // Issue #1449 / Tier-1 demotion: (query:siblings) removed from the public
    // engine registry. Compose the engine forms instead (the std/compat
    // shim was removed in #5710):
    //   (filter (lambda (s) (not (= s n))) (query :children (query :parent n)))

    // ═══════════════════════════════════════════════════════════════
    // P8a: Query/Transform EDSL — combined filter/where (P1)
    // ═══════════════════════════════════════════════════════════════

    // (where :field value) — Create a predicate for query:filter.
    // Supported fields:
    //   :node-type  — match NodeTag name (e.g. 'Call, 'Define, 'LiteralInt)
    //   :callee     — for Call nodes, match callee Variable name
    //   :has-param  — node has a parameter with given name
    //   :defined-by — node is a Define with given name
    //   :tag        — alias for :node-type
    //   :has-child  — node has at least one child with the given NodeTag name
    //   :depth      — node is at the given depth from root (e.g. "0" = root)
    //   :marker     — Issue #244: match SyntaxMarker name
    //   :syntax-marker — Issue #267: alias for :marker
    //                 ("User" / "MacroIntroduced" / "BoolLiteral").
    //                 Useful for EDSL queries that want to operate
    //                 only on macro-introduced code, or only on
    //                 user-written code, after hygienic macro
    //                 expansion.
    //
    // Returns a predicate descriptor (a tagged pair) that query:filter
    // applies to each candidate node.
    ev.primitives().add_hidden("query:where", [ws, mev](const auto& a) -> EvalValue {
        std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
        if (a.size() < 2 || !is_keyword(a[0]) || !is_string(a[1]))
            return mev("bad-arg", "usage: (where :field-name value-string)");
        if (!ws.workspace_flat || !ws.workspace_pool)
            return mev("no-workspace", "no workspace AST loaded");
        auto field_idx = as_keyword_idx(a[0]);
        if (field_idx >= ws.keyword_table.size())
            return mev("bad-arg", "unknown keyword");
        auto val_idx = as_string_idx(a[1]);
        if (val_idx >= ws.string_heap.size())
            return mev("bad-arg", "value string index out of range");
        // Issue #1070: reuse the existing keyword index (no duplicate
        // keyword_table push). Predicate is (field-keyword . value-string);
        // drop dead val_sym intern that was never consumed.
        // Issue #5856: mint straight from the slot's view (no temporary).
        auto val_string_idx = ws.string_heap.mint(ws.string_heap.view_at(val_idx));

        auto val_pair = ws.pairs.size();
        ws.push_stamped_pair({make_keyword(field_idx), make_string(val_string_idx)});
        return make_pair(val_pair);
    });
}

// Issue #5031: filter registration phase.
// Issue #425 / #2525 / #244: parsed (where :field value) predicate for query:filter.
struct WorkspaceFilterPredicate {
    std::string field;
    std::string value;
};

// Issue #425 / #2525 / #3354: parse the top-level query:filter keywords and the
// predicate list. Extracted from the registration lambda (#5031) so the
// registration body stays under the 300-line ceiling; keyword order, consumed
// arg tracking and the hygiene default are unchanged.
[[nodiscard]] std::optional<EvalValue>
workspace_filter_parse_args(std::span<const EvalValue> a, const WorkspaceQueryState& ws,
                            Evaluator& ev, const MakeErrorVal& mev, bool& hygiene_skip_macro,
                            bool& as_query_result,
                            std::vector<WorkspaceFilterPredicate>& predicates) {
    // Issue #425 / #2525: top-level hygiene gate for query:filter.
    // Production default (#2525 residual after #2123 pattern default):
    //   skip MacroIntroduced BEFORE predicate evaluation unless
    //   explicit :include-macro-introduced / :allow-macro-introduced #t
    //   (or :hygiene #f / :skip-macro-introduced #f / :exclude-macro-introduced #f).
    // Agent contract: default filter results never contain MacroIntroduced.
    //
    // Keywords:
    //   :hygiene / :skip-macro-introduced  — bool (default #t under #2525)
    //   :include-macro-introduced / :allow-macro-introduced / :allow-macro?
    //       — opt-in include (#3354 mutate keyword alias)
    //   :exclude-macro-introduced #t|#f — explicit exclude (default true)
    //
    // The gate runs BEFORE the predicate loop, so any (where ...)
    // predicates still apply on top of the hygiene filter.
    // Issue #425: track which arg indices are consumed by
    // top-level keyword parsing so the predicate parser can
    // skip them. Without this, the predicate loop would
    // re-encounter :hygiene / #f and reject them as
    // "malformed predicate" (not a (where ...) pair).
    std::vector<bool> arg_consumed(a.size(), false);
    for (std::size_t ai = 0; ai < a.size(); ++ai) {
        if (is_keyword(a[ai])) {
            auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ws.keyword_table.size())
                return mev("bad-arg", "unknown keyword");
            auto kw = ws.keyword_table[kidx];
            auto consume_bool_kw = [&](bool default_v) -> bool {
                bool v = default_v;
                arg_consumed[ai] = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        v = as_bool(a[ai + 1]);
                    else
                        v = (as_int(a[ai + 1]) != 0);
                    arg_consumed[ai + 1] = true;
                    ++ai;
                }
                return v;
            };
            if (kw == ":hygiene" || kw == ":skip-macro-introduced") {
                hygiene_skip_macro = consume_bool_kw(true);
            } else if (kw == ":include-macro-introduced" || kw == ":allow-macro-introduced" ||
                       kw == ":allow-macro?") {
                // Issue #2525: opt-in restore previous "include macro" behaviour.
                // Issue #3354: :allow-macro? is the mutate keyword (parity).
                hygiene_skip_macro = !consume_bool_kw(true);
            } else if (kw == ":exclude-macro-introduced") {
                hygiene_skip_macro = consume_bool_kw(true);
            } else if (kw == ":as-query-result" || kw == ":query-result") {
                // Issue #3395: opt-in QueryResult binding. Default
                // off (bare list); #t promotes to schema-2 hash via
                // make_query_result_hash below. Production auto-upgrade
                // happens after the QueryEpoch retry loop.
                as_query_result = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        as_query_result = as_bool(a[ai + 1]);
                    else
                        as_query_result = (as_int(a[ai + 1]) != 0);
                    arg_consumed[ai + 1] = true;
                    ++ai;
                }
            } else {
                // Re-emit a bad-arg for unknown top-level
                // keyword (we already validated that each
                // non-keyword arg is a (where ...) pair
                // below). The predicate parser would have
                // already produced a "malformed predicate"
                // for a stray keyword at this point, but we
                // surface it earlier with a clearer message.
                return mev("bad-arg", std::string("unknown top-level keyword: ") + kw);
            }
        }
    }
    // Issue #3354: global hygiene:set-allow-macro-mutate! unlocks
    // filter the same as mutate (query_hygiene_allow_macro).
    if (query_hygiene_allow_macro(ev, a, !hygiene_skip_macro))
        hygiene_skip_macro = false;
    // Collect predicates from arguments (each is a (where ...) pair)
    for (std::size_t ai = 0; ai < a.size(); ++ai) {
        // Issue #425: skip args consumed by the top-level
        // keyword parser (e.g. :hygiene + its bool value).
        if (arg_consumed[ai])
            continue;
        if (!is_pair(a[ai]))
            return mev("bad-arg", "each predicate must be a (where ...) pair");
        auto pair_idx = as_pair_idx(a[ai]);
        auto car = ws.pairs.load_car(PairSlotId::from_size(pair_idx));
        auto cdr = ws.pairs.load_cdr(PairSlotId::from_size(pair_idx));
        if (!is_keyword(car) || !is_string(cdr))
            return mev("bad-arg", "malformed predicate");
        auto kidx = as_keyword_idx(car);
        auto sidx = as_string_idx(cdr);
        if (kidx >= ws.keyword_table.size() || sidx >= ws.string_heap.size())
            return mev("bad-arg", "predicate field/value out of range");
        predicates.push_back({ws.keyword_table[kidx], ws.string_heap[sidx]});
    }

    if (predicates.empty() && !hygiene_skip_macro)
        return mev("bad-arg", "at least one predicate required");

    // Issue #2525: count filter hygiene skips for Agent dashboards
    // (hygiene_skip_total / hygiene_include_total on pattern-hygiene-stats).
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
        if (hygiene_skip_macro)
            m->hygiene_filter_default_skip_total.fetch_add(1, std::memory_order_relaxed);
        else
            m->hygiene_filter_include_opt_in_total.fetch_add(1, std::memory_order_relaxed);
    }

    return std::nullopt;
}

// Issue #425 / #2525 / #244: match one workspace node against every parsed
// query:filter predicate. Extracted from the registration lambda (#5031) so the
// registration body stays under the 300-line ceiling; predicate order, the
// short-circuit breaks and the unknown-field reject are unchanged.
template <typename PinChildrenFn>
[[nodiscard]] bool
workspace_filter_node_matches(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                              aura::ast::NodeId id, const aura::ast::NodeView& v,
                              const std::vector<WorkspaceFilterPredicate>& predicates,
                              const PinChildrenFn& pin_query_children, std::string& unknown_field) {
    bool match = true;

    for (auto& p : predicates) {
        if (p.field == ":node-type" || p.field == ":tag") {
            // Match NodeTag name
            bool found = false;
            for (auto& m : aura::ast::kNodeMeta) {
                if (m.name == p.value && m.name != "<gap>") {
                    if (v.tag == m.tag)
                        found = true;
                    break;
                }
            }
            if (!found) {
                match = false;
                break;
            }
        } else if (p.field == ":callee") {
            // For Call nodes, match callee Variable name
            // Issue #2989: pin children via SafePCVSpan.
            if (v.tag == aura::ast::NodeTag::Call) {
                auto kids = pin_query_children(flat, id);
                if (kids.empty()) {
                    match = false;
                    break;
                }
                auto callee = flat.get(kids[0]);
                if (callee.tag != aura::ast::NodeTag::Variable ||
                    pool.resolve(callee.sym_id) != p.value) {
                    match = false;
                    break;
                }
            } else {
                match = false;
                break;
            }
        } else if (p.field == ":defined-by" || p.field == ":defines") {
            // Match Define nodes by name
            if (v.tag == aura::ast::NodeTag::Define) {
                auto name = pool.resolve(v.sym_id);
                if (name != p.value) {
                    match = false;
                    break;
                }
            } else {
                match = false;
                break;
            }
        } else if (p.field == ":has-param") {
            // Check if node has a parameter with the given name
            bool found_param = false;
            for (auto pid : v.params) {
                if (pool.resolve(pid) == p.value) {
                    found_param = true;
                    break;
                }
            }
            if (!found_param) {
                match = false;
                break;
            }
        } else if (p.field == ":has-child") {
            // Check if node has at least one child with the given NodeTag name
            aura::ast::NodeTag child_tag = static_cast<aura::ast::NodeTag>(-1);
            bool found_tag = false;
            for (auto& m : aura::ast::kNodeMeta) {
                if (m.name == p.value && m.name != "<gap>") {
                    child_tag = m.tag;
                    found_tag = true;
                    break;
                }
            }
            if (!found_tag) {
                match = false;
                break;
            }
            bool has_child = false;
            // Issue #2989: SafePCVSpan, not raw NodeView.children.
            auto kids = pin_query_children(flat, id);
            for (auto cid : kids) {
                if (cid != aura::ast::NULL_NODE && flat.get(cid).tag == child_tag) {
                    has_child = true;
                    break;
                }
            }
            if (!has_child) {
                match = false;
                break;
            }
        } else if (p.field == ":depth") {
            // Check if node is at the given depth from root
            int target_depth = 0;
            try {
                target_depth = std::stoi(p.value);
            } catch (...) {
                // [SILENCE-PRIM-#615] Non-numeric :depth
                // predicate silently de-selects the node rather
                // than raising — documented parse-tolerant
                // filter behavior across all ws predicates.
                match = false;
                break;
            }
            if (target_depth < 0) {
                match = false;
                break;
            }
            // Starting from this node, walk up via children_of to count depth
            int actual_depth = 0;
            aura::ast::NodeId cur = id;
            while (cur != 0) { // root is always NodeId 0
                // Find parent by scanning all nodes for one that has cur as child
                aura::ast::NodeId parent = aura::ast::NULL_NODE;
                for (aura::ast::NodeId pid = 0; pid < flat.size(); ++pid) {
                    // Issue #2989: SafePCVSpan, not raw NodeView.children.
                    auto kids = pin_query_children(flat, pid);
                    for (auto cid : kids) {
                        if (cid == cur) {
                            parent = pid;
                            break;
                        }
                    }
                    if (parent != aura::ast::NULL_NODE)
                        break;
                }
                if (parent == aura::ast::NULL_NODE)
                    break;
                cur = parent;
                ++actual_depth;
            }
            if (actual_depth != target_depth) {
                match = false;
                break;
            }
        } else if (p.field == ":marker" || p.field == ":syntax-marker") {
            // Issue #244 / #267: match SyntaxMarker by name.
            // The marker column is populated by clone_macro_body
            // (Issue #190) and persists in ws.workspace_flat across
            // mutations. Marker names (case-sensitive):
            //   "User"           — code the user wrote directly
            //   "MacroIntroduced" — code inserted by a hygienic macro
            //   "BoolLiteral"    — auto-generated #t / #f nodes
            auto m = flat.marker(id);
            const char* mname = nullptr;
            switch (m) {
                case aura::ast::SyntaxMarker::User:
                    mname = "User";
                    break;
                case aura::ast::SyntaxMarker::MacroIntroduced:
                    mname = "MacroIntroduced";
                    break;
                case aura::ast::SyntaxMarker::BoolLiteral:
                    mname = "BoolLiteral";
                    break;
                case aura::ast::SyntaxMarker::EmptyList:
                    mname = "EmptyList";
                    break;
            }
            if (!mname || p.value != mname) {
                match = false;
                break;
            }
        } else {
            unknown_field = std::string("unknown where field: \"") + p.field + "\"";
            return false;
        }
    }

    return match;
}

void register_workspace_query_filter_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // (query :filter predicate ...) — Filter workspace nodes matching ALL predicates.
    // Each predicate is created by (where :field value).
    // Returns a list of matching node IDs.
    //
    // Usage:
    //   (query :filter (where :node-type "Call") (where :callee "sort"))
    //   → all Call nodes where the callee is "sort"
    //
    //   (query :filter (where :defined-by "fib") (where :node-type "Lambda"))
    //   → the body Lambda of (define fib ...)
    ev.primitives().add_hidden(
        "query:filter",
        [ws, mev, &ev, begin_query_epoch, make_query_result_hash,
         pin_query_children](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty())
                return mev("bad-arg", "usage: (query :filter predicate ... "
                                      "[:hygiene #t|#f] [:include-macro-introduced #t] "
                                      "[:allow-macro? #t] [:exclude-macro-introduced #t|#f] "
                                      "[:as-query-result|#:query-result #t|#f])");
            // Issue #3395: opt-in :as-query-result / :query-result keyword.
            // Mirrors the auto-upgrade gate inside end_query_epoch_maybe_result
            // (used by query:pattern / find / by-marker): under production
            // defaults, a bare match list is occupancy not identity, so we
            // stamp full provenance via stamp_query_result_full_provenance.
            // Soft/Off keeps the bare list (AC3 zero-cost).
            bool as_query_result = false;
            if (!ws.workspace_flat || !ws.workspace_pool)
                return mev("no-workspace", "no workspace AST loaded");
            auto& flat = *ws.workspace_flat;
            auto& pool = *ws.workspace_pool;

            std::vector<WorkspaceFilterPredicate> predicates;
            bool hygiene_skip_macro = true; // Issue #2525 production default ON
            if (auto err = workspace_filter_parse_args(a, ws, ev, mev, hygiene_skip_macro,
                                                       as_query_result, predicates))
                return *err;

            // Issue #2989: complete the match under shared_lock (held above).
            // Generation snapshot + retry if a writer advanced the workspace
            // (strict QueryEpoch). Children walks use SafePCVSpan, not raw span.
            constexpr int kQueryEpochAttempts = 3;
            EvalValue result = make_void();
            std::uint64_t filter_hygiene_skips = 0;
            // Issue #3395: hoist the QueryEpoch out of the retry loop so we
            // can feed it to make_query_result_hash when the production
            // auto-upgrade stamps a schema-2 hash below. finish_query_epoch
            // already ran inside the loop on the successful attempt; here we
            // only need the epoch metadata (mutation_epoch / generation /
            // bridge_epoch / workspace_id) for the schema-2 layout.
            aura::core::QueryEpoch last_qe{};
            for (int attempt = 0; attempt < kQueryEpochAttempts; ++attempt) {
                last_qe = begin_query_epoch(&flat);
                result = make_void();
                filter_hygiene_skips = 0;
                // Issue #4260: production query:filter seeds candidates from
                // existing indexes — tag_arity_index via snapshot_tag_all_arities
                // for :node-type/:tag (same key surface as query:pattern /
                // by-marker :where), and find_define_by_name for
                // :defined-by/:defines (parity with query:find #3390/#3427).
                // Soft/Off: historical size() walk unchanged. Cold / no
                // seedable predicate → full walk (composite miss). Production
                // define miss stays indexed-empty (no silent Soft size() scan).
                std::vector<aura::ast::NodeId> scan_ids;
                bool used_index = false;
                if (aura::compiler::typed_audit::production_defaults_active()) {
                    // Prefer point define lookup when present.
                    for (const auto& p : predicates) {
                        if (p.field != ":defined-by" && p.field != ":defines")
                            continue;
                        used_index = true;
                        if (auto* cpool = ws.canonical_pool()) {
                            if (auto found = flat.find_define_by_name(*cpool, p.value))
                                scan_ids.push_back(*found);
                        }
                        ev.bump_query_index_composite_hit();
                        break;
                    }
                    if (!used_index) {
                        for (const auto& p : predicates) {
                            if (p.field != ":node-type" && p.field != ":tag")
                                continue;
                            aura::ast::NodeTag target_tag = static_cast<aura::ast::NodeTag>(-1);
                            bool found_tag = false;
                            for (auto& m : aura::ast::kNodeMeta) {
                                if (m.name == p.value && m.name != "<gap>") {
                                    target_tag = m.tag;
                                    found_tag = true;
                                    break;
                                }
                            }
                            if (!found_tag)
                                break; // unknown tag → fall through to size() walk
                            used_index = true;
                            scan_ids = ev.snapshot_tag_all_arities(
                                static_cast<std::uint32_t>(target_tag), /*trigger=*/0,
                                /*skip_macro_introduced=*/hygiene_skip_macro);
                            ev.bump_query_index_composite_hit();
                            break;
                        }
                    }
                    if (!used_index)
                        ev.bump_query_index_composite_miss();
                }
                if (!used_index) {
                    scan_ids.reserve(flat.size());
                    for (aura::ast::NodeId id = 0; id < flat.size(); ++id)
                        scan_ids.push_back(id);
                }
                for (aura::ast::NodeId id : scan_ids) {
                    if (id >= flat.size())
                        continue;
                    // Issue #4162: skip free/ghost orphan slots (#1299/#1300
                    // pattern) BEFORE hygiene/predicate evaluation —
                    // free_orphan_nodes_from leaves tag_ in place, so a
                    // tombstone must not match (or pollute hygiene-skip
                    // counters) in the production schema-2 QueryResult.
                    if (flat.is_free_slot(id))
                        continue;
                    // Issue #425 / #2525: hygiene gate (production default ON).
                    // Drop MacroIntroduced nodes BEFORE predicate evaluation so
                    // the predicate list doesn't have to repeat (:marker "User").
                    if (hygiene_skip_macro &&
                        flat.marker(id) == aura::ast::SyntaxMarker::MacroIntroduced) {
                        ++filter_hygiene_skips;
                        continue;
                    }
                    auto v = flat.get(id);
                    std::string unknown_field;
                    const bool match = workspace_filter_node_matches(
                        flat, pool, id, v, predicates, pin_query_children, unknown_field);
                    if (!unknown_field.empty())
                        return mev("unknown-field",
                                   std::string("unknown where field: \"") + unknown_field + "\"");

                    if (match) {
                        auto pid = ws.pairs.size();
                        ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                        result = make_pair(pid);
                    }
                }
                const auto gen = static_cast<std::uint64_t>(flat.generation());
                if (aura::core::finish_query_epoch(last_qe, gen)) {
                    if (attempt > 0)
                        ev.bump_query_epoch_retry(static_cast<std::uint64_t>(attempt));
                    break;
                }
                ev.bump_query_epoch_retry();
                if (attempt + 1 == kQueryEpochAttempts)
                    return mev("query-epoch-stale",
                               "workspace advanced during query:filter "
                               "(QueryEpoch retry exhausted; see query:query-epoch-stats)");
            }
            if (filter_hygiene_skips > 0) {
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                    m->hygiene_skip_total.fetch_add(filter_hygiene_skips,
                                                    std::memory_order_relaxed);
                    m->pattern_hygiene_filtered_total.fetch_add(filter_hygiene_skips,
                                                                std::memory_order_relaxed);
                }
            }
            // Issue #3395: production default Agent-facing query must finish
            // through the schema-2 QueryResult stamp path. Mirrors the
            // auto-upgrade inside end_query_epoch_maybe_result (Issue #3286);
            // query:filter has its own retry loop so the wrap runs here.
            // Soft/Off keeps the bare list (AC3 zero-cost). make_query_result_hash
            // internally calls stamp_query_result_full_provenance → sets
            // reserved==kQueryResultMatchSchema2Prod under production.
            if (!as_query_result && aura::compiler::typed_audit::production_defaults_active())
                as_query_result = true; // auto-upgrade → stamped hash or error
            // Issue #3449: production :as-query-result #f is not a
            // layout-only escape (same SSOT as end_query_epoch_maybe_result).
            if (as_query_result)
                return make_query_result_hash(last_qe, result, /*pinned=*/false);
            return result;
        });
}

// Issue #5031: node_shape registration phase.
void register_workspace_query_node_shape_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // (query :node-type tag-name) — Find all nodes with a given NodeTag name
    // Tag names: LiteralInt, Variable, Call, IfExpr, Lambda, Let, LetRec,
    //            Define, Begin, Set, Quote, LiteralString, TypeAnnotation,
    //            Coercion, LiteralFloat, MacroDef
    // Issue #4088: bare NodeId list exit — Production auto-upgrades the
    // list to the schema-2 stamped hash; Soft keeps the bare list.
    ev.primitives().add_hidden(
        "query:node-type",
        [ws, mev, begin_query_epoch, end_query_epoch_maybe_result](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty() || !is_string(a[0]))
                return mev("bad-arg", "usage: (query :node-type tag-name)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto idx = as_string_idx(a[0]);
            if (idx >= ws.string_heap.size())
                return mev("bad-arg", "tag name string index out of range");
            auto target_name = ws.string_heap[idx];
            auto& flat = *ws.workspace_flat;
            const auto qe = begin_query_epoch(&flat); // Issue #2192 / #4088

            // Convert tag name to NodeTag enum
            aura::ast::NodeTag target_tag = static_cast<aura::ast::NodeTag>(-1);
            bool found_tag = false;
            for (auto& m : aura::ast::kNodeMeta) {
                if (m.name == target_name && m.name != "<gap>") {
                    target_tag = m.tag;
                    found_tag = true;
                    break;
                }
            }
            if (!found_tag)
                return mev("unknown-tag", std::string("unknown node type \"") + target_name + "\"");

            EvalValue result = make_void();
            for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
                // Issue #4162: skip free/ghost orphan slots (#1299/#1300
                // pattern) — free_orphan_nodes_from leaves tag_ in place,
                // so a tombstone must not match by tag in the production
                // schema-2 QueryResult.
                if (flat.is_free_slot(id))
                    continue;
                if (flat.get(id).tag == target_tag) {
                    auto pid = ws.pairs.size();
                    ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                    result = make_pair(pid);
                }
            }
            // Issue #4088: Production auto-upgrades to the schema-2 stamped
            // hash inside end_query_epoch_maybe_result; Soft keeps the bare list.
            return end_query_epoch_maybe_result(qe, &flat, result, /*as_query_result=*/false);
        });

    // Issue #278: (query :node-marker node-id|stable-ref) — return
    // the SyntaxMarker name for a node as a string.
    // Returns "User" / "MacroIntroduced" / "BoolLiteral"
    // (the canonical Aura-level names). Returns empty
    // string on out-of-range or unknown marker.
    // Issue #2186: resolve via ensure_valid_or_refresh.
    ev.primitives().add_hidden(
        "query:node-marker", [ws, mev, resolve_query_node_arg](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty())
                return mev("bad-arg", "usage: (query :node-marker node-id|stable-ref)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            bool ok = true;
            aura::ast::NodeId id = aura::ast::NULL_NODE;
            auto err = resolve_query_node_arg(a, "query:node-marker", &ok, id);
            if (!ok)
                return err;
            auto& flat = *ws.workspace_flat;
            auto marker = flat.marker(id);
            const char* name = "User";
            switch (marker) {
                case aura::ast::SyntaxMarker::User:
                    name = "User";
                    break;
                case aura::ast::SyntaxMarker::MacroIntroduced:
                    name = "MacroIntroduced";
                    break;
                case aura::ast::SyntaxMarker::BoolLiteral:
                    name = "BoolLiteral";
                    break;
                case aura::ast::SyntaxMarker::EmptyList:
                    name = "EmptyList";
                    break;
            }
            auto idx = ws.string_heap.mint(name);
            return make_string(idx);
        });

    // Issue #454: (query:reflect-node-members node-id|stable-ref) — reflection
    // bridge for FlatAST/SyntaxMarker introspection. Returns an alist
    // of (field-name . value) pairs describing the node's SoA fields
    // without hard-coded EDSL tag switches:
    //   tag-name, tag-id, marker, type-id, dirty, children-count
    // plus tag-specific members (sym for Define/Let, int-value for
    // LiteralInt, etc.).
    // Issue #2186: resolve via ensure_valid_or_refresh.
    ObservabilityPrims::register_stats_impl(
        "query:reflect-node-members",
        [ws, mev, &ev, resolve_query_node_arg](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty())
                return mev("bad-arg", "usage: (query:reflect-node-members node-id|stable-ref)");
            if (!ws.workspace_flat || !ws.workspace_pool)
                return mev("no-workspace", "no workspace AST loaded");
            bool ok = true;
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            auto err = resolve_query_node_arg(a, "query:reflect-node-members", &ok, node);
            if (!ok)
                return err;
            auto& flat = *ws.workspace_flat;
            auto v = flat.get(node);

            auto marker_name = "User";
            switch (flat.marker(node)) {
                case aura::ast::SyntaxMarker::User:
                    marker_name = "User";
                    break;
                case aura::ast::SyntaxMarker::MacroIntroduced:
                    marker_name = "MacroIntroduced";
                    break;
                case aura::ast::SyntaxMarker::BoolLiteral:
                    marker_name = "BoolLiteral";
                    break;
                case aura::ast::SyntaxMarker::EmptyList:
                    marker_name = "EmptyList";
                    break;
            }

            EvalValue result = make_void();
            auto append_field = [&](const std::string& fname, EvalValue val) {
                auto nidx = ws.string_heap.mint(fname);
                auto entry = ws.pairs.size();
                ws.push_stamped_pair({make_string(nidx), val});
                auto cons = ws.pairs.size();
                ws.push_stamped_pair({make_pair(entry), result});
                result = make_pair(cons);
            };
            // Issue #4088: body-node / init-node members are Agent memory —
            // a bare NodeId int is occupancy, not identity (the entry side
            // already rejects bare ints under production via
            // resolve_query_node_arg, #3395). Export children through the
            // same stable-ref spine as query:as-stable-ref: Soft keeps the
            // v1 (id . gen) pair; production packs the v2 spine
            // (id . (gen . (wrap . (tenant . (cow . (fiber . boundary))))))
            // — same field order as pack_v2 in evaluator_primitives_mutate.
            // cpp. No new primitive.
            auto pack_member_ref = [&](aura::ast::NodeId child) -> EvalValue {
                const auto torn = mev("restamp-lag",
                                      "budget-exceeded: query:reflect-node-members: restamp budget "
                                      "exceeded; generation torn for export (Issue #3121 / #3230)");
                if (!ev.allow_query_stable_ref_export(child))
                    return torn;
                const auto ref = ev.export_ref(child);
                if (ref.id == aura::ast::NULL_NODE)
                    return torn;
                if (!aura::compiler::typed_audit::production_defaults_active()) {
                    // Soft: historical v1 (id . gen) pair (as-stable-ref parity).
                    const auto pid = ws.pairs.size();
                    ws.push_stamped_pair({make_int(static_cast<std::int64_t>(ref.id)),
                                          make_int(static_cast<std::int64_t>(ref.gen))});
                    return make_pair(pid);
                }
                // Production: v2 spine, same shape as query:as-stable-ref.
                const auto p_id = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(ref.id)), make_void()});
                const auto p_gen = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(ref.gen)), make_void()});
                const auto p_wrap = ws.pairs.size();
                ws.push_stamped_pair(
                    {make_int(static_cast<std::int64_t>(ref.wrap_epoch)), make_void()});
                const auto p_tenant = ws.pairs.size();
                ws.push_stamped_pair(
                    {make_int(static_cast<std::int64_t>(ref.tenant_id)), make_void()});
                const auto p_cow = ws.pairs.size();
                ws.push_stamped_pair(
                    {make_int(static_cast<std::int64_t>(ref.cow_epoch_at_capture)), make_void()});
                if (ref.fiber_id != 0) {
                    const auto p_fiber = ws.pairs.size();
                    ws.push_stamped_pair(
                        {make_int(static_cast<std::int64_t>(ref.fiber_id)), make_void()});
                    if (ref.boundary_pinned) {
                        const auto p_boundary = ws.pairs.size();
                        ws.push_stamped_pair({make_bool(ref.boundary_pinned), make_void()});
                        (void)ws.pairs.store_cdr(PairSlotId::from_size(p_fiber),
                                                 make_pair(p_boundary));
                    }
                    (void)ws.pairs.store_cdr(PairSlotId::from_size(p_cow), make_pair(p_fiber));
                } else if (ref.boundary_pinned) {
                    const auto p_boundary = ws.pairs.size();
                    ws.push_stamped_pair({make_bool(ref.boundary_pinned), make_void()});
                    (void)ws.pairs.store_cdr(PairSlotId::from_size(p_cow), make_pair(p_boundary));
                }
                (void)ws.pairs.store_cdr(PairSlotId::from_size(p_tenant), make_pair(p_cow));
                (void)ws.pairs.store_cdr(PairSlotId::from_size(p_wrap), make_pair(p_tenant));
                (void)ws.pairs.store_cdr(PairSlotId::from_size(p_gen), make_pair(p_wrap));
                (void)ws.pairs.store_cdr(PairSlotId::from_size(p_id), make_pair(p_gen));
                return make_pair(p_id);
            };

            append_field("tag-name", [&]() {
                auto tidx = ws.string_heap.mint(std::string(aura::ast::meta(v.tag).name));
                return make_string(tidx);
            }());
            append_field("tag-id", make_int(static_cast<std::int64_t>(v.tag)));
            append_field("marker", [&]() {
                auto midx = ws.string_heap.mint(marker_name);
                return make_string(midx);
            }());
            append_field("type-id", make_int(static_cast<std::int64_t>(flat.type_id(node))));
            append_field("dirty", make_int(static_cast<std::int64_t>(flat.dirty(node))));
            append_field("children-count", make_int(static_cast<std::int64_t>(v.children.size())));

            if (v.has_name()) {
                auto sym = std::string(ws.workspace_pool->resolve(v.sym_id));
                auto sidx = ws.string_heap.mint(sym);
                append_field("sym", make_string(sidx));
            }
            if (v.has_int() && v.tag == aura::ast::NodeTag::LiteralInt) {
                append_field("int-value", make_int_or_promote(v.int_value));
            }
            if (v.tag == aura::ast::NodeTag::Define && !v.children.empty()) {
                auto body_ref = pack_member_ref(v.child(0));
                if (is_error(body_ref))
                    return body_ref;
                append_field("body-node", body_ref);
            }
            if ((v.tag == aura::ast::NodeTag::Let || v.tag == aura::ast::NodeTag::LetRec) &&
                v.children.size() >= 2) {
                auto init_ref = pack_member_ref(v.child(0));
                if (is_error(init_ref))
                    return init_ref;
                append_field("init-node", init_ref);
                auto body_ref2 = pack_member_ref(v.child(1));
                if (is_error(body_ref2))
                    return body_ref2;
                append_field("body-node", body_ref2);
            }

            return result;
        });
}

// Issue #5031: index registration phase.
void register_workspace_query_index_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #278: (query:ref-counts node-id) — return the
    // number of AST nodes whose children include this node-id
    // (i.e. the number of direct parents in the AST). 0 if
    // the node has no references (typical for a root-like
    // node that's never embedded elsewhere). Used by AI agents
    // to gauge how "central" a node is before mutating it
    // (high ref-counts → wider invalidation potential).
    ObservabilityPrims::register_stats_impl(
        "query:ref-counts", [ws, mev, &ev, resolve_query_node_arg](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty())
                return mev("bad-arg", "usage: (query:ref-counts node-id)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto& flat = *ws.workspace_flat;
            aura::ast::NodeId target = aura::ast::NULL_NODE;
            // Issue #4106: production resolves the operand through the shared
            // gate before the parent walk — a bare int is occupancy, not
            // identity (#3395 stale-ref face), so a recycled slot can never
            // report the new occupant's parent count. Packed v2 / schema-2
            // operands resolve + validate first. Soft keeps the historical
            // bare-int walk (out-of-range → 0).
            if (aura::compiler::typed_audit::production_defaults_active()) {
                bool ok = true;
                auto rerr = resolve_query_node_arg(a, "query:ref-counts", &ok, target);
                if (!ok)
                    return rerr;
            } else {
                if (!is_int(a[0]))
                    return mev("bad-arg", "usage: (query:ref-counts node-id)");
                target = static_cast<aura::ast::NodeId>(as_int(a[0]));
                if (target >= flat.size())
                    return make_int(0);
            }
            // Issue #6122: O(deg) distinct parent count via incoming_parent_edges_.
            return make_int(flat.ref_count_of(target));
        });

    // Issue #4088: query:dirty-subtree production-face re-registration.
    // The bare registration in evaluator_primitives_query.cpp
    // (register_query_primitives, which runs first) accepts a bare NodeId
    // int root with no workspace_mtx lock and walks the borrowed
    // FlatAST::children span — the int is occupancy, not identity, so a
    // NodeId held across rounds reads the NEW occupant's dirty count, and
    // a concurrent COW can UAF the borrowed span. Primitives::add
    // overrides by name and register_workspace_query_primitives runs
    // later (evaluator_primitives_registry.cpp order), so production
    // dispatches here: the root resolves through resolve_query_node_arg
    // (bare int → stale-ref, the #3395 gate), the walk takes the
    // workspace shared lock, and children come from children_columnar
    // (never the borrowed span). Soft/Off keeps the historical lock-free
    // bare-int body (zero-cost AC).
    ev.primitives().add_hidden(
        "query:dirty-subtree", [ws, mev, &ev, resolve_query_node_arg](const auto& a) -> EvalValue {
            if (aura::compiler::typed_audit::production_defaults_active()) {
                std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
                if (!ws.workspace_flat)
                    return make_int(0);
                auto& flat = *ws.workspace_flat;
                if (a.empty())
                    return make_int(0);
                bool ok = true;
                aura::ast::NodeId root = aura::ast::NULL_NODE;
                auto err = resolve_query_node_arg(a, "query:dirty-subtree", &ok, root);
                if (!ok)
                    return err;
                const std::uint8_t reason_mask =
                    (a.size() >= 2 && is_int(a[1]))
                        ? static_cast<std::uint8_t>(as_int(a[1]) & ::aura::scale::kMaskFF)
                        : ::aura::scale::kMaskFF; // 0xFF = all reasons
                if (root == aura::ast::NULL_NODE || root >= flat.size())
                    return make_int(0);
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->dirty_subtree_bfs_walks_total.fetch_add(1, std::memory_order_relaxed);
                std::uint64_t count = 0;
                std::vector<aura::ast::NodeId> stack;
                stack.push_back(root);
                while (!stack.empty()) {
                    const auto cur = stack.back();
                    stack.pop_back();
                    if (cur == aura::ast::NULL_NODE || cur >= flat.size())
                        continue;
                    if ((flat.dirty(cur) & reason_mask) != 0)
                        ++count;
                    for (auto child : flat.children_columnar(cur))
                        stack.push_back(static_cast<aura::ast::NodeId>(child));
                }
                return make_int(static_cast<std::int64_t>(count));
            }
            // Soft / Off: historical body, equivalent to the
            // evaluator_primitives_query.cpp registration this add overrides
            // under production (get_query_evaluator lookup, no lock, borrowed
            // children span — the Soft contract is zero-cost).
            auto* qev = Evaluator::get_query_evaluator();
            if (!qev)
                return make_int(0);
            if (a.empty() || !is_int(a[0]))
                return make_int(0);
            auto* ws_flat = qev->workspace_flat();
            if (!ws_flat)
                return make_int(0);
            auto root = static_cast<aura::ast::NodeId>(as_int(a[0]));
            const std::uint8_t reason_mask =
                (a.size() >= 2 && is_int(a[1]))
                    ? static_cast<std::uint8_t>(as_int(a[1]) & ::aura::scale::kMaskFF)
                    : ::aura::scale::kMaskFF; // 0xFF = all reasons
            if (root == aura::ast::NULL_NODE || root >= ws_flat->size())
                return make_int(0);
            if (auto* m = static_cast<CompilerMetrics*>(qev->compiler_metrics()))
                m->dirty_subtree_bfs_walks_total.fetch_add(1, std::memory_order_relaxed);
            std::uint64_t count = 0;
            std::vector<aura::ast::NodeId> stack;
            stack.push_back(root);
            while (!stack.empty()) {
                const auto cur = stack.back();
                stack.pop_back();
                if (cur == aura::ast::NULL_NODE || cur >= ws_flat->size())
                    continue;
                if ((ws_flat->dirty(cur) & reason_mask) != 0)
                    ++count;
                for (auto child : ws_flat->children(cur))
                    stack.push_back(static_cast<aura::ast::NodeId>(child));
            }
            return make_int(static_cast<std::int64_t>(count));
        });

    // Issue #278: (query :defines-by-marker marker-name) —
    // return all Define nodes whose SyntaxMarker matches
    // the given name. Same marker vocabulary as
    // (query :by-marker): "User" / "MacroIntroduced" /
    // "BoolLiteral". Composes the (query :defines) +
    // (query :by-marker) data without a stdlib wrapper
    // (the Aura-level (define ...) for colon-prefixed
    // names hits a flat-evaluator closure issue, so the
    // C++ engine primitive is the canonical implementation).
    // Issue #4088: bare NodeId list exit — Production auto-upgrades the
    // list to the schema-2 stamped hash; Soft keeps the bare list.
    ev.primitives().add_hidden(
        "query:defines-by-marker",
        [ws, mev, begin_query_epoch, end_query_epoch_maybe_result](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty() || !is_string(a[0]))
                return mev("bad-arg", "usage: (query :defines-by-marker marker-name)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto idx = as_string_idx(a[0]);
            if (idx >= ws.string_heap.size())
                return mev("bad-arg", "marker name string index out of range");
            const auto& marker_name = ws.string_heap[idx];
            aura::ast::SyntaxMarker target = aura::ast::SyntaxMarker::User;
            if (marker_name == "User") {
                target = aura::ast::SyntaxMarker::User;
            } else if (marker_name == "MacroIntroduced") {
                target = aura::ast::SyntaxMarker::MacroIntroduced;
            } else if (marker_name == "BoolLiteral") {
                target = aura::ast::SyntaxMarker::BoolLiteral;
            } else {
                return mev("unknown-marker",
                           std::string("unknown marker: \"") + marker_name +
                               "\" (expected User / MacroIntroduced / BoolLiteral)");
            }
            auto& flat = *ws.workspace_flat;
            const auto qe = begin_query_epoch(&flat); // Issue #2192 / #4088
            EvalValue result = make_void();
            // Issue #6122: use Define bucket index (all_defines) instead of full scan.
            for (aura::ast::NodeId id : flat.all_defines()) {
                // Issue #4162: skip free/ghost orphan slots (#1299/#1300
                // pattern) — free_orphan_nodes_from leaves tag_/marker_ in
                // place, so a tombstone Define must not match in the
                // production schema-2 QueryResult.
                if (id >= flat.size())
                    continue;
                if (flat.is_free_slot(id))
                    continue;
                auto v = flat.get(id);
                if (v.tag == aura::ast::NodeTag::Define && v.marker == target) {
                    auto pid = ws.pairs.size();
                    ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                    result = make_pair(pid);
                }
            }
            // Issue #4088: Production auto-upgrades to the schema-2 stamped
            // hash inside end_query_epoch_maybe_result; Soft keeps the bare list.
            return end_query_epoch_maybe_result(qe, &flat, result, /*as_query_result=*/false);
        });
}

// Issue #5031: marker registration phase.
void register_workspace_query_marker_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #278: (query :calls-by-marker marker-name) —
    // return all Call nodes whose SyntaxMarker matches
    // the given name. C++ engine primitive (same
    // rationale as query:defines-by-marker).
    // Issue #4088: bare NodeId list exit — Production auto-upgrades the
    // list to the schema-2 stamped hash; Soft keeps the bare list.
    ev.primitives().add_hidden(
        "query:calls-by-marker",
        [ws, mev, &ev, begin_query_epoch,
         end_query_epoch_maybe_result](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty() || !is_string(a[0]))
                return mev("bad-arg", "usage: (query :calls-by-marker marker-name)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto idx = as_string_idx(a[0]);
            if (idx >= ws.string_heap.size())
                return mev("bad-arg", "marker name string index out of range");
            const auto& marker_name = ws.string_heap[idx];
            aura::ast::SyntaxMarker target = aura::ast::SyntaxMarker::User;
            if (marker_name == "User") {
                target = aura::ast::SyntaxMarker::User;
            } else if (marker_name == "MacroIntroduced") {
                target = aura::ast::SyntaxMarker::MacroIntroduced;
            } else if (marker_name == "BoolLiteral") {
                target = aura::ast::SyntaxMarker::BoolLiteral;
            } else {
                return mev("unknown-marker",
                           std::string("unknown marker: \"") + marker_name +
                               "\" (expected User / MacroIntroduced / BoolLiteral)");
            }
            auto& flat = *ws.workspace_flat;
            const auto qe = begin_query_epoch(&flat); // Issue #2192 / #4088
            EvalValue result = make_void();
            // Issue #6122: use tag-arity Call bucket instead of full flat scan.
            const bool skip_macro = (target == aura::ast::SyntaxMarker::User);
            auto candidates = ev.snapshot_tag_all_arities(
                static_cast<std::uint32_t>(aura::ast::NodeTag::Call), /*trigger=*/0, skip_macro);
            std::vector<aura::ast::NodeId> matched;
            matched.reserve(candidates.size());
            for (aura::ast::NodeId id : candidates) {
                if (id >= flat.size() || flat.is_free_slot(id))
                    continue;
                if (flat.marker(id) != target)
                    continue;
                if (flat.get(id).tag != aura::ast::NodeTag::Call)
                    continue;
                matched.push_back(id);
            }
            std::sort(matched.begin(), matched.end());
            matched.erase(std::unique(matched.begin(), matched.end()), matched.end());
            for (aura::ast::NodeId id : matched) {
                auto pid = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                result = make_pair(pid);
            }
            // Issue #4088: Production auto-upgrades to the schema-2 stamped
            // hash inside end_query_epoch_maybe_result; Soft keeps the bare list.
            return end_query_epoch_maybe_result(qe, &flat, result, /*as_query_result=*/false);
        });

    // (query :by-marker marker-name) — Issue #244 / #1914: general marker
    // query. Returns all nodes with the given SyntaxMarker.
    // marker-name is a string: "User" / "MacroIntroduced" /
    // "BoolLiteral". The opposite of (query:macro-introduced)
    // (which hard-codes MacroIntroduced); this primitive lets
    // callers query by any marker.
    //
    // Returns a list of NodeIds (same encoding as
    // query:node-type / query:filter).
    //
    // Optional:
    //   limit-int (positional 2nd) — first N matches
    //   :where / :tag "NodeTag" — Issue #1914: compose with tag filter
    //     e.g. (query :by-marker "User" :where "Define")
    //   :limit N — keyword form of limit
    //   :as-query-result / :query-result — Issue #2933 QueryResult binding
    //
    // Issue #3354: by-marker is the explicit-allow path — requesting
    // "MacroIntroduced" is the Agent opt-in (same face as :allow-macro?).
    // Other markers never return MacroIntroduced (marker != target).
    ev.primitives().add_hidden(
        "query:by-marker",
        [ws, mev, &ev, begin_query_epoch, end_query_epoch_maybe_result,
         pin_query_children](const auto& a) -> EvalValue {
            // Issue #2403: time shared_lock hold; composite index when :where tag set.
            const auto lock_t0 = std::chrono::steady_clock::now();
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            struct QuerySharedLockTimer : ::aura::core::NoCopy {
                Evaluator& ev;
                std::chrono::steady_clock::time_point t0;
                ~QuerySharedLockTimer() {
                    const auto us = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count());
                    ev.note_query_shared_lock_us(us);
                }
            } lock_timer{{}, ev, lock_t0};
            if (a.empty() || !is_string(a[0]))
                return mev("bad-arg", "usage: (query :by-marker marker-name [limit-int] "
                                      "[:where|:tag tag-name] [:limit N] [:as-query-result])");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");

            auto idx = as_string_idx(a[0]);
            if (idx >= ws.string_heap.size())
                return mev("bad-arg", "marker name string index out of range");
            auto marker_name = ws.string_heap[idx];

            // Map name → SyntaxMarker enum
            aura::ast::SyntaxMarker target = aura::ast::SyntaxMarker::User;
            if (marker_name == "User") {
                target = aura::ast::SyntaxMarker::User;
            } else if (marker_name == "MacroIntroduced") {
                target = aura::ast::SyntaxMarker::MacroIntroduced;
            } else if (marker_name == "BoolLiteral") {
                target = aura::ast::SyntaxMarker::BoolLiteral;
            } else {
                return mev("unknown-marker",
                           std::string("unknown marker name: \"") + marker_name +
                               "\" (expected User / MacroIntroduced / BoolLiteral)");
            }

            std::int64_t limit = -1;
            bool as_query_result = false; // Issue #2933
            bool have_where_tag = false;
            aura::ast::NodeTag where_tag = aura::ast::NodeTag::Begin;
            auto parse_tag = [](std::string_view name) -> std::optional<aura::ast::NodeTag> {
                if (name == "Define" || name == "define")
                    return aura::ast::NodeTag::Define;
                if (name == "Call" || name == "call")
                    return aura::ast::NodeTag::Call;
                if (name == "Lambda" || name == "lambda")
                    return aura::ast::NodeTag::Lambda;
                if (name == "Variable" || name == "var")
                    return aura::ast::NodeTag::Variable;
                if (name == "If" || name == "IfExpr" || name == "if")
                    return aura::ast::NodeTag::IfExpr;
                if (name == "Let" || name == "let")
                    return aura::ast::NodeTag::Let;
                if (name == "LetRec" || name == "letrec")
                    return aura::ast::NodeTag::LetRec;
                if (name == "Begin" || name == "begin")
                    return aura::ast::NodeTag::Begin;
                if (name == "Set" || name == "set!")
                    return aura::ast::NodeTag::Set;
                if (name == "LiteralInt" || name == "int")
                    return aura::ast::NodeTag::LiteralInt;
                if (name == "LiteralString" || name == "string")
                    return aura::ast::NodeTag::LiteralString;
                return std::nullopt;
            };
            auto kw_name = [&](const EvalValue& v) -> std::string_view {
                if (!is_keyword(v))
                    return {};
                auto kidx = as_keyword_idx(v);
                if (kidx >= ws.keyword_table.size())
                    return {};
                return ws.keyword_table[kidx];
            };
            for (std::size_t ai = 1; ai < a.size(); ++ai) {
                if (is_int(a[ai]) && limit < 0 && !is_keyword(a[ai])) {
                    limit = as_int(a[ai]);
                    if (limit < 0)
                        return mev("bad-arg", "limit must be non-negative");
                    continue;
                }
                if (is_keyword(a[ai])) {
                    const auto kw = kw_name(a[ai]);
                    if (kw == ":where" || kw == ":tag") {
                        if (ai + 1 >= a.size() || !is_string(a[ai + 1]))
                            return mev("bad-arg", ":where/:tag requires a tag-name string");
                        auto sidx = as_string_idx(a[ai + 1]);
                        if (sidx >= ws.string_heap.size())
                            return mev("bad-arg", "tag name string index out of range");
                        auto parsed = parse_tag(ws.string_heap[sidx]);
                        if (!parsed)
                            return mev("unknown-tag",
                                       std::string("unknown NodeTag for :where: \"") +
                                           ws.string_heap[sidx] + "\"");
                        where_tag = *parsed;
                        have_where_tag = true;
                        ++ai;
                        continue;
                    }
                    if (kw == ":limit") {
                        if (ai + 1 >= a.size() || !is_int(a[ai + 1]))
                            return mev("bad-arg", ":limit requires a non-negative integer");
                        limit = as_int(a[ai + 1]);
                        if (limit < 0)
                            return mev("bad-arg", "limit must be non-negative");
                        ++ai;
                        continue;
                    }
                    if (kw == ":as-query-result" || kw == ":query-result") {
                        // Issue #2933: optional QueryResult binding.
                        as_query_result = true;
                        if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                            if (is_bool(a[ai + 1]))
                                as_query_result = as_bool(a[ai + 1]);
                            else
                                as_query_result = (as_int(a[ai + 1]) != 0);
                            ++ai;
                        }
                        continue;
                    }
                    return mev("bad-arg",
                               std::string("unknown query:by-marker keyword: ") + std::string(kw));
                }
                return mev("bad-arg", "unexpected argument after marker-name");
            }

            auto& flat = *ws.workspace_flat;
            const auto qe = begin_query_epoch(&flat); // Issue #2192 / #2933
            // Issue #2989: pin root children so a concurrent mutate COW
            // cannot invalidate marker walks under this shared_lock.
            const auto pin_root =
                (flat.root != aura::ast::NULL_NODE) ? flat.root : aura::ast::NodeId{0};
            auto match_pin = pin_query_children(flat, pin_root);
            (void)match_pin;
            EvalValue result = make_void();
            std::int64_t emitted = 0;
            std::int64_t where_hits = 0;

            // Issue #2403 AC1: constrained (marker + :where tag) hits composite
            // index (tag across arities ± marker via user-only map when User).
            // Unconstrained marker-only remains full walk → composite miss.
            if (have_where_tag) {
                const bool skip_macro = (target == aura::ast::SyntaxMarker::User);
                const auto candidates = ev.snapshot_tag_all_arities(
                    static_cast<std::uint32_t>(where_tag), /*trigger=*/0, skip_macro);
                ev.bump_query_index_composite_hit();
                for (aura::ast::NodeId id : candidates) {
                    if (limit >= 0 && emitted >= limit)
                        break;
                    if (id >= flat.size())
                        continue;
                    if (flat.marker(id) != target)
                        continue;
                    // Defense-in-depth: re-check tag (bucket is tag-keyed).
                    if (flat.get(id).tag != where_tag)
                        continue;
                    ++where_hits;
                    auto pid = ws.pairs.size();
                    ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                    result = make_pair(pid);
                    ++emitted;
                }
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->by_marker_where_filter_hits.fetch_add(
                        static_cast<std::uint64_t>(where_hits > 0 ? where_hits : 1),
                        std::memory_order_relaxed);
                return end_query_epoch_maybe_result(qe, &flat, result, as_query_result);
            }

            // Unconstrained marker-only: not a tag+marker composite hit (#2403 AC1),
            // served via parallel marker bucket (#6122) instead of full flat scan.
            ev.bump_query_index_composite_miss();
            auto candidates = ev.snapshot_marker_bucket(target, /*trigger=*/0);
            std::vector<aura::ast::NodeId> matched;
            matched.reserve(candidates.size());
            for (aura::ast::NodeId id : candidates) {
                if (id >= flat.size() || flat.is_free_slot(id))
                    continue;
                if (flat.marker(id) != target)
                    continue;
                matched.push_back(id);
            }
            if (limit >= 0 && static_cast<std::size_t>(limit) < matched.size()) {
                std::partial_sort(matched.begin(), matched.begin() + limit, matched.end());
                matched.resize(static_cast<std::size_t>(limit));
            } else {
                std::sort(matched.begin(), matched.end());
            }
            for (aura::ast::NodeId id : matched) {
                auto pid = ws.pairs.size();
                ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                result = make_pair(pid);
                ++emitted;
            }
            return end_query_epoch_maybe_result(qe, &flat, result, as_query_result);
        });
}

// Issue #5031: provenance registration phase.
void register_workspace_query_provenance_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #1914: (query :node-provenance node-id|stable-ref) — full diagnostic hash
    // for AI root-cause of failed mutate / hygiene. Combines StableNodeRef
    // capture + SyntaxMarker + last mutation targeting this node + fiber.
    // Returns #f on bad args / OOR; hash otherwise (schema 1914).
    // Issue #2186: resolve handle via ensure_valid_or_refresh first.
    ev.primitives().add_hidden(
        "query:node-provenance",
        [ws, mev, &ev, resolve_query_node_arg](const auto& a) -> EvalValue {
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->provenance_query_total.fetch_add(1, std::memory_order_relaxed);
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.empty())
                return mev("bad-arg", "usage: (query :node-provenance node-id|stable-ref)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");
            auto& flat = *ws.workspace_flat;
            bool ok = true;
            aura::ast::NodeId nid = aura::ast::NULL_NODE;
            auto err = resolve_query_node_arg(a, "query:node-provenance", &ok, nid);
            if (!ok)
                return err;

            const std::uint32_t cur_fiber = static_cast<std::uint32_t>(aura_fiber_current_id());
            // Issue #2056: mandate tenant stamp on provenance capture.
            auto ref = ev.make_stamped_safe_ref(nid, /*workspace_id=*/0, cur_fiber);
            const bool is_live = ref.is_valid_in(flat);
            const bool is_macro = flat.is_macro_introduced(nid);
            const auto marker = flat.marker(nid);
            std::int64_t marker_code = 0;
            if (marker == aura::ast::SyntaxMarker::MacroIntroduced)
                marker_code = 1;
            else if (marker == aura::ast::SyntaxMarker::BoolLiteral)
                marker_code = 2;

            // Last mutation that targeted this node (scan log reverse).
            std::int64_t last_mut_id = 0;
            std::int64_t last_mut_author = 0;
            std::int64_t last_mut_parent = 0;
            std::string last_op;
            std::string last_summary;
            const auto view = flat.mutation_log_view();
            for (auto it = view.rbegin(); it != view.rend(); ++it) {
                if (it->target_node == nid) {
                    last_mut_id = static_cast<std::int64_t>(it->mutation_id);
                    last_mut_author = static_cast<std::int64_t>(it->author_fingerprint);
                    last_mut_parent = static_cast<std::int64_t>(it->parent_mutation_id);
                    last_op = it->operator_name;
                    last_summary = it->summary;
                    break;
                }
            }
            // Invalidation trace hit for that mutation (if any).
            std::int64_t inv_trace_hits = 0;
            if (last_mut_id > 0) {
                if (flat.last_invalidation_for(static_cast<std::uint64_t>(last_mut_id)))
                    inv_trace_hits = 1;
            }

            auto* ht = FlatHashTable::create(::aura::scale::kBits32);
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
                    auto i = ((h >> 1) + at) & (hcap - 1);
                    if (meta[i] == ::aura::compiler::hash::kEmptySlot) {
                        meta[i] = fp;
                        auto kidx = ws.string_heap.mint(k_str);
                        keys[i] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[i] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
            };
            insert_kv("id", static_cast<std::int64_t>(ref.id));
            insert_kv("gen", static_cast<std::int64_t>(ref.gen));
            insert_kv("mutation-id-at-capture",
                      static_cast<std::int64_t>(ref.mutation_id_at_capture));
            insert_kv("workspace-id", static_cast<std::int64_t>(ref.workspace_id));
            insert_kv("fiber-id", static_cast<std::int64_t>(ref.fiber_id));
            insert_kv("wrap-epoch", static_cast<std::int64_t>(ref.wrap_epoch));
            insert_kv("is-live", is_live ? 1 : 0);
            insert_kv("macro-flag", is_macro ? 1 : 0);
            insert_kv("macro_flag", is_macro ? 1 : 0);
            insert_kv("marker", marker_code);
            insert_kv("tag",
                      static_cast<std::int64_t>(static_cast<std::uint32_t>(flat.get(nid).tag)));
            insert_kv("mutation_id", last_mut_id);
            insert_kv("last-mutation-id", last_mut_id);
            insert_kv("author-fingerprint", last_mut_author);
            insert_kv("parent-mutation-id", last_mut_parent);
            insert_kv("invalidation-trace-hit", inv_trace_hits);
            // reason code: 0=none, 1=user-mutate, 2=macro-introduced, 3=stale-ref
            std::int64_t reason = 0;
            if (is_macro)
                reason = 2;
            else if (last_mut_id > 0)
                reason = 1;
            else if (!is_live)
                reason = 3;
            insert_kv("reason", reason);
            // Encode op/summary lengths so Agent can correlate without string hash.
            insert_kv("operator-name-len", static_cast<std::int64_t>(last_op.size()));
            insert_kv("summary-len", static_cast<std::int64_t>(last_summary.size()));
            insert_kv("schema", ::aura::scale::kLiteralEHA);
            insert_kv("issue", ::aura::scale::kLiteralEHA);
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

    // Issue #1914: (query :last-mutation-provenance) — blame + hygiene context
    // for the most recent workspace mutation. Hash schema 1914.
    ev.primitives().add_hidden(
        "query:last-mutation-provenance", [ws, mev, &ev](const auto& a) -> EvalValue {
            (void)a;
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->provenance_query_total.fetch_add(1, std::memory_order_relaxed);
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (!ws.workspace_flat)
                return make_void();
            auto& flat = *ws.workspace_flat;
            const auto view = flat.mutation_log_view();
            if (view.empty())
                return make_void();
            const auto& rec = view.back();
            const auto nid = rec.target_node;
            const bool in_range = nid < flat.size();
            const bool is_macro = in_range && flat.is_macro_introduced(nid);
            std::int64_t inv_hit = 0;
            if (flat.last_invalidation_for(rec.mutation_id))
                inv_hit = 1;

            auto* ht = FlatHashTable::create(::aura::scale::kBits32);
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
                    auto i = ((h >> 1) + at) & (hcap - 1);
                    if (meta[i] == ::aura::compiler::hash::kEmptySlot) {
                        meta[i] = fp;
                        auto kidx = ws.string_heap.mint(k_str);
                        keys[i] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[i] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
            };
            insert_kv("mutation_id", static_cast<std::int64_t>(rec.mutation_id));
            insert_kv("target-node", static_cast<std::int64_t>(nid));
            insert_kv("author-fingerprint", static_cast<std::int64_t>(rec.author_fingerprint));
            insert_kv("parent-mutation-id", static_cast<std::int64_t>(rec.parent_mutation_id));
            insert_kv("composite-transaction-id",
                      static_cast<std::int64_t>(rec.composite_transaction_id));
            insert_kv("macro-flag", is_macro ? 1 : 0);
            insert_kv("macro_flag", is_macro ? 1 : 0);
            insert_kv("invalidation-trace-hit", inv_hit);
            insert_kv("invalidation-trace-size",
                      static_cast<std::int64_t>(flat.invalidation_trace_size()));
            insert_kv("operator-name-len", static_cast<std::int64_t>(rec.operator_name.size()));
            insert_kv("summary-len", static_cast<std::int64_t>(rec.summary.size()));
            insert_kv("fiber-id", static_cast<std::int64_t>(aura_fiber_current_id()));
            insert_kv("workspace-gen", static_cast<std::int64_t>(flat.generation()));
            insert_kv("reason", is_macro ? 2 : 1);
            insert_kv("schema", ::aura::scale::kLiteralEHA);
            insert_kv("issue", ::aura::scale::kLiteralEHA);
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

// Issue #5031: hygiene registration phase.
void register_workspace_query_hygiene_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // (query:macro-introduced) — Issue #244: shortcut for
    // (query :filter (where :marker "MacroIntroduced")).
    // Returns a list of NodeIds whose SyntaxMarker is
    // SyntaxMarker::MacroIntroduced (i.e. code inserted by
    // a hygienic macro via clone_macro_body). Used by
    // AI agents and self-mod code to identify which AST
    // nodes are macro-introduced (and thus might need
    // hygiene-safe handling when mutating).
    //
    // Returns a list of node IDs (same encoding as
    // query:node-type / query:filter).
    //
    // Optional arg: an integer limit N. If provided, only
    // the first N matching node IDs are returned. Default
    // (no arg) returns all matches. Useful for the common
    // "do any macro-introduced nodes exist?" check
    // (pass limit=1).
    sink_query_prim(
        "query:macro-introduced",
        [ws, mev, &ev, begin_query_epoch,
         end_query_epoch_maybe_result](const auto& a) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (a.size() > 1)
                return mev("bad-arg",
                           "usage: (query:macro-introduced) or (query:macro-introduced limit-int)");
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");

            std::int64_t limit = -1; // -1 = no limit
            if (a.size() == 1) {
                if (!is_int(a[0]))
                    return mev("bad-arg", "limit must be an integer");
                limit = as_int(a[0]);
                if (limit < 0)
                    return mev("bad-arg", "limit must be non-negative");
            }

            auto& flat = *ws.workspace_flat;
            // Issue #4106: production brackets the match-list handoff with the
            // query epoch — the finish auto-upgrades the bare NodeId list to the
            // schema-2 stamped QueryResult hash (or a structured
            // query-result-overflow / restamp-lag reject), so Agent memory never
            // receives bare occupancy (a recycled slot reads as the new
            // occupant). Soft / Off keeps the cheap bare list (zero-cost
            // contract). The body is currently sunk (#3175 — compiled, not
            // registered); the gate keeps the contract for any future surfacing.
            // Issue #6122: serve via parallel MacroIntroduced marker bucket.
            auto build_macro_list = [&]() -> EvalValue {
                auto candidates = ev.snapshot_marker_bucket(
                    aura::ast::SyntaxMarker::MacroIntroduced, /*trigger=*/0);
                std::vector<aura::ast::NodeId> matched;
                matched.reserve(candidates.size());
                for (aura::ast::NodeId id : candidates) {
                    if (id >= flat.size() || flat.is_free_slot(id))
                        continue;
                    if (!flat.is_macro_introduced(id))
                        continue;
                    matched.push_back(id);
                }
                if (limit >= 0 && static_cast<std::size_t>(limit) < matched.size()) {
                    std::partial_sort(matched.begin(), matched.begin() + limit, matched.end());
                    matched.resize(static_cast<std::size_t>(limit));
                } else {
                    std::sort(matched.begin(), matched.end());
                }
                EvalValue result = make_void();
                for (aura::ast::NodeId id : matched) {
                    auto pid = ws.pairs.size();
                    ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), result});
                    result = make_pair(pid);
                }
                return result;
            };
            if (aura::compiler::typed_audit::production_defaults_active()) {
                const auto qe = begin_query_epoch(&flat);
                EvalValue result = build_macro_list();
                return end_query_epoch_maybe_result(qe, &flat, result, /*as_query_result=*/false);
            }
            return build_macro_list();
        });

    // (query:marker-stats) — Issue #247: aggregate SyntaxMarker
    // distribution in the workspace. Returns a 4-element list:
    //   (user-count macro-introduced-count bool-literal-count total-count)
    //
    // Equivalent to (syntax-marker-counts) but returns a simple
    // list instead of a hash table. Use this when you want to
    // pipe the result through list operations (e.g., assert all
    // counts are > 0 except for some category). For dashboards
    // and key/value lookups, (syntax-marker-counts) is the
    // better choice.
    //
    // Returns a proper list of 4 integers:
    //   (user macro-introduced bool-literal total)
    //
    // If no workspace is set, returns '().
    ObservabilityPrims::register_stats_impl(
        "query:marker-stats", [ws, mev](const auto&) -> EvalValue {
            std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
            if (!ws.workspace_flat)
                return mev("no-workspace", "no workspace AST loaded");

            std::size_t user = 0, macro = 0, bool_lit = 0, total = 0;
            const auto& markers = ws.workspace_flat->marker_column();
            for (auto m : markers) {
                ++total;
                auto val = static_cast<int>(m);
                if (val == 0)
                    ++user;
                else if (val == 1)
                    ++macro;
                else if (val == 2)
                    ++bool_lit;
            }
            // Build a proper 4-element list: (user macro bool total).
            // Use make_pair chaining (cdr-then-prepend pattern).
            // The list reads (total . (bool . (macro . (user . ())))) — i.e.
            // car=total, cdr=(bool ...). But we want (user macro bool total).
            // So build in reverse and then return as-is (the result is
            // a list whose first element is total). The Aura code can
            // destructure via pattern match.
            //
            // Actually, building the list in REVERSE order (push each
            // onto the head) would give (total . (bool . (macro . (user))))
            // which when iterated left-to-right yields total, bool, macro,
            // user. That's the wrong order. Build FORWARD: prepend each
            // new element to the previous list.
            EvalValue result = make_void();
            auto append = [&](std::int64_t v) {
                auto pid = ws.pairs.size();
                ws.push_stamped_pair({make_int(v), result});
                result = make_pair(pid);
            };
            append(static_cast<std::int64_t>(user));
            append(static_cast<std::int64_t>(macro));
            append(static_cast<std::int64_t>(bool_lit));
            append(static_cast<std::int64_t>(total));
            // Now result is (user (macro (bool (total . ()))))
            return result;
        });

    // (query:schema-of-marker marker-name) — Issue #248:
    // return (NodeId . type-name) pairs for nodes with the given
    // SyntaxMarker AND a non-zero type_id_ (i.e., the type
    // checker has inferred a type for them).
    //
    // Use this to introspect macro-introduced code's inferred
    // types. Example:
    //   (query:schema-of-marker "MacroIntroduced")
    //   → ((3 . "int") (5 . "lambda") ...)
    //
    // Optional 2nd arg: integer limit N. Caps the result list
    // at N entries.
    //
    // If no workspace is set, returns '().
    //
    // Note: this is the *observability* side of #248. The
    // enforcement side (using the schema to reject mutations
    // that would break macro type invariants) is deferred.
    // Multi-arg (marker-name [limit]) — public; cannot pass args via stats:get.
    sink_query_prim("query:schema-of-marker", [ws, mev](const auto& a) -> EvalValue {
        std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
        if (a.empty() || a.size() > 2 || !is_string(a[0]))
            return mev("bad-arg", "usage: (query:schema-of-marker marker-name) or "
                                  "(query:schema-of-marker marker-name limit-int)");
        if (!ws.workspace_flat)
            return mev("no-workspace", "no workspace AST loaded");
        if (!ws.type_registry)
            return mev("no-registry", "no type registry available");

        auto idx = as_string_idx(a[0]);
        if (idx >= ws.string_heap.size())
            return mev("bad-arg", "marker name string index out of range");
        auto marker_name = ws.string_heap[idx];

        // Map name → SyntaxMarker enum
        aura::ast::SyntaxMarker target = aura::ast::SyntaxMarker::User;
        if (marker_name == "User") {
            target = aura::ast::SyntaxMarker::User;
        } else if (marker_name == "MacroIntroduced") {
            target = aura::ast::SyntaxMarker::MacroIntroduced;
        } else if (marker_name == "BoolLiteral") {
            target = aura::ast::SyntaxMarker::BoolLiteral;
        } else {
            return mev("unknown-marker", std::string("unknown marker name: \"") + marker_name +
                                             "\" (expected User / MacroIntroduced / BoolLiteral)");
        }

        std::int64_t limit = -1;
        if (a.size() == 2) {
            if (!is_int(a[1]))
                return mev("bad-arg", "limit must be an integer");
            limit = as_int(a[1]);
            if (limit < 0)
                return mev("bad-arg", "limit must be non-negative");
        }

        auto& flat = *ws.workspace_flat;
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ws.type_registry);
        EvalValue result = make_void();
        std::int64_t emitted = 0;
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            if (limit >= 0 && emitted >= limit)
                break;
            if (flat.marker(id) != target)
                continue;
            // Issue #248: only include nodes with a non-zero
            // type_id_ (i.e., the type checker has inferred a
            // type for them). Nodes with type_id_ == 0 haven't
            // been typed yet — they're "schema-less" in the
            // sense that we don't know their expected type.
            const auto type_id_value = flat.type_id(id);
            if (type_id_value == 0)
                continue;
            // Convert uint32_t to TypeId. The FlatAST stores
            // just the index; TypeId requires (index, generation).
            // The type checker uses generation=1 as a default
            // (see type_checker_impl.cpp:1505: TypeId{index, 1}).
            std::string type_name;
            try {
                auto tname = treg.name_of(aura::core::TypeId{type_id_value, 1});
                type_name = std::string(tname);
            } catch (...) {
                // [SILENCE-PRIM-#615] type_name fallback for unknown
                // / unregistered TypeId — display-only path; caller
                // handles empty via the "<unnamed>" branch below.
                type_name = "<unknown>";
            }
            if (type_name.empty())
                type_name = "<unnamed>";
            // Build the pair: (NodeId . type-name)
            auto name_idx = ws.string_heap.mint(type_name);
            auto name_ev = make_string(name_idx);
            auto pid = ws.pairs.size();
            ws.push_stamped_pair({make_int(static_cast<std::int64_t>(id)), name_ev});
            auto pair_ev = make_pair(pid);
            // Prepend to result
            auto list_pid = ws.pairs.size();
            ws.push_stamped_pair({pair_ev, result});
            result = make_pair(list_pid);
            ++emitted;
        }
        return result;
    });

    // ═══════════════════════════════════════════════════════════════
    // P8: Query/Transform EDSL 扩展 — pattern matching
    // ═══════════════════════════════════════════════════════════════
}

// Issue #5031: pattern registration phase.
// Issue #5031: per-call state for (query :pattern). The registration used to be a
// single 600-line lambda; the responsibility methods below carry the same body
// slices in the same order so names, guards, early returns and captured owners
// are unchanged. One instance is built per call (never shared across threads).
struct WorkspacePatternCall {
    WorkspacePatternCall(WorkspaceQueryState state, MakeErrorVal err_fn, Evaluator& evaluator,
                         BeginWorkspaceQueryEpochFn begin_fn,
                         EndWorkspaceQueryEpochMaybeResultFn end_fn)
        : ws(std::move(state))
        , mev(std::move(err_fn))
        , ev(evaluator)
        , begin_query_epoch(std::move(begin_fn))
        , end_query_epoch_maybe_result(std::move(end_fn)) {}

    WorkspaceQueryState ws;
    MakeErrorVal mev;
    Evaluator& ev;
    BeginWorkspaceQueryEpochFn begin_query_epoch;
    EndWorkspaceQueryEpochMaybeResultFn end_query_epoch_maybe_result;
    // Issue #2192 QueryEpoch for this call.
    aura::core::QueryEpoch qe{};
    // Issue #289 / #481 / #1374: keyword flags (nested_arity defaults to Kleene).
    bool have_pattern = false;
    std::size_t pattern_string_idx = 0;
    bool include_macro_introduced = false;
    bool as_query_result = false;
    bool nested_arity = true;
    bool with_markers = false;
    // Issue #4933 pattern parse cache + #2363 GeneralObjectPin adopt (site 4/7).
    aura::ast::StringPool* pat_pool = nullptr;
    aura::ast::FlatAST* pat_flat = nullptr;
    aura::ast::NodeId pattern_root = aura::ast::NULL_NODE;
    std::uint32_t wildcard_sym = 0;
    aura::core::lifetime::GeneralObjectPin pat_pool_pin;
    aura::core::lifetime::GeneralObjectPin pat_flat_pin;
    // Issue #482 QueryMatcher for this call.
    std::unique_ptr<aura::compiler::QueryMatcher> matcher_ptr;
    aura::ast::FlatAST* flat_ptr = nullptr;
    EvalValue result = make_void();
    // Issue #186 / #211 / #289 / #292 walk-shape pre-computation.
    aura::ast::NodeView pat_root_node;
    std::size_t pat_child_count = 0;
    bool pat_root_is_wildcard = false;
    bool pat_has_ellipsis = false;
    bool pat_is_guard = false;
    bool use_index_fast_path = false;
    std::uint64_t macro_skips_this_query = 0;

    template <typename PinChildrenFn>
    EvalValue run(std::span<const EvalValue> a, const PinChildrenFn& pin_query_children);
    std::optional<EvalValue> parse_args(std::span<const EvalValue> a);
    std::optional<EvalValue> prepare_match();
    std::optional<EvalValue> prepare_walk();
    [[nodiscard]] bool check_guard();
    std::optional<EvalValue> walk();
    EvalValue finish();
};

// Issue #5031: (query :pattern) keyword + pattern-string parsing.
std::optional<EvalValue> WorkspacePatternCall::parse_args(std::span<const EvalValue> a) {
    auto& ws = this->ws;
    auto& mev = this->mev;
    auto& ev = this->ev;
    // Issue #3103 helpers live at TU scope (stamp_query_result_full_provenance
    // / query_result_is_fresh_with_refs) — nested defs are not C++.

    // Issue #3103: opt-in QueryResult binding (default bare list).
    // Issue #289 / #481 / #1374: nested-arity / Kleene-star ellipsis.
    // Default (#t) is Kleene (`...` consumes 0..N consecutive
    // children). Set `:nested-arity #f` or `:strict-arity #t` to
    // opt back into the pre-#289 strict single-subtree wildcard
    // behavior (`...` consumes exactly 1 child). The :strict-arity
    // keyword is a discoverable alias for :nested-arity #f —
    // both flip the matcher to position-by-position matching.
    // Issue #1374: mutate:replace-pattern shares QueryMatcher and
    // the same default (Kleene) so query-then-mutate pipelines see
    // the same node set without an explicit :nested-arity flag.
    // Issue #289: result format. Default (false) preserves the
    // pre-#289 result shape — a flat list of NodeIds. When
    // #t, each result item is a (NodeId . marker-int) pair so
    // agents can see which matches came from macro-expanded
    // code without a separate provenance query.
    for (std::size_t ai = 0; ai < a.size(); ++ai) {
        if (is_string(a[ai])) {
            if (have_pattern)
                return mev("bad-arg", "query:pattern: multiple pattern strings");
            have_pattern = true;
            pattern_string_idx = as_string_idx(a[ai]);
            if (pattern_string_idx >= ws.string_heap.size())
                return mev("bad-arg", "pattern string index out of range");
        } else if (is_keyword(a[ai])) {
            auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ws.keyword_table.size())
                return mev("bad-arg", "unknown keyword");
            auto kw = ws.keyword_table[kidx];
            // Issue #289: shared bool/optional-int flag consumer
            // for the three new keyword args. `target` defaults
            // to #t when the value is omitted (just keyword alone).
            auto consume_bool = [&](bool& target) {
                target = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        target = as_bool(a[ai + 1]);
                    else
                        target = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
            };
            if (kw == ":include-macro-introduced" || kw == ":allow-macro-introduced" ||
                kw == ":allow-macro?") {
                // Issue #3354: :allow-macro? is the mutate keyword (parity).
                consume_bool(include_macro_introduced);
            } else if (kw == ":exclude-macro-introduced") {
                // Issue #922: explicit hygiene predicate for safe
                // self-evolution. Default exclude (include=false) is
                // already the behavior when the keyword is absent;
                // this keyword makes the filter discoverable for AI
                // agents. :exclude-macro-introduced #t → skip MacroIntroduced
                // (safe); #f → allow MacroIntroduced in results.
                bool exclude = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        exclude = as_bool(a[ai + 1]);
                    else
                        exclude = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
                include_macro_introduced = !exclude;
            } else if (kw == ":respect-hygiene") {
                // Issue #547: discoverable alias for
                // :include-macro-introduced. Same semantics
                // (skip MacroIntroduced by default for
                // hygiene safety); the keyword reads more
                // naturally for the EDSL self-evolution
                // use case.
                bool v = false;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        v = as_bool(a[ai + 1]);
                    else
                        v = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
                include_macro_introduced = v;
            } else if (kw == ":nested-arity") {
                consume_bool(nested_arity);
            } else if (kw == ":strict-arity") {
                // Issue #481: discoverable alias for the strict
                // single-subtree wildcard mode (pre-#289 default).
                // Equivalent to `:nested-arity #f`.
                bool v = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        v = as_bool(a[ai + 1]);
                    else
                        v = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
                nested_arity = !v;
            } else if (kw == ":with-markers") {
                consume_bool(with_markers);
            } else if (kw == ":as-query-result" || kw == ":query-result") {
                // Issue #2933: return QueryResult hash (matches +
                // QueryEpoch) instead of bare match list.
                consume_bool(as_query_result);
            } else {
                return mev("bad-arg", std::string("unknown query:pattern keyword: ") + kw);
            }
        } else {
            return mev("bad-arg",
                       "usage: (query :pattern expr [:include-macro-introduced [#t]]"
                       " [:allow-macro-introduced [#t]] [:allow-macro? [#t]]"
                       " [:exclude-macro-introduced [#t|#f]]"
                       " [:nested-arity [#t|#f]] [:strict-arity [#t]] [:with-markers [#t]]"
                       " [:as-query-result])");
        }
    }
    // Issue #3354: global hygiene:set-allow-macro-mutate! unlocks
    // query:pattern the same as mutate (query_hygiene_allow_macro).
    include_macro_introduced = query_hygiene_allow_macro(ev, a, include_macro_introduced);
    if (!have_pattern)
        return mev("bad-arg", "query:pattern: missing pattern string");

    return std::nullopt;
}

// Issue #5031: (query :pattern) pattern parse/cache + matcher construction.
std::optional<EvalValue> WorkspacePatternCall::prepare_match() {
    auto& ws = this->ws;
    auto& ev = this->ev;
    // Phase 2.5.0: pat_pool stays separate from canonical_pool. The
    // wildcard "..." sym is intern'd in pat_pool so pat_node.sym_id
    // comparisons work — sharing the canonical pool would mix
    // pattern-specific garbage into the long-lived workspace, and the
    // pattern's sym_ids would clash with workspace sym_ids (different
    // ASTs, same pool). Documented exception to the canonical-pool
    // migration — see commit 14682c5.
    // Issue #4933: the parse is text-only, so an identical pattern text
    // is parsed once per temp_arena generation instead of on every
    // call (two arena creates + parse_to_flat + wildcard intern).
    // (gc-temp) resets the arena and drops the cache.
    const std::string& pattern_text = ws.string_heap[pattern_string_idx];
    aura::compiler::PatternParseCacheEntry cached_pattern;
    const bool pattern_cached = ev.lookup_pattern_parse(pattern_text, cached_pattern);
    pat_pool = pattern_cached ? cached_pattern.pool : nullptr;
    pat_flat = pattern_cached ? cached_pattern.flat : nullptr;
    pattern_root = pattern_cached ? cached_pattern.root : aura::ast::NULL_NODE;
    wildcard_sym = pattern_cached ? cached_pattern.wildcard_sym : 0;
    if (!pattern_cached) {
        auto alloc = ws.temp_arena->allocator();
        pat_pool = ws.temp_arena->create<aura::ast::StringPool>(alloc);
        pat_flat = ws.temp_arena->create<aura::ast::FlatAST>(alloc);
    }
    // Issue #2363: GeneralObjectPin adopt (site 4/7) — query:pattern.
    // Issue #2840: production required-mode fail-closed on pin wire.
    if (!aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
            pat_pool_pin, pat_flat_pin, static_cast<void*>(pat_pool), static_cast<void*>(pat_flat)))
        return make_void();
    if (!pattern_cached) {
        auto pr = aura::parser::parse_to_flat(pattern_text, *pat_flat, *pat_pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            return make_void();
        pattern_root = pr.root;
        // Intern "..." in the pattern pool for wildcard matching.
        // (Symbol comparison keeps the wildcard + capture paths
        // orthogonal — "?x" is a capture, "..." is the legacy
        // single-subtree / new Kleene-star wildcard, never both.)
        wildcard_sym = pat_pool->intern("...");
        ev.store_pattern_parse(
            pattern_text, aura::compiler::PatternParseCacheEntry{ws.temp_arena, pat_pool, pat_flat,
                                                                 pattern_root, wildcard_sym});
    }

    // Issue #482: use the shared QueryMatcher from query_matcher.hh.
    // Same matcher used by mutate:replace-pattern, so the two
    // primitives agree on which nodes match a pattern regardless
    // of :nested-arity mode.
    // Issue #2123: default skip MacroIntroduced (!include); opt-in
    // bumps pattern_include_macro_opt_in_total for dashboards.
    if (include_macro_introduced) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            m->pattern_include_macro_opt_in_total.fetch_add(1, std::memory_order_relaxed);
            m->hygiene_include_total.fetch_add(1, std::memory_order_relaxed); // #2525
        }
    }
    matcher_ptr = std::make_unique<aura::compiler::QueryMatcher>(
        ws.workspace_flat, ws.workspace_pool, pat_flat, pat_pool, wildcard_sym, nested_arity,
        !include_macro_introduced);

    // ─── Per-match state (Issue #289, refactored in #482) ───────
    // Captures are stored as an insertion-ordered vector (linear
    // scan lookup is fine — typical patterns have < 10 captures;
    // the alternative unordered_map adds complexity for
    // save/restore during backtracking). Backtracking uses a
    // savepoint pattern: snapshot the current size, restore by
    // truncating the vector.


    flat_ptr = ws.workspace_flat;
    result = make_void();

    return std::nullopt;
}

// Issue #5031: (query :pattern) walk-shape pre-computation.
std::optional<EvalValue> WorkspacePatternCall::prepare_walk() {
    auto& matcher = *matcher_ptr;
    // Issue #186 Phase 1: pre-compute the pattern's children
    // count once. The outer loop can then skip nodes whose
    // children count doesn't match the pattern's children
    // count, avoiding the recursive descent into subtrees
    // that can't possibly match. For large ASTs (500-5000
    // nodes) this is a real win — the O(N × Depth) becomes
    // O(N) when the pattern's children count is a strong
    // filter.
    pat_root_node = pat_flat->get(pattern_root);
    pat_child_count = pat_root_node.children.size();
    pat_root_is_wildcard =
        pat_root_node.tag == aura::ast::NodeTag::Variable && pat_root_node.sym_id == wildcard_sym;
    // Issue #289: pre-compute whether the pattern contains any
    // "..." descendant. In Kleene mode + ellipsis anywhere in
    // the pattern, the workspace arity is not fixed, so the
    // (tag, arity) index fast path can't prune by arity — we
    // must do a full walk. In the default strict mode the
    // arity is still fixed (single-subtree wildcard), so the
    // index helps regardless of ellipsis presence.
    pat_has_ellipsis = matcher.pat_has_ellipsis_rec(pattern_root);
    // Issue #292: (:guard <sub-pat> "expr") wrappers have
    // tag=Call, arity=2-3 — the index fast path would skip
    // positions whose (tag, arity) doesn't match. Force
    // slow path for guard wrappers.
    pat_is_guard = matcher.is_guard_root(pattern_root);
    use_index_fast_path =
        !pat_root_is_wildcard && !pat_is_guard && (!nested_arity || !pat_has_ellipsis);

    return std::nullopt;
}

// Issue #292: guard predicate support. After
// match_subtree returns true, check pending_guards_ on
// the matcher. If a guard is pending, build a let
// expression that binds each ?capture to its captured
// NodeId (as int), eval the guard string, and accept
// the match only if the guard returns truthy. The
// captures used here are pat-side sym_ids (e.g. "?x")
// which the matcher recorded during match_subtree;
// we resolve them via pat_pool to get the binding
// name.
[[nodiscard]] bool WorkspacePatternCall::check_guard() {
    auto& matcher = *matcher_ptr;
    auto& ws = this->ws;
    auto& ev = this->ev;
    if (!matcher.has_pending_guard())
        return true;
    const auto& pg = matcher.take_pending_guard();
    // Build let source. Each capture: (name value).
    // The captured value is the workspace node's value
    // (LiteralInt int_value) if applicable, else the
    // NodeId. This makes the guard expression natural
    // to write — the user does (> ?x 0) not (> <node-id> 0).
    std::string let_src = "(let (";
    for (const auto& kv : pg.captures) {
        // Skip sentinel sym_id 0 (wildcard captures).
        if (kv.first == 0)
            continue;
        auto name = pat_pool->resolve(kv.first);
        if (name.empty() || name[0] != '?')
            continue;
        // Issue #1695: capture values are StableNodeRef.
        const auto cap_id = kv.second.id;
        int64_t bind_value = static_cast<int64_t>(cap_id);
        if (cap_id != aura::ast::NULL_NODE && cap_id < ws.workspace_flat->size()) {
            auto wsn = ws.workspace_flat->get(cap_id);
            if (wsn.tag == aura::ast::NodeTag::LiteralInt) {
                bind_value = wsn.int_value;
            }
        }
        let_src += "(" + std::string(name) + " " + std::to_string(bind_value) + ")";
    }
    let_src += ") " + pg.guard_expr + ")";
    // Parse the let source into a temp flat and eval
    // it in top_env. This is the same parse_to_flat +
    // eval_flat pipeline used elsewhere in this file
    // (see pattern parse above); we use ws.temp_arena
    // so (gc-temp) reclaims it per call.
    auto alloc = ws.temp_arena->allocator();
    auto* guard_pool = ws.temp_arena->create<aura::ast::StringPool>(alloc);
    auto* guard_flat = ws.temp_arena->create<aura::ast::FlatAST>(alloc);
    // Issue #2363: GeneralObjectPin adopt (site 5/7) — query:pattern guard.
    aura::core::lifetime::GeneralObjectPin guard_pool_pin;
    aura::core::lifetime::GeneralObjectPin guard_flat_pin;
    // Issue #2840: production required-mode fail-closed on pin wire.
    bool ok = false;
    if (!aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
            guard_pool_pin, guard_flat_pin, static_cast<void*>(guard_pool),
            static_cast<void*>(guard_flat)))
        return false; // reject guard under required pin fail
    auto pr = aura::parser::parse_to_flat(let_src, *guard_flat, *guard_pool);
    if (pr.success && pr.root != aura::ast::NULL_NODE) {
        auto gr = ev.eval_flat(*guard_flat, *guard_pool, pr.root, ev.top_env());
        if (gr) {
            auto& gv = *gr;

            // Truthy = non-zero int, non-#f, non-void.
            if (types::is_int(gv))
                ok = (types::as_int(gv) != 0);
            else if (types::is_bool(gv))
                ok = types::as_bool(gv);
            else if (types::is_pair(gv))
                ok = true;
        }
    }

    matcher.clear_pending_guard();
    return ok;
}

// Issue #5031: (query :pattern) match walk (index fast path + full walk).
std::optional<EvalValue> WorkspacePatternCall::walk() {
    auto& ws = this->ws;
    auto& ev = this->ev;
    auto& matcher = *matcher_ptr;
    auto& flat = *flat_ptr;
    // Walk every node in workspace and try matching at each position.
    // Issue #140 / #1636 / #1892: MANDATE default skip of
    // SyntaxMarker::MacroIntroduced roots (and recursive subtrees via
    // QueryMatcher). Hygiene correctness for AI self-evolution:
    // matching macro-introduced code as user code would leak into
    // mutate feedback loops. Opt-in only via
    // :include-macro-introduced / :allow-macro-introduced #t.
    //
    // Issue #186: also skip nodes whose children count doesn't
    // match the pattern's children count (the pattern's
    // children are the only subtree that can match). This is
    // a quick early-exit that's safe because:
    //   - If pat_root is a wildcard "..." → no constraint
    //   - Otherwise, the children count must match exactly
    //     (verified later in match_subtree's default case)
    //
    // Issue #211: use the (tag, arity) index to skip
    // non-matching nodes BEFORE the recursive descent.
    // For patterns where the root's (tag, arity) is rare
    // (e.g., looking for `(+ 1 2)` in a workspace with
    // mostly `define`s and `lambda`s), this is a massive
    // speedup vs. the O(N) full walk.
    //
    // The index is built lazily on first use and cached
    // per-workspace (invalidated when ws.workspace_flat is
    // changed via set_workspace_flat).
    //
    // Issue #1892: count skips this call for TypedMutationAudit
    // (one summary event per query — not per-node, hotpath safe).
    if (use_index_fast_path) {
        // Issue #593: tag_arity delta hits during hygiene query.
        if (flat.tag_arity_index_dirty())
            ev.bump_tag_arity_hygiene_query_delta();
        // Index lookup: find all nodes whose (tag, arity)
        // matches the pattern's root.
        //
        // Issue #1372 (closes #371 follow-up): build + bucket
        // copy under a single unique_lock via
        // snapshot_tag_arity_bucket — eliminates the race
        // window between build's lock release and shared
        // find. Match iterates the returned snapshot outside
        // the tag_arity lock (workspace shared_lock still held
        // for QueryEpoch fencing — Issue #2403 documents why
        // full match stays under workspace_mtx).
        //
        // Issue #2403: constrained (tag+arity±marker) ALWAYS
        // hits composite index. Empty bucket is still a hit
        // (index used; miss counter only for unconstrained).
        const std::uint32_t pat_tag_val = static_cast<std::uint32_t>(pat_root_node.tag);
        const std::uint64_t pat_key =
            (static_cast<std::uint64_t>(pat_tag_val) << ::aura::scale::kBits32) |
            static_cast<std::uint64_t>(pat_child_count);
        // Issue #1501 / #1892: hygiene default uses user-only tag_arity
        // index (MacroIntroduced roots excluded at bucket serve time).
        // trigger 0 = LazyQuery (PatternIndexRebuildTrigger).
        const auto bucket =
            ev.snapshot_tag_arity_bucket(pat_key, /*trigger=*/0,
                                         /*skip_macro_introduced=*/!include_macro_introduced);
        // #2403 AC1: composite hit for constrained path (incl. empty).
        ev.bump_query_index_composite_hit();
        if (bucket.empty()) {
            // No nodes match the pattern's (tag, arity).
            // Skip the full walk. Structural miss kept for #423
            // empty-bucket fast-exit telemetry.
            ev.bump_pattern_structural_index_miss();
            return end_query_epoch_maybe_result(qe, ws.workspace_flat, make_void(),
                                                as_query_result);
        }
        ev.bump_pattern_structural_index_hit();
        ev.bump_total_query_calls();
        for (aura::ast::NodeId id : bucket) {
            if (id >= flat.size())
                continue;
            // Issue #4163: skip free-list tombstones (#261/#1299 —
            // node_gen_==0). A warm bucket can still hold a freed
            // id: free_orphan_nodes_from leaves parent_ set (the
            // #484 parent-based checks cannot catch it) and the
            // quiet sync path (same size+gen) never re-prunes, so
            // the serve loop is the last line of defense before a
            // recycled NodeId reaches the schema-2 QueryResult.
            if (flat.is_free_slot(id))
                continue;
            if (!include_macro_introduced && flat.is_macro_introduced(id)) {
                // Issue #458 / #1501 / #1609 / #1636 / #1892: MANDATE
                // force-skip MacroIntroduced on query:pattern hot path
                // (default hygiene) unless :allow-macro-introduced #t.
                ev.bump_macro_introduced_skipped_in_query();
                ++macro_skips_this_query;
                if (flat.provenance(id) != 0)
                    ev.bump_macro_hygiene_provenance_violation();
                continue;
            }
            // Issue #289: fresh per-match state. Captures
            // and depth are reset so a failed match doesn't
            // pollute the next position's attempt.
            matcher.state.captures.clear();
            matcher.state.depth = 0;
            if (matcher.match_subtree(id, pattern_root)) {
                // Issue #292: guard predicate check.
                if (!check_guard())
                    continue;
                // Issue #289: result format. With
                // :with-markers #t, store a (NodeId . marker-int)
                // pair per match so agents can see which
                // matches came from macro-expanded code.
                // Default (false) keeps the pre-#289 shape —
                // flat list of NodeIds.
                EvalValue item;
                if (with_markers) {
                    auto nid_int = make_int(static_cast<std::int64_t>(id));
                    auto marker_int = make_int(static_cast<std::int64_t>(flat.marker(id)));
                    auto pair_pid = ws.pairs.size();
                    ws.push_stamped_pair({nid_int, marker_int});
                    item = make_pair(pair_pid);
                } else {
                    item = make_int(static_cast<std::int64_t>(id));
                }
                auto pid = ws.pairs.size();
                ws.push_stamped_pair({item, result});
                result = make_pair(pid);
            }
        }
    } else {
        // Full walk (Kleene + ellipsis, or wildcard root).
        // Issue #2403 AC1: unconstrained → composite miss only.
        // Issue #2525: when workspace has MacroIntroduced and default
        // hygiene is on, bump unconstrained-walk metric so Agents can
        // observe O(N) residue paths (fail-closed via metrics, not abort).
        ev.bump_query_index_composite_miss();
        ev.bump_total_query_calls();
        if (!include_macro_introduced) {
            bool has_macro = false;
            for (aura::ast::NodeId mid = 0; mid < flat.size(); ++mid) {
                if (flat.is_macro_introduced(mid)) {
                    has_macro = true;
                    break;
                }
            }
            if (has_macro) {
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->pattern_hygiene_unconstrained_walk_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
        }
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            if (!include_macro_introduced && flat.is_macro_introduced(id)) {
                ev.bump_macro_introduced_skipped_in_query();
                ++macro_skips_this_query;
                if (flat.provenance(id) != 0)
                    ev.bump_macro_hygiene_provenance_violation();
                continue;
            }
            // Issue #484: skip orphan nodes (parent_ == NULL
            // and not the workspace root). After
            // mutate:replace-pattern, the OLD matched child
            // has its parent_ cleared by set_child, leaving
            // it orphaned in the flat. Such orphans should
            // not be returned by query:pattern — they are
            // no longer reachable from the workspace tree.
            //
            // Issue #484 follow-up: marker-based
            // disambiguation. MacroIntroduced-marker
            // orphans are macro-expanded bodies cloned by
            // clone_macro_body whose cloned top got
            // MacroIntroduced marker but whose
            // macro_expand_all call failed to splice them
            // into the workspace (a separate bug — see
            // #484 follow-up). Allowing them through keeps
            // these bodies queryable. User-marker orphans
            // are typically mutate-replaced children (the
            // genuine lost-from-tree case) and should be
            // excluded.
            //
            // Edge case: if the flat has no root set (root
            // == NULL_NODE, e.g. test fixture that builds a
            // bare flat without a workspace root), every
            // node is by definition orphan. Don't skip any
            // — the caller (test fixture) is intentionally
            // exercising index operations on orphan-like
            // nodes.
            if (flat.root != aura::ast::NULL_NODE && id != flat.root &&
                flat.parent_of(id) == aura::ast::NULL_NODE && !flat.is_macro_introduced(id))
                continue;
            matcher.state.captures.clear();
            matcher.state.depth = 0;
            if (matcher.match_subtree(id, pattern_root)) {
                // Issue #292: guard predicate check.
                if (!check_guard())
                    continue;
                EvalValue item;
                if (with_markers) {
                    auto nid_int = make_int(static_cast<std::int64_t>(id));
                    auto marker_int = make_int(static_cast<std::int64_t>(flat.marker(id)));
                    auto pair_pid = ws.pairs.size();
                    ws.push_stamped_pair({nid_int, marker_int});
                    item = make_pair(pair_pid);
                } else {
                    item = make_int(static_cast<std::int64_t>(id));
                }
                auto pid = ws.pairs.size();
                ws.push_stamped_pair({item, result});
                result = make_pair(pid);
            }
        }
    }

    return std::nullopt;
}

// Issue #5031: (query :pattern) hygiene accounting + QueryEpoch finish.
EvalValue WorkspacePatternCall::finish() {
    auto& ws = this->ws;
    auto& ev = this->ev;
    auto& matcher = *matcher_ptr;
    auto& flat = *flat_ptr;
    // Issue #421 / #1892 / #2123: sync recursive hygiene skips + verify
    // default-hygiene results never surface MacroIntroduced
    // node ids (post query-split contract).
    if (matcher.recursive_macro_skipped() > 0) {
        ev.bump_pattern_recursive_macro_skipped(matcher.recursive_macro_skipped());
        // Issue #1255: strict hygiene filter also feeds macro-intro-filtered.
        ev.bump_pattern_macro_intro_filtered(matcher.recursive_macro_skipped());
        // Issue #2123: recursive skips count toward filtered total.
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            m->pattern_hygiene_filtered_total.fetch_add(matcher.recursive_macro_skipped(),
                                                        std::memory_order_relaxed);
            m->pattern_hygiene_filter_hits.fetch_add(matcher.recursive_macro_skipped(),
                                                     std::memory_order_relaxed);
            m->hygiene_skip_total.fetch_add(matcher.recursive_macro_skipped(),
                                            std::memory_order_relaxed); // #2525
        }
        macro_skips_this_query += matcher.recursive_macro_skipped();
    }
    if (matcher.macro_intro_filtered_strict() > 0) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            m->pattern_hygiene_violations_caught.fetch_add(matcher.macro_intro_filtered_strict(),
                                                           std::memory_order_relaxed);
        }
    }
    if (!include_macro_introduced) {
        const auto violations_before = ev.get_pattern_macro_filter_violations();
        ev.verify_pattern_result_hygiene(flat, result, with_markers);
        const auto violations_after = ev.get_pattern_macro_filter_violations();
        // Issue #1280 / #1892: default exclude-MacroIntroduced path is the
        // production hygiene contract for query:pattern (self-evo hotpath).
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->pattern_hygiene_default_exclude.fetch_add(1, std::memory_order_relaxed);
        // Issue #1892: TypedMutationAudit summary for this query call.
        // Success = intentional default skip (hygiene held). Error =
        // verify found MacroIntroduced leakage in results (must be 0).
        if (macro_skips_this_query > 0 || violations_after > violations_before) {
            const bool leaked = violations_after > violations_before;
            typed_audit::capture_macro_hygiene_audit(
                leaked ? "query-pattern-macro-leak" : "query-pattern-macro-skip",
                leaked ? typed_audit::AuditOutcome::Error : typed_audit::AuditOutcome::Success,
                /*target_node=*/0, static_cast<std::int64_t>(aura_fiber_current_id()),
                ev.capability_tenant_id());
        }
    }
    // Issue #2192 finish + optional #2933 QueryResult wrap.
    return end_query_epoch_maybe_result(qe, ws.workspace_flat, result, as_query_result);
}

// Issue #5031: (query :pattern) call driver — lock, checks, ordered phases.
template <typename PinChildrenFn>
EvalValue WorkspacePatternCall::run(std::span<const EvalValue> a,
                                    const PinChildrenFn& pin_query_children) {
    auto& ws = this->ws;
    auto& mev = this->mev;
    auto& ev = this->ev;
    // Issue #2403 / #2989: shared_lock spans QueryEpoch capture + match.
    // Entire match completes under the lock; SafePCVSpan pins PCV
    // storage so a writer COW cannot UAF the reader. Index path
    // keeps hold O(candidates) via composite (tag,arity±marker)
    // bucket, not O(N). Lock hold is timed for Agent SLO (RAII).
    const auto lock_t0 = std::chrono::steady_clock::now();
    std::shared_lock<std::shared_mutex> rlock(ws.workspace_mtx);
    struct QuerySharedLockTimer : ::aura::core::NoCopy {
        Evaluator& ev;
        std::chrono::steady_clock::time_point t0;
        ~QuerySharedLockTimer() {
            const auto us =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                               std::chrono::steady_clock::now() - t0)
                                               .count());
            ev.note_query_shared_lock_us(us);
        }
    } lock_timer{{}, ev, lock_t0};
    if (a.empty())
        return mev("bad-arg", "usage: (query :pattern expr [:include-macro-introduced [#t]]"
                              " [:allow-macro-introduced [#t]] [:allow-macro? [#t]]"
                              " [:exclude-macro-introduced [#t|#f]]"
                              " [:respect-hygiene [#t|#f]]"
                              " [:nested-arity [#t|#f]] [:strict-arity [#t]] [:with-markers [#t]]"
                              " [:as-query-result|#:query-result #t])");
    if (!ws.workspace_flat || !ws.workspace_pool)
        return mev("no-workspace", "no workspace AST loaded");
    qe = begin_query_epoch(ws.workspace_flat); // Issue #2192

    if (auto err = parse_args(a))
        return *err;
    if (auto err = prepare_match())
        return *err;
    auto& flat = *flat_ptr;
    // Issue #2989: pin root children for the duration of match so a
    // concurrent mutate COW cannot UAF the reader. Matcher also
    // pins per-node via children_safe_view (query_matcher.cpp).
    const auto pin_root = (flat.root != aura::ast::NULL_NODE) ? flat.root : aura::ast::NodeId{0};
    auto match_pin = pin_query_children(flat, pin_root);
    (void)match_pin;
    ev.bump_pattern_hygiene_safe_span_enforced();
    if (auto err = prepare_walk())
        return *err;
    if (auto early = walk())
        return *early;
    return finish();
}

// Issue #5031: pattern registration phase.
void register_workspace_query_pattern_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto pin_query_children = make_pin_query_children(P.ev);
    // (query :pattern "expr") — Find all nodes matching a structural pattern
    //
    // Pattern syntax:
    //   (+ 1 2)     — exact match: Call("+", 1, 2)
    //   (+ 1 ...)   — wildcard: "..." matches any single subtree
    //   fib         — matches a Variable named "fib"
    //
    // The pattern is parsed as an S-expression. A Variable named "..." acts as
    // wildcard and matches any single node or subtree.
    //
    // Optional keywords (Issue #267 / #486 / #922 / #2123 / #3354):
    //   :include-macro-introduced [#t|#f]
    //   :allow-macro-introduced [#t|#f]  — discoverable alias (#486)
    //   :allow-macro? [#t|#f]            — mutate keyword alias (#3354)
    //   :exclude-macro-introduced [#t|#f] — Issue #922 explicit hygiene
    //     predicate (default #t = safe self-evolution; opposite of include)
    //
    // Issue #2123 / #2763 production default hygiene + delta-index policy:
    //   When include is absent or #f, MacroIntroduced roots AND recursive
    //   subtrees are skipped (QueryMatcher skip_macro_introduced=true +
    //   tag_arity user-only bucket). Agents that must inspect expansion
    //   residue pass :include-macro-introduced #t / :allow-macro-introduced
    //   #t / :allow-macro? #t (or :exclude-macro-introduced #f). This is the
    //   "code as memory" contract: structural self-modify must not match
    //   macro residue by default. Index rebuild defaults to delta under
    //   low dirty ratio
    //   (#1503/#2763); full only on high dirty fraction or cold index.
    //   Metrics: pattern_hygiene_filtered_total +
    //   query-pattern-delta-rebuild-total (query:pattern-hygiene-stats /
    //   query:pattern-index-rebuild-stats).
    //
    // Issue #2989: production default is SafePCVSpan (children_columnar)
    // on every children walk + default hygiene skip MacroIntroduced
    // (user-only tag_arity index). :respect-hygiene remains the
    // historical alias for :include-macro-introduced (AC-compatible);
    // default include_macro=false is the "respect hygiene ON" contract.
    // Agents observe query:hygiene-skip-count + query:safe-span-pin-count.
    ev.primitives().add_hidden("query:pattern",
                               [ws, mev, &ev, begin_query_epoch, end_query_epoch_maybe_result,
                                pin_query_children](const auto& a) -> EvalValue {
                                   WorkspacePatternCall call{ws, mev, ev, begin_query_epoch,
                                                             end_query_epoch_maybe_result};
                                   return call.run(a, pin_query_children);
                               });
}


// Issue #5031: provenance_of registration phase.
void register_workspace_query_provenance_of_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #282: (query :provenance-of var-name) — return the
    // list of NarrowingRecords that narrowed `var-name`. Each
    // entry is a hash with keys: :predicate, :refined-type,
    // :if-node, :cond-node, :is-negation, :narrow-evidence,
    // :capture-epoch, :record-id. Empty list if no narrowing
    // found or no workspace loaded.
    //
    // Use case: AI agent debugging "why does x have type T in
    // this branch?" → calls (query :provenance-of "x") to get
    // the predicates that refined x.
    // Issue #4860: &ev is the publish lock the hash registry needs.
    ev.primitives().add_hidden("query:provenance-of", [ws, mev, &ev](const auto& a) -> EvalValue {
        if (a.size() != 1 || !ws.workspace_flat) {
            mev("bad-arg", "query:provenance-of expects 1 string arg");
            return make_void();
        }
        if (!is_string(a[0])) {
            mev("bad-arg", "query:provenance-of: arg must be a string");
            return make_void();
        }
        auto idx = as_string_idx(a[0]);
        if (idx >= ws.string_heap.size()) {
            return make_void();
        }
        std::string var_name = ws.string_heap[idx];
        const auto& flat = *ws.workspace_flat;
        const auto& log = flat.all_narrowings();
        EvalValue result = make_void();
        // Cons the results in reverse so they appear in
        // application order.
        std::vector<EvalValue> entries;
        for (const auto& rec : log) {
            if (rec.var_name != var_name)
                continue;
            // Build the entry hash. 16-slot is enough for the 9
            // fields below (3 headroom for collisions; 8 was too
            // small and the insert loop aborted with '!inserted').
            auto* ht = FlatHashTable::create(::aura::scale::kBits16);
            if (!ht)
                continue;
            // Issue #4543: mint first; size()/size()+1 guessed the indices.
            const auto pred_idx = ws.string_heap.mint(rec.predicate_src);
            const auto rtype_idx = ws.string_heap.mint(rec.refined_type_str);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"predicate", make_string(pred_idx)},
                {"refined-type", make_string(rtype_idx)},
                {"if-node", make_int(static_cast<std::int64_t>(rec.if_node))},
                {"cond-node", make_int(static_cast<std::int64_t>(rec.cond_node))},
                {"is-negation", make_bool(rec.is_negation)},
                {"narrow-evidence", make_int(static_cast<std::int64_t>(rec.narrow_evidence))},
                {"capture-epoch", make_int(static_cast<std::int64_t>(rec.capture_epoch))},
                {"record-id", make_int(static_cast<std::int64_t>(rec.record_id))},
                {"stale", make_bool(rec.stale)},
            };
            // Insert into the hash.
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
                auto kidx = ws.string_heap.mint(k);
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
            auto cons_pair = ws.pairs.size();
            ws.push_stamped_pair({make_hash(hidx), result});
            result = make_pair(cons_pair);
        }
        return result;
    });

    // Issue #282 follow-up #2: (query :provenance-of *) — list all
    // variables that have at least one narrowing provenance entry.
    // Returns a list of strings (variable names). Empty if no
    // workspace or no narrowings recorded.
    //
    // Use case: AI agent asking "what variables have been
    // narrowed in this scope?" without knowing the names up
    // front. Pairs with (query :provenance-of var) to drill
    // into specific narrowings.
    ev.primitives().add_hidden("query:provenance-of*", [ws, mev](const auto& a) -> EvalValue {
        if (a.size() != 0 || !ws.workspace_flat) {
            mev("bad-arg", "query:provenance-of* expects 0 args");
            return make_void();
        }
        const auto& flat = *ws.workspace_flat;
        const auto& log = flat.all_narrowings();
        // Use a set to dedupe (the same var may have multiple
        // entries; we just want the distinct names).
        std::unordered_set<std::string> seen;
        std::vector<std::string> names;
        for (const auto& rec : log) {
            if (seen.insert(rec.var_name).second) {
                names.push_back(rec.var_name);
            }
        }
        // Cons the result in reverse so names appear in
        // application order.
        EvalValue result = make_void();
        for (auto it = names.rbegin(); it != names.rend(); ++it) {
            std::size_t sidx = ws.string_heap.mint(*it);
            auto cons_pair = ws.pairs.size();
            ws.push_stamped_pair({make_string(sidx), result});
            result = make_pair(cons_pair);
        }
        return result;
    });
}

// Issue #5031: narrowing registration phase.
void register_workspace_query_narrowing_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #282 follow-up #5: (query:narrowings-at-mutation mutation-id) —
    // return the list of NarrowingRecord capture_epochs that
    // were LIVE at the time of the given mutation. A narrowing
    // is "live at mutation M" if its capture_epoch <= M's
    // mutation_epoch. Returns a list of (record_id . predicate)
    // pairs (the minimal info needed to identify the narrowing).
    //
    // Use case: AI agent asks "what narrowings were in effect
    // when mutation M happened?" — gives context for blame
    // queries.
    ObservabilityPrims::register_stats_impl(
        "query:narrowings-at-mutation", [ws, mev, &ev](const auto& a) -> EvalValue {
            if (a.size() != 1 || !ws.workspace_flat) {
                mev("bad-arg", "query:narrowings-at-mutation expects 1 int arg");
                return make_void();
            }
            if (!is_int(a[0])) {
                mev("bad-arg", "query:narrowings-at-mutation: arg must be an int");
                return make_void();
            }
            auto target_mid = static_cast<std::uint64_t>(as_int(a[0]));
            const auto& flat = *ws.workspace_flat;
            const auto& log = flat.all_narrowings();
            EvalValue result = make_void();
            std::vector<EvalValue> entries;
            for (const auto& rec : log) {
                // A narrowing captured at epoch E is "live at" any
                // mutation with id >= E. The mutation_epoch_ in
                // CompilerService roughly tracks the mutation_id,
                // so we use capture_epoch as a proxy.
                if (rec.capture_epoch > target_mid)
                    continue;
                // Build a hash with :record-id + :predicate + :var.
                std::size_t sidx_v = ws.string_heap.mint(rec.var_name);
                std::size_t sidx_p = ws.string_heap.mint(rec.predicate_src);
                std::size_t k_id = ws.string_heap.mint("record-id");
                std::size_t k_v = ws.string_heap.mint("var");
                std::size_t k_p = ws.string_heap.mint("predicate");
                std::size_t k_e = ws.string_heap.mint("capture-epoch");
                auto* ht = FlatHashTable::create(8);
                if (!ht)
                    continue;
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"record-id", make_int(static_cast<std::int64_t>(rec.record_id))},
                    {"var", make_string(sidx_v)},
                    {"predicate", make_string(sidx_p)},
                    {"capture-epoch", make_int(static_cast<std::int64_t>(rec.capture_epoch))},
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
                    EvalValue key_ev = make_string(k == "record-id"   ? k_id
                                                   : k == "var"       ? k_v
                                                   : k == "predicate" ? k_p
                                                                      : k_e);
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
                auto cons_pair = ws.pairs.size();
                ws.push_stamped_pair({*it, result});
                result = make_pair(cons_pair);
            }
            return result;
        });
}

// Issue #5031: dispatch registration phase.
void register_workspace_query_dispatch_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    auto& pairs = P.ws.pairs;
    auto& string_heap = P.ws.string_heap;
    // Issue #5144: query:by-marker / :node-provenance / :last-mutation-provenance
    // are dispatch-only now — but each also has a metrics stats-impl, and the
    // verb consults stats-impl before the primitive table. Mirror the body into
    // the verb fast-path map so (query :op …) keeps returning the node-id list
    // / provenance hash the old query:NAME call shape returned.
    for (const char* hidden :
         {"query:by-marker", "query:node-provenance", "query:last-mutation-provenance"}) {
        if (auto body = ev.primitives().lookup(hidden))
            (*q_impls)[hidden] = std::move(*body);
    }
    // ── Issue #1435 / #2628: (query :op …) unified dispatcher ─────
    // Canonical surface for core structural ops. Aliases live in private
    // q_impls / stats_impl only (no public add registrations).
    add("query", [&ev, &string_heap, mev, q_impls](std::span<const EvalValue> a) -> EvalValue {
        auto kw_name = [&](const EvalValue& v) -> std::string {
            if (!is_keyword(v))
                return {};
            auto kidx = as_keyword_idx(v);
            const auto& kt = ev.keyword_table();
            if (kidx >= kt.size())
                return {};
            std::string k = kt[kidx];
            if (!k.empty() && k[0] == ':')
                k = k.substr(1);
            return k;
        };
        // Issue #5009: the op may be a keyword (:node-type) or a string.
        // A string spells the retired primitive name verbatim ("qr:stable-ref-pair"),
        // which is how the long tail of reads stays reachable without a
        // second public name.
        auto as_text = [&](const EvalValue& v) -> std::string {
            if (is_string(v)) {
                auto i = as_string_idx(v);
                if (i < string_heap.size())
                    return std::string(string_heap[i]);
                return {};
            }
            return kw_name(v);
        };
        auto call_named = [&](const char* prim, std::span<const EvalValue> args) -> EvalValue {
            // Issue #2628: prefer private impl table / stats_impl (public aliases removed).
            if (q_impls) {
                auto it = q_impls->find(prim);
                if (it != q_impls->end())
                    return it->second(args);
            }
            if (auto sfn = ObservabilityPrims::lookup_stats_impl(prim))
                return (*sfn)(args);
            auto fn = ev.primitives().lookup(prim);
            if (!fn)
                return mev("no-prim", std::string("query dispatch: missing ") + prim);
            return (*fn)(args);
        };

        if (a.empty())
            return mev("bad-arg",
                       "usage: (query :op …)  ops: :node :children :parent :find :def-use "
                       ":mutation-log");

        const std::string op = as_text(a[0]);
        if (op.empty())
            return mev("bad-arg",
                       "usage: (query :op …)  ops: :node :children :parent :find :def-use "
                       ":mutation-log");
        auto rest = a.subspan(1);

        // (query :node id)
        if (op == "node")
            return call_named("query:node", rest);

        // (query :children id) | (query :children id :stable #t|#f)
        // (query :children-stable id) → same as :children + :stable #t  (#393 / #1435)
        if (op == "children" || op == "children-stable") {
            bool stable = (op == "children-stable");
            std::vector<EvalValue> forwarded;
            forwarded.reserve(rest.size());
            for (std::size_t i = 0; i < rest.size(); ++i) {
                if (is_keyword(rest[i]) && kw_name(rest[i]) == "stable") {
                    if (i + 1 < rest.size() && is_bool(rest[i + 1])) {
                        stable = as_bool(rest[i + 1]);
                        ++i; // skip bool
                        continue;
                    }
                    stable = true; // bare :stable
                    continue;
                }
                forwarded.push_back(rest[i]);
            }
            return call_named(stable ? "query:children-stable" : "query:children",
                              std::span<const EvalValue>(forwarded));
        }

        // (query :parent id) | (query :parent id :stable #t)
        // (query :parent-stable id)
        if (op == "parent" || op == "parent-stable") {
            bool stable = (op == "parent-stable");
            std::vector<EvalValue> forwarded;
            forwarded.reserve(rest.size());
            for (std::size_t i = 0; i < rest.size(); ++i) {
                if (is_keyword(rest[i]) && kw_name(rest[i]) == "stable") {
                    if (i + 1 < rest.size() && is_bool(rest[i + 1])) {
                        stable = as_bool(rest[i + 1]);
                        ++i;
                        continue;
                    }
                    stable = true;
                    continue;
                }
                forwarded.push_back(rest[i]);
            }
            return call_named(stable ? "query:parent-stable" : "query:parent",
                              std::span<const EvalValue>(forwarded));
        }

        // (query :find name) | (query :find name :where …)
        // :where rest is forwarded to query:filter when present.
        if (op == "find") {
            std::vector<EvalValue> where_preds;
            std::vector<EvalValue> find_args;
            bool in_where = false;
            for (std::size_t i = 0; i < rest.size(); ++i) {
                if (is_keyword(rest[i]) && kw_name(rest[i]) == "where") {
                    in_where = true;
                    continue;
                }
                if (in_where)
                    where_preds.push_back(rest[i]);
                else
                    find_args.push_back(rest[i]);
            }
            if (!where_preds.empty()) {
                // Prefer filter when predicates supplied; fall back to find.
                return call_named("query:filter", std::span<const EvalValue>(where_preds));
            }
            return call_named("query:find", std::span<const EvalValue>(find_args));
        }

        // (query :def-use var)
        if (op == "def-use" || op == "defuse")
            return call_named("query:def-use", rest);

        // (query :mutation-log [n])
        if (op == "mutation-log" || op == "mutation_log")
            return call_named("query:mutation-log", rest);

        // (query :mutation-provenance [mutation-id]) — Issue #1419
        if (op == "mutation-provenance" || op == "mutation_provenance")
            return call_named("query:mutation-provenance", rest);

        // (query :root) — handy extra (not in the 6, but zero-cost)
        if (op == "root")
            return call_named("query:root", rest);

        // Issue #5009 / #5097: (query :fiber-backend) is the read of the
        // spawn backend. The body is query:fiber-backend. fiber:spawn /
        // yield / join / cancel are not query ops.
        if (op == "fiber-backend" || op == "spawn-backend")
            return call_named("qr:fiber-backend", rest);

        // Issue #5006: engine-state reads are ops of this verb.
        if (op == "api-reference")
            return call_named("qr:api-reference", std::span<const EvalValue>());
        if (op == "arena-offset")
            return call_named("query:arena-offset", std::span<const EvalValue>());
        if (op == "auto-rollback-on-panic" || op == "panic-auto-rollback")
            return call_named("panic-auto-rollback?", std::span<const EvalValue>());

        // Issue #5097: a read op names one query: primitive. The verb does
        // not scan ast: / workspace: / dirty: / mutation-log: / syntax: /
        // fiber:. A string op is the query: name itself ("qr:diff"),
        // never a retired prefix. Snapshot, restore, and the scheduler are
        // not reads.
        {
            auto try_named = [&](const std::string& prim) -> std::optional<EvalValue> {
                if (q_impls) {
                    auto it = q_impls->find(prim);
                    if (it != q_impls->end())
                        return it->second(rest);
                }
                if (auto sfn = ObservabilityPrims::lookup_stats_impl(prim))
                    return (*sfn)(rest);
                if (auto fn = ev.primitives().lookup(prim))
                    return (*fn)(rest);
                return std::nullopt;
            };
            if (op.find(':') != std::string::npos) {
                if (op.starts_with("query:")) {
                    if (auto hit = try_named(op))
                        return *hit;
                    // Bodies moved off the retired prefixes live as qr: (#3175
                    // keeps the public query: add() list small).
                    if (auto hit = try_named("qr:" + op.substr(std::string("query:").size())))
                        return *hit;
                } else if (op.starts_with("qr:")) {
                    if (auto hit = try_named(op))
                        return *hit;
                }
                return mev(
                    "no-prim",
                    "query dispatch: '" + op +
                        "' is not a query op — use (query :op). Retired prefixes "
                        "(ast: workspace: dirty: mutation-log: syntax: fiber:) are unbound.");
            }
            if (auto hit = try_named(std::string("query:") + op))
                return *hit;
            if (auto hit = try_named(std::string("qr:") + op))
                return *hit;
        }

        // Issue #4909: `(query :code)` is not an op, but the primitive
        // `query:code` exists — say so instead of only listing the ops.
        std::string hint;
        if (const std::string prim = "query:" + op; ev.primitives().lookup(prim))
            hint = " — did you mean (" + prim + " …)?";
        return mev("bad-arg", "unknown query op ':" + op +
                                  "' — use :node :children :parent :find :def-use :mutation-log "
                                  ":mutation-provenance" +
                                  hint);
    });

    // Issue #2628: core query:* public aliases removed (use (query :op)).

    // Issue #279 follow-up #4: (register-predicate! name
    // type-name) — register a custom Occurrence Typing
    // predicate. After this, (if (name x) body) refines x to
    // the named type in the then-branch (same path as built-in
    // predicates like string?, pair?, list?).
    //
    // The mapping is stored in the aura.core.mutation module's
    // process-global registry (declared in mutation.ixx,
    // defined in mutation_impl.cpp). Both this module and the
    // type_checker module share the same definition.
    add("register-predicate!",
        [&ws, &string_heap, &pairs](std::span<const EvalValue> a) -> EvalValue {
            (void)ws;
            (void)pairs;
            if (a.size() != 2 || !is_string(a[0]) || !is_string(a[1])) {
                return make_void();
            }
            auto nidx = as_string_idx(a[0]);
            auto tidx = as_string_idx(a[1]);
            if (nidx >= string_heap.size() || tidx >= string_heap.size()) {
                return make_void();
            }
            aura::ast::mutation::register_custom_predicate(string_heap[nidx], string_heap[tidx]);
            return make_bool(true);
        });

    // Issue #2933 / Issue #3766: (query :result-fresh? qr) — Agent poll of
    // QueryResult memory. SlimSurface add() (not sink). Production uses
    // query_result_is_fresh_with_refs (occupancy + node_gen_ + wrap +
    // tenant/fiber/cow) — same SSOT as resolve_query_node_arg.
    // Do not decode via query_result_check_fresh under production_defaults.
    // Soft: epoch-only #f on stale (zero extra atomics on hash-miss).
    ev.primitives().add_hidden("query:result-fresh?", [ws, mev, &ev](const auto& a) -> EvalValue {
        if (a.empty() || !is_hash(a[0]))
            return mev("bad-arg", "usage: (query :result-fresh? query-result-hash)");
        if (!ws.workspace_flat)
            return mev("no-workspace", "no workspace AST loaded");
        aura::core::QueryResult qr;
        if (!aura::compiler::query_result_decode::decode_query_result_hash(a[0], ws.string_heap,
                                                                           ws.pairs, qr))
            return mev("bad-arg", "query:result-fresh?: not a QueryResult hash");
        if (aura::compiler::typed_audit::production_defaults_active()) {
            // Issue #4165: Agent-scoped fiber resolve (per-Evaluator mint
            // when entry is fiberless) — cross-Agent freshness deny composes
            // with the stamps the security TU now produces.
            const auto fr = query_result_is_fresh_with_refs(
                qr, *ws.workspace_flat, ev.capability_tenant_id(),
                static_cast<std::uint64_t>(ev.agent_scoped_fiber_id()));
            return make_bool(fr == aura::core::QueryResultFreshness::Fresh);
        }
        const auto live_gen = static_cast<std::uint64_t>(ws.workspace_flat->generation());
        const bool fresh = aura::core::query_result_check_fresh(qr, live_gen);
        if (!fresh && aura::core::query_epoch_strict())
            return mev("query-epoch-stale", "QueryResult epoch stale under strict mode "
                                            "(see engine:metrics \"query:query-epoch-stats\")");
        return make_bool(fresh);
    });

    // Issue #2933 / #3766: (query :result-matches qr) — SlimSurface add().
    // Production occupancy-stale → stale-ref (same kind as resolve).
    // Soft: epoch-only; returns matches even when epoch advanced.
    ev.primitives().add_hidden("query:result-matches", [ws, mev, &ev](const auto& a) -> EvalValue {
        if (a.empty() || !is_hash(a[0]))
            return mev("bad-arg", "usage: (query :result-matches query-result-hash)");
        if (!ws.workspace_flat)
            return mev("no-workspace", "no workspace AST loaded");
        const std::scoped_lock registry_lock(ev.hash_tables_mutex());
        auto hidx = as_hash_idx(a[0]);
        if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
            return mev("bad-arg", "query:result-matches: invalid hash");
        auto* ht = g_hash_tables[hidx];
        std::int64_t mut = -1;
        std::int64_t gen = -1;
        EvalValue matches = make_void();
        bool have_matches = false;
        auto meta = ht->metadata();
        auto keys = ht->keys();
        auto vals = ht->values();
        for (std::size_t i = 0; i < ht->capacity; ++i) {
            // Issue #4612: a deleted slot (tombstone) is not a live key.
            if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                continue;
            EvalValue k{keys[i]};
            if (!is_string(k))
                continue;
            auto sidx = as_string_idx(k);
            if (sidx >= ws.string_heap.size())
                continue;
            const auto& s = ws.string_heap[sidx];
            EvalValue v{vals[i]};
            if (s == "matches") {
                matches = v;
                have_matches = true;
            } else if (s == "mutation-epoch" && is_int(v)) {
                mut = as_int(v);
            } else if (s == "generation" && is_int(v)) {
                gen = as_int(v);
            }
        }
        if (!have_matches)
            return mev("bad-arg", "query:result-matches: missing matches key");
        aura::core::QueryResult qr;
        const bool decoded = aura::compiler::query_result_decode::decode_query_result_hash(
            a[0], ws.string_heap, ws.pairs, qr);
        if (aura::compiler::typed_audit::production_defaults_active()) {
            // Empty-match decode miss would be Fresh (match_count==0). Fail
            // closed the same way resolve_query_result_match does.
            if (!decoded)
                return mev("bad-arg", "query:result-matches: not a QueryResult hash");
            // Issue #4165: Agent-scoped fiber resolve — same face as
            // query:result-fresh? above (per-Evaluator mint when fiberless).
            const auto fr = query_result_is_fresh_with_refs(
                qr, *ws.workspace_flat, ev.capability_tenant_id(),
                static_cast<std::uint64_t>(ev.agent_scoped_fiber_id()));
            if (fr != aura::core::QueryResultFreshness::Fresh)
                return mev("stale-ref", "query:result-matches: QueryResult not fresh");
            return matches;
        }
        if (!decoded) {
            qr.epoch.mutation_epoch = static_cast<std::uint64_t>(mut < 0 ? 0 : mut);
            qr.epoch.generation = static_cast<std::uint64_t>(gen < 0 ? 0 : gen);
        }
        const auto live_gen = static_cast<std::uint64_t>(ws.workspace_flat->generation());
        const bool fresh = aura::core::query_result_check_fresh(qr, live_gen);
        if (!fresh && aura::core::query_epoch_strict())
            return mev("query-epoch-stale", "QueryResult epoch stale under strict mode "
                                            "(see engine:metrics \"query:query-epoch-stats\")");
        return matches;
    });
}

// Issue #5031: epoch_stats registration phase.
void register_workspace_query_epoch_stats_parts(WorkspaceQueryPrims& P, PrimRegistrar add) {
    auto& ws = P.ws;
    auto& mev = P.mev;
    auto& ev = P.ev;
    auto& q_impls = P.q_impls;
    auto& begin_query_epoch = P.begin_query_epoch;
    auto& end_query_epoch = P.end_query_epoch;
    auto& end_query_epoch_maybe_result = P.end_query_epoch_maybe_result;
    auto& make_query_result_hash = P.make_query_result_hash;
    auto& unpack_query_stable_ref = P.unpack_query_stable_ref;
    auto& resolve_query_node_arg = P.resolve_query_node_arg;
    auto pin_query_children = make_pin_query_children(P.ev);
    // Issue #2192: (engine:metrics "query:query-epoch-stats") /
    // (engine:metrics "query:last-epoch") — QueryEpoch snapshot contract.
    // Issue #2933: additive QueryResult counters on the same surface.
    // Issue #3075: production_defaults arms QueryEpoch strict
    // (schema-3075 / query-epoch-production-strict-wired).
    // SlimSurface: register_stats_impl only (no new public add ceiling).
    // Schema 2192 keys: last-mutation-epoch, last-generation, last-bridge-epoch,
    // last-workspace-id, capture-total, mismatch-total, stale-total, strict,
    // current-mutation-epoch, wired, schema-2192.
    // Schema 2933 keys: query-result-created-total, query-result-fresh-hits-total,
    // query-result-stale-total, query-result-wired, schema-2933.
    // Issue #4860: &ev is the publish lock the hash registry needs.
    auto query_epoch_stats_fn = [ws, &ev](const auto&) -> EvalValue {
        aura::core::maybe_init_query_epoch_strict_from_env();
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
                auto i = ((h >> 1) + at) & (hcap - 1);
                if (meta[i] == ::aura::compiler::hash::kEmptySlot) {
                    meta[i] = fp;
                    auto kidx = ws.string_heap.mint(k_str);
                    keys[i] = make_string(static_cast<std::uint64_t>(kidx)).val;
                    vals[i] = make_int(v).val;
                    ht->size++;
                    return;
                }
            }
        };
        const auto last = aura::core::last_query_epoch();
        insert_kv("last-mutation-epoch", static_cast<std::int64_t>(last.mutation_epoch));
        insert_kv("last_mutation_epoch", static_cast<std::int64_t>(last.mutation_epoch));
        insert_kv("last-generation", static_cast<std::int64_t>(last.generation));
        insert_kv("last_generation", static_cast<std::int64_t>(last.generation));
        insert_kv("last-bridge-epoch", static_cast<std::int64_t>(last.bridge_epoch));
        insert_kv("last-workspace-id", static_cast<std::int64_t>(last.workspace_id));
        insert_kv("current-mutation-epoch",
                  static_cast<std::int64_t>(aura::core::current_mutation_epoch()));
        insert_kv("capture-total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_epoch_capture_total().load(std::memory_order_relaxed)));
        insert_kv("query_epoch_capture_total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_epoch_capture_total().load(std::memory_order_relaxed)));
        insert_kv("mismatch-total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_epoch_mismatch_total().load(std::memory_order_relaxed)));
        insert_kv("query_epoch_mismatch_total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_epoch_mismatch_total().load(std::memory_order_relaxed)));
        insert_kv("stale-total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_epoch_stale_total().load(std::memory_order_relaxed)));
        insert_kv("query_epoch_stale_total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_epoch_stale_total().load(std::memory_order_relaxed)));
        insert_kv("strict", aura::core::query_epoch_strict() ? 1 : 0);
        insert_kv("query-epoch-strict", aura::core::query_epoch_strict() ? 1 : 0);
        insert_kv("query-epoch-wired", 1);
        (insert_kv("schema-2192", ::aura::scale::kLiteralBHA),
         insert_kv("schema-query-result-wired-compat", ::aura::scale::kLiteralBHA));
        (insert_kv("issue-2192", ::aura::scale::kLiteralBHA),
         insert_kv("signature-query-epoch-wired-compat", ::aura::scale::kLiteralBHA));
        insert_kv("schema", ::aura::scale::kLiteralBHA);
        // Issue #2933: QueryResult metrics (additive on same surface).
        insert_kv("query-result-created-total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_result_created_total().load(std::memory_order_relaxed)));
        insert_kv("query_result_created_total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_result_created_total().load(std::memory_order_relaxed)));
        insert_kv("query-result-fresh-hits-total",
                  static_cast<std::int64_t>(aura::core::g_query_result_fresh_hits_total().load(
                      std::memory_order_relaxed)));
        insert_kv("query_result_fresh_hits_total",
                  static_cast<std::int64_t>(aura::core::g_query_result_fresh_hits_total().load(
                      std::memory_order_relaxed)));
        insert_kv("query-result-stale-total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_result_stale_total().load(std::memory_order_relaxed)));
        insert_kv("query_result_stale_total",
                  static_cast<std::int64_t>(
                      aura::core::g_query_result_stale_total().load(std::memory_order_relaxed)));
        insert_kv("query-result-wired",
                  static_cast<std::int64_t>(
                      aura::core::g_query_result_wired().load(std::memory_order_relaxed)));
        (insert_kv("schema-2933", ::aura::scale::kLiteralAHA),
         insert_kv("schema-query-result-tag-compat", ::aura::scale::kLiteralAHA));
        (insert_kv("issue-2933", ::aura::scale::kLiteralAHA),
         insert_kv("signature-query-result-wired-compat", ::aura::scale::kLiteralAHA));
        // Issue #3041: restamp-budget exceed → QueryEpoch stale (pollable).
        insert_kv("query-epoch-forced-stale",
                  aura::core::g_query_epoch_forced_stale().load(std::memory_order_relaxed) ? 1 : 0);
        insert_kv(
            "restamp-budget-query-epoch-stale-total",
            static_cast<std::int64_t>(aura::core::g_restamp_budget_query_epoch_stale_total().load(
                std::memory_order_relaxed)));
        insert_kv("restamp-budget-query-epoch-stale-wired", 1);
        (insert_kv("schema-3041", ::aura::scale::kLiteralCJ),
         insert_kv("schema-soft-observe-not-hard-guarantee-compat", ::aura::scale::kLiteralCJ));
        (insert_kv("issue-3041", ::aura::scale::kLiteralCJ),
         insert_kv("signature-query-epoch-forced-stale-compat", ::aura::scale::kLiteralCJ));
        // Issue #3075: production_defaults arms QueryEpoch strict
        // (default-policy residual of #3041). Additive only.
        insert_kv("query-epoch-production-strict-wired", 1);
        (insert_kv("schema-3075", ::aura::scale::kLiteralFHA),
         insert_kv("schema-query-epoch-production-strict-wired-compat",
                   ::aura::scale::kLiteralFHA));
        (insert_kv("issue-3075", ::aura::scale::kLiteralFHA),
         insert_kv("signature-query-epoch-production-strict-wired-compat",
                   ::aura::scale::kLiteralFHA));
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
    ObservabilityPrims::register_stats_impl("query:query-epoch-stats", query_epoch_stats_fn);
    // Alias: Agents looking for query:last-epoch (AC sketch).
    ObservabilityPrims::register_stats_impl("query:last-epoch", query_epoch_stats_fn);
}

void register_workspace_query_primitives(
    PrimRegistrar add, std::shared_mutex& workspace_mtx, aura::ast::FlatAST*& workspace_flat,
    aura::ast::StringPool*& workspace_pool, void*& type_registry,
    std::vector<std::string>& keyword_table, PairHeap& pairs,
    ::aura::compiler::LockedStringHeap& string_heap, aura::ast::ASTArena*& temp_arena,
    std::unordered_map<std::uint64_t, std::vector<aura::ast::NodeId>>& tag_arity_index,
    // Issue #371: shared_mutex around tag_arity_index. See
    // WorkspaceQueryState::tag_arity_index_mtx above.
    std::shared_mutex& tag_arity_index_mtx, std::function<aura::ast::StringPool*()> canonical_pool,
    std::function<void()> build_tag_arity_index, MakeErrorVal mev, Evaluator& ev) {
    // Issue #2628: private PrimFn table for op-dispatch (not public names).
    auto q_impls = std::make_shared<std::unordered_map<std::string, PrimFn>>();

    WorkspaceQueryState ws{workspace_mtx,
                           workspace_flat,
                           workspace_pool,
                           type_registry,
                           keyword_table,
                           pairs,
                           string_heap,
                           temp_arena,
                           tag_arity_index,
                           tag_arity_index_mtx,
                           canonical_pool,
                           build_tag_arity_index,
                           ev};

    WorkspaceQueryPrims P{ws, mev, ev, q_impls};
    build_workspace_query_epoch_prims(P);
    build_workspace_query_result_hash_prims(P);
    build_workspace_query_finish_prims(P);
    build_workspace_query_resolve_prims(P);

    // Issue #5031: ordered delegation over the peeled responsibility phases.
    register_workspace_query_core_parts(P, add);
    register_workspace_query_tree_parts(P, add);
    register_workspace_query_handle_parts(P, add);
    register_workspace_query_stable_ref_parts(P, add);
    register_workspace_query_ensure_ref_parts(P, add);
    register_workspace_query_ref_valid_parts(P, add);
    register_workspace_query_lookup_parts(P, add);
    register_workspace_query_lookup_nav_parts(P, add);
    register_workspace_query_filter_parts(P, add);
    register_workspace_query_node_shape_parts(P, add);
    register_workspace_query_index_parts(P, add);
    register_workspace_query_marker_parts(P, add);
    register_workspace_query_provenance_parts(P, add);
    register_workspace_query_hygiene_parts(P, add);
    register_workspace_query_pattern_parts(P, add);
    register_workspace_query_provenance_of_parts(P, add);
    register_workspace_query_narrowing_parts(P, add);
    register_workspace_query_dispatch_parts(P, add);
    register_workspace_query_epoch_stats_parts(P, add);
}

} // namespace aura::compiler::primitives_detail
