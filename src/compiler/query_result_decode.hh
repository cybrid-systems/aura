// query_result_decode.hh — Issue #3424
// Decode schema-2 QueryResult hash for resolve_mutate_node_arg /
// resolve_query_node_arg. Production query:* auto-upgrades to this hash
// (#3395 / #3286); the write/query helpers must accept it without
// dropping provenance through a raw NodeId restamp.
//
// Issue #4654: node id 0 is a REAL node. FlatAST::add_node returns
// tag_.size() when the free list is empty, so the first node a program
// allocates is id 0 (parse_expr adds the literal before add_define).
// NULL_NODE is ~0u, NOT 0 - the schema-2 occupancy block used to be
// skipped for every id-0 match (the old id-0 guard), so a later
// generation change still resolved as Fresh and the mutate write path
// took the current occupant. Only a match that carries NO node (~0u)
// skips the block now: id 0 takes the same checks as any other id.
//
// Include AFTER `module aura.compiler.evaluator;` (+ value / ast imports)
// so Pair / EvalValue / FlatAST are in scope.

#ifndef AURA_COMPILER_QUERY_RESULT_DECODE_HH
#define AURA_COMPILER_QUERY_RESULT_DECODE_HH

#if !defined(AURA_HAVE_STD_MODULE)
#include <cstdint>
#endif
#if !defined(AURA_HAVE_STD_MODULE)
#include <optional>
#endif
#if !defined(AURA_HAVE_STD_MODULE)
#include <span>
#endif
#if !defined(AURA_HAVE_STD_MODULE)
#include <string>
#endif
#if !defined(AURA_HAVE_STD_MODULE)
#include <string_view>
#endif

namespace aura::compiler::query_result_decode {

inline constexpr int kQueryResultHashResolveIssue = 3424;
// Issue #3991: add_mutate first-arg hash joins require_effect_on_ref.
inline constexpr int kQueryResultHashAddMutateIsolationIssue = 3991;
// Issue #3993: add_mutate gate_ref stamps gen from packed / hash / live
// layout (no brace-init gen=0). Soft/Off unchanged. Do not weaken #3773.
inline constexpr int kAddMutateGateRefFreshnessIssue = 3993;

// Same validator as evaluator_primitives_query_workspace.cpp (moved here
// so mutate.cpp can share it). Soft / empty matches → Fresh after epoch.
[[nodiscard]] inline aura::core::QueryResultFreshness
query_result_is_fresh_with_refs(const aura::core::QueryResult& qr, const aura::ast::FlatAST& flat,
                                std::uint64_t current_tenant_id,
                                std::uint64_t current_fiber_id) noexcept {
    const bool hard = aura::compiler::typed_audit::production_defaults_active();
    // Issue #3660: empty matches stay Fresh-after-epoch (do not consult
    // the whole-table mutation epoch). QueryEpoch finish_query_epoch
    // still returns query-epoch-stale when generation moves in-flight.
    if (qr.match_count == 0)
        return aura::core::QueryResultFreshness::Fresh;
    // Issue #4315: production set-code install id, after the empty Fresh.
    if (hard && flat.install_id() != 0 && qr.epoch.workspace_id != flat.install_id()) {
        aura::core::note_query_result_stale();
        return aura::core::QueryResultFreshness::StaleByEpoch;
    }
    // Issue #3451 / #3989: leftover-unless-eager. Nested gap and
    // outermost over-budget leftover deny held QueryResult unless the
    // node is inside the eager cone (occupancy/gen can match on
    // un-restamped leftover; lazy-align hides table-gen lag). Soft /
    // Off never set the gap (#3312 AC2) — skip extra atomics.
    const bool leftover_face =
        (hard && flat.nested_authority_gap()) ||
        (hard && (flat.restamp_over_budget_torn() || flat.restamp_last_budget_exceeded()));
    if (!qr.matches[0].has_full_provenance()) {
        if (hard)
            aura::core::note_query_result_full_provenance_stale();
        return aura::core::QueryResultFreshness::SoftOnlyNoProvenance;
    }
    if (hard && qr.matches[0].reserved != aura::core::kQueryResultMatchSchema2Prod) {
        aura::core::note_query_result_full_provenance_stale();
        return aura::core::QueryResultFreshness::SoftOnlyNoProvenance;
    }
    const auto live_cow = flat.workspace_cow_epoch();
    // Issue #3990: compare wrap at StableNodeRef uint32 width. Truncating
    // live wrap to uint16 aliases captured 0 after wrap_epoch 65536.
    const auto live_wrap = flat.wrap_epoch();
    for (std::size_t i = 0; i < qr.match_count; ++i) {
        const auto& m = qr.matches[i];
        if (hard) {
            if (current_tenant_id != 0 && m.tenant_id != current_tenant_id) {
                aura::core::note_query_result_full_provenance_tenant_mismatch();
                return aura::core::QueryResultFreshness::InvalidTenant;
            }
            if (current_fiber_id != 0 && m.fiber_id != current_fiber_id) {
                aura::core::note_query_result_full_provenance_fiber_mismatch();
                return aura::core::QueryResultFreshness::InvalidFiber;
            }
            // Issue #4425: cow 0 is birth; later layer mismatches.
            if (live_cow != 0 && m.cow_epoch_at_capture != live_cow) {
                aura::core::note_query_result_full_provenance_cow_mismatch();
                return aura::core::QueryResultFreshness::InvalidCowLayer;
            }
            // Issue #3660 / #3696: freshness is per-match occupancy / wrap,
            // not whole-table mutation_id_at_capture / hash mutation-epoch /
            // bridge-epoch (Agent hash-field compare is not the operand
            // SSOT; a reused NodeId with equal Mutation epoch is stale).
            if (m.node_id != static_cast<std::uint32_t>(aura::ast::NULL_NODE)) {
                const auto nid = static_cast<aura::ast::NodeId>(m.node_id);
                if (!flat.is_live_node(nid))
                    return aura::core::QueryResultFreshness::StaleByEpoch;
                // Issue #4654: id 0 is a REAL node (NULL_NODE is ~0u, not 0)
                // - it takes the same occupancy checks as every other id
                // (the file header carries the full rationale).
                // Issue #3989: leftover-unless-eager (reuse #3451 stale
                // counter). Overflow skips the eager accept (#3426).
                if (leftover_face && (aura::ast::restamp_hot_cone_held_overflow() ||
                                      !flat.node_eagerly_restamped(nid))) {
                    aura::core::note_query_result_stale();
                    return aura::core::QueryResultFreshness::StaleByEpoch;
                }
                // Issue #3695: packed child gen is node_gen_; a reused
                // slot with a different occupant must not resolve as success.
                if (m.generation != 0 && flat.node_gen_for(nid) != m.generation)
                    return aura::core::QueryResultFreshness::StaleByEpoch;
                // Issue #4651: a match that carries a node but NO generation
                // stamp cannot be proven fresh. The gen-0 exemption above let
                // a held schema-2 hash whose match generation was dropped to 0
                // (a bare-int match element, or a pair cdr of 0) resolve as
                // Fresh while the live slot's generation had already moved -
                // the query read (query:children / query:children-stable)
                // then walked the CURRENT occupant of the id. A live slot
                // always carries a non-zero node_gen_ (FlatAST::is_live_node),
                // so generation 0 is never a provable capture on the hard
                // face: node_id != NULL_NODE && generation == 0 is
                // StaleByEpoch. Soft / Off keep the historical shape (a
                // dropped stamp is not a hard-face failure there).
                if (m.generation == 0)
                    return aura::core::QueryResultFreshness::StaleByEpoch;
                // Issue #3990: production schema-2 always compares wrap,
                // including captured 0 vs live 65536 (same as is_valid).
                if (m.wrap_epoch != live_wrap)
                    return aura::core::QueryResultFreshness::StaleByEpoch;
            }
            continue;
        }
        if (current_tenant_id != 0 && m.tenant_id != 0 && m.tenant_id != current_tenant_id) {
            aura::core::note_query_result_full_provenance_tenant_mismatch();
            return aura::core::QueryResultFreshness::InvalidTenant;
        }
        if (current_fiber_id != 0 && m.fiber_id != 0 && m.fiber_id != current_fiber_id) {
            aura::core::note_query_result_full_provenance_fiber_mismatch();
            return aura::core::QueryResultFreshness::InvalidFiber;
        }
        if (m.cow_epoch_at_capture != 0 && live_cow != 0 && m.cow_epoch_at_capture != live_cow) {
            aura::core::note_query_result_full_provenance_cow_mismatch();
            return aura::core::QueryResultFreshness::InvalidCowLayer;
        }
        // Issue #3660: Soft also skips whole-table mutation-epoch equality.
        // Wrap mismatch still stales when the match carried a wrap stamp
        // (3424 AC2 poison; empty already returned Fresh above).
        if (m.wrap_epoch != 0 && m.wrap_epoch != live_wrap)
            return aura::core::QueryResultFreshness::StaleByEpoch;
    }
    return aura::core::QueryResultFreshness::Fresh;
}

#ifndef AURA_QUERY_RESULT_DECODE_FRESHNESS_ONLY
// Issue #4612: kTombstoneSlot. Only the full decoder reads hash slots.
// A freshness-only TU that already imported the evaluator BMI must not
// include hash_meta.h again (the include guard does not cross the BMI).
#include "hash_meta.h"

enum class HashNodeKind : std::uint8_t { NotHash = 0, Ok = 1, Stale = 2, BadArg = 3 };

struct HashNodeResolve {
    HashNodeKind kind = HashNodeKind::NotHash;
    aura::ast::NodeId node = 0;
    std::uint64_t tenant_id = 0;
    // Issue #3993: captured match stamp so add_mutate on_ref does not
    // brace-init gen=0 (false #3773 stale-ref before isolation).
    std::uint16_t generation = 0;
    std::uint32_t wrap_epoch = 0;
    std::uint64_t cow_epoch_at_capture = 0;
    std::uint32_t fiber_id = 0;
    // Issue #4651: the set-code install id at capture (#4315). The Ok arm
    // builds a StableNodeRef from this resolve and runs it through
    // ensure_valid_or_refresh, whose install fence rejects a ref whose
    // install_id_at_capture does not match the live flat.
    std::uint32_t install_id_at_capture = 0;
    const char* err_kind = "bad-arg";
    std::string err_msg;
};

template <typename StringHeap, typename PairVec>
[[nodiscard]] inline bool decode_query_result_hash(types::EvalValue arg, const StringHeap& heap,
                                                   const PairVec& pairs,
                                                   aura::core::QueryResult& out) {
    using types::as_hash_idx;
    using types::as_int;
    using types::as_pair_idx;
    using types::as_string_idx;
    using types::is_hash;
    using types::is_int;
    using types::is_pair;
    using types::is_string;
    using types::make_void;
    if (!is_hash(arg))
        return false;
    // Issue #6008: registry reads are serialized process-wide.
    const std::scoped_lock registry_lock(aura_hash_registry_mutex());
    const auto hidx = as_hash_idx(arg);
    if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
        return false;
    auto* ht = g_hash_tables[hidx];
    std::int64_t mut = -1, gen = -1, wrap = 0, cow = 0, tenant = 0, fiber = 0, mid = 0, tag = 0,
                 schema3137 = 0, workspace_id = 0;
    types::EvalValue matches = make_void();
    bool have_matches = false;
    auto meta = ht->metadata();
    auto keys = ht->keys();
    auto vals = ht->values();
    for (std::size_t i = 0; i < ht->capacity; ++i) {
        // Issue #4612: a deleted slot (tombstone) is not a live key.
        if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
            continue;
        types::EvalValue k{keys[i]};
        if (!is_string(k))
            continue;
        const auto sidx = as_string_idx(k);
        if (sidx >= heap.size())
            continue;
        const auto& s = heap[sidx];
        types::EvalValue v{vals[i]};
        if (s == "matches") {
            matches = v;
            have_matches = true;
            continue;
        }
        if (!is_int(v))
            continue;
        const auto n = as_int(v);
        if (s == "mutation-epoch")
            mut = n;
        else if (s == "generation")
            gen = n;
        else if (s == "query-result-tag" || s == "schema-query-result-tag-compat" ||
                 s == "schema-2933")
            tag = n;
        else if (s == "schema-query-result-tag-compat-a" || s == "schema-3137")
            schema3137 = n;
        else if (s == "wrap-epoch")
            wrap = n;
        else if (s == "cow-epoch-at-capture")
            cow = n;
        else if (s == "tenant-id")
            tenant = n;
        else if (s == "fiber-id")
            fiber = n;
        else if (s == "mutation-id-at-capture")
            // Issue #3696: production omits this key. Soft hashes may
            // still carry it; occupancy resolve does not consult mid.
            mid = n;
        else if (s == "workspace-id")
            // Issue #4315: set-code install id. 0 on flats that were not
            // published by production set-code.
            workspace_id = n;
    }
    if (tag == 0 && schema3137 == 0 && mut < 0)
        return false;
    out = {};
    out.epoch.mutation_epoch = static_cast<std::uint64_t>(mut < 0 ? 0 : mut);
    out.epoch.generation = static_cast<std::uint64_t>(gen < 0 ? 0 : gen);
    out.epoch.workspace_id = static_cast<std::uint32_t>(workspace_id < 0 ? 0 : workspace_id);
    const auto reserved = schema3137 != 0 ? aura::core::kQueryResultMatchSchema2Prod
                                          : (tag != 0 ? aura::core::kQueryResultMatchSchema2
                                                      : static_cast<std::uint8_t>(0));
    if (have_matches) {
        types::EvalValue cur = matches;
        while (is_pair(cur) && cur.val != make_void().val) {
            const auto outer = as_pair_idx(cur);
            if (static_cast<std::size_t>(outer) >= pairs.size())
                break;
            const auto car = pairs[outer].car;
            std::uint32_t node_id = 0;
            std::uint16_t node_gen = 0;
            bool got = false;
            if (is_int(car)) {
                node_id = static_cast<std::uint32_t>(as_int(car));
                got = true;
            } else if (is_pair(car)) {
                const auto inner = as_pair_idx(car);
                if (static_cast<std::size_t>(inner) < pairs.size()) {
                    const auto id_ev = pairs[inner].car;
                    if (is_int(id_ev)) {
                        node_id = static_cast<std::uint32_t>(as_int(id_ev));
                        got = true;
                    }
                    const auto cdr_ev = pairs[inner].cdr;
                    if (is_int(cdr_ev))
                        node_gen = static_cast<std::uint16_t>(as_int(cdr_ev));
                    else if (is_pair(cdr_ev)) {
                        // v2 spine: (id . (gen . (wrap . ...)))
                        const auto ginner = as_pair_idx(cdr_ev);
                        if (static_cast<std::size_t>(ginner) < pairs.size() &&
                            is_int(pairs[ginner].car))
                            node_gen = static_cast<std::uint16_t>(as_int(pairs[ginner].car));
                    }
                }
            }
            if (got) {
                if (!out.push_match_full(
                        node_id, node_gen, static_cast<std::uint32_t>(wrap < 0 ? 0 : wrap),
                        static_cast<std::uint64_t>(cow < 0 ? 0 : cow),
                        static_cast<std::uint32_t>(tenant), static_cast<std::uint32_t>(fiber),
                        static_cast<std::uint32_t>(mid), 0))
                    break;
                out.matches[out.match_count - 1].reserved = reserved;
            }
            cur = pairs[outer].cdr;
        }
    }
    if (out.match_count == 0 && reserved != 0) {
        // Tag-only hash with empty matches is still a QueryResult.
    }
    return true;
}

// Issue #3695: :index on mutate/query node args that take a QueryResult hash.
template <typename KeywordTable>
[[nodiscard]] inline std::optional<std::size_t>
parse_query_result_match_index(std::span<const types::EvalValue> a, const KeywordTable& kt) {
    using types::as_int;
    using types::as_keyword_idx;
    using types::is_int;
    using types::is_keyword;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!is_keyword(a[i]))
            continue;
        const auto kidx = as_keyword_idx(a[i]);
        if (kidx >= kt.size())
            continue;
        if (kt[kidx] != ":index")
            continue;
        if (i + 1 >= a.size() || !is_int(a[i + 1]))
            return std::nullopt;
        const auto n = as_int(a[i + 1]);
        if (n < 0)
            return std::nullopt;
        return static_cast<std::size_t>(n);
    }
    return std::nullopt;
}

// Shared node-operand resolve. NotHash → caller continues pair/int.
// Ok → out.node is the match identity (no occupancy restamp).
// Stale / BadArg → caller returns mev(err_kind, err_msg).
// Issue #3695: singleton still works; N>1 requires explicit :index.
template <typename StringHeap, typename PairVec>
[[nodiscard]] inline HashNodeResolve
resolve_query_result_match(types::EvalValue arg, const StringHeap& heap, const PairVec& pairs,
                           const aura::ast::FlatAST& flat, std::uint64_t tenant,
                           std::uint64_t fiber, const char* op,
                           std::optional<std::size_t> match_index = std::nullopt) {
    HashNodeResolve r;
    using types::is_hash;
    if (!is_hash(arg))
        return r;
    aura::core::QueryResult qr;
    if (!decode_query_result_hash(arg, heap, pairs, qr)) {
        r.kind = HashNodeKind::BadArg;
        r.err_kind = "bad-arg";
        r.err_msg = std::string(op) + ": not a QueryResult hash";
        return r;
    }
    const auto fresh = query_result_is_fresh_with_refs(qr, flat, tenant, fiber);
    if (fresh != aura::core::QueryResultFreshness::Fresh) {
        r.kind = HashNodeKind::Stale;
        r.err_kind = "stale-ref";
        r.err_msg = std::string(op) + ": QueryResult not fresh";
        return r;
    }
    std::size_t pick = 0;
    if (match_index.has_value()) {
        if (*match_index >= qr.match_count) {
            r.kind = HashNodeKind::BadArg;
            r.err_kind = "bad-arg";
            r.err_msg = std::string(op) + ": :index out of range";
            return r;
        }
        pick = *match_index;
    } else if (qr.match_count != 1) {
        r.kind = HashNodeKind::BadArg;
        r.err_kind = "bad-arg";
        r.err_msg = std::string(op) + ": need single match or explicit index";
        return r;
    }
    r.kind = HashNodeKind::Ok;
    r.node = static_cast<aura::ast::NodeId>(qr.matches[pick].node_id);
    r.tenant_id = qr.matches[pick].tenant_id;
    r.generation = qr.matches[pick].generation;
    r.wrap_epoch = qr.matches[pick].wrap_epoch;
    r.cow_epoch_at_capture = qr.matches[pick].cow_epoch_at_capture;
    r.fiber_id = qr.matches[pick].fiber_id;
    // Issue #4651: carry the install id (#4315) so the Ok-arm provenance
    // ensure compares the same fence the freshness gate compares.
    r.install_id_at_capture = qr.epoch.workspace_id;
    return r;
}

// Issue #4106: shared production v2-spine unpack for query prims whose
// registration lives outside the workspace TU (query :stable-ref-provenance
// in evaluator_primitives_query.cpp, query:reaches in _defuse.cpp,
// query:macro-provenance-chain in _lifecycle.cpp). Same #3396/#3398 v2
// wire shape the workspace file's local unpack_query_stable_ref lambda
// walks: (id . (gen . (wrap . (tenant . (cow . (fiber . (boundary . install)))))))
// The first int after cow is fiber. A later int is the #4315 install id.
// A bool is the boundary pin and is not an install id. The caller stamps
// via Evaluator::stamp_query_stable_ref_export and
// enforces the non-refresh rule (ensure_valid_or_refresh auto_refresh=false,
// Issue #3661). nullopt → caller returns the bare-int #3395-class face
// (raw node operand rejected under production).
template <typename PairVec>
[[nodiscard]] inline std::optional<aura::ast::FlatAST::StableNodeRef>
unpack_query_stable_ref_v2(const PairVec& pairs, types::EvalValue arg) {
    using types::as_int;
    using types::as_pair_idx;
    using types::is_int;
    using types::is_pair;
    if (!is_pair(arg))
        return std::nullopt;
    const auto outer = as_pair_idx(arg);
    if (static_cast<std::size_t>(outer) >= pairs.size())
        return std::nullopt;
    if (!is_int(pairs[outer].car))
        return std::nullopt;
    aura::ast::FlatAST::StableNodeRef ref{};
    ref.id = static_cast<aura::ast::NodeId>(as_int(pairs[outer].car));
    auto rest = pairs[outer].cdr;
    // gen
    if (!is_pair(rest))
        return std::nullopt;
    const auto p_gen = as_pair_idx(rest);
    if (static_cast<std::size_t>(p_gen) >= pairs.size())
        return std::nullopt;
    if (!is_int(pairs[p_gen].car))
        return std::nullopt;
    ref.gen = static_cast<std::uint16_t>(as_int(pairs[p_gen].car));
    rest = pairs[p_gen].cdr;
    // wrap
    if (!is_pair(rest))
        return std::nullopt;
    const auto p_wrap = as_pair_idx(rest);
    if (static_cast<std::size_t>(p_wrap) >= pairs.size())
        return std::nullopt;
    if (!is_int(pairs[p_wrap].car))
        return std::nullopt;
    ref.wrap_epoch = static_cast<std::uint32_t>(as_int(pairs[p_wrap].car));
    rest = pairs[p_wrap].cdr;
    // tenant
    if (!is_pair(rest))
        return std::nullopt;
    const auto p_tenant = as_pair_idx(rest);
    if (static_cast<std::size_t>(p_tenant) >= pairs.size())
        return std::nullopt;
    if (!is_int(pairs[p_tenant].car))
        return std::nullopt;
    ref.tenant_id = static_cast<std::uint64_t>(as_int(pairs[p_tenant].car));
    rest = pairs[p_tenant].cdr;
    // cow
    if (!is_pair(rest))
        return std::nullopt;
    const auto p_cow = as_pair_idx(rest);
    if (static_cast<std::size_t>(p_cow) >= pairs.size())
        return std::nullopt;
    if (!is_int(pairs[p_cow].car))
        return std::nullopt;
    ref.cow_epoch_at_capture = static_cast<std::uint64_t>(as_int(pairs[p_cow].car));
    rest = pairs[p_cow].cdr;
    // Issue #4315 / #4438: same tail as walk_v2. The first int is fiber
    // (0 is a real fiber so the next int stays the install id). A bool is
    // the boundary pin. A later int is install_id_at_capture. Treating that
    // int as boundary_pinned leaves install at 0, and is_valid then refuses
    // a live v2 (#4106 schema-620).
    bool saw_fiber = false;
    while (is_pair(rest)) {
        const auto p = as_pair_idx(rest);
        if (static_cast<std::size_t>(p) >= pairs.size())
            break;
        if (is_int(pairs[p].car)) {
            const auto n = as_int(pairs[p].car);
            if (!saw_fiber) {
                ref.fiber_id = static_cast<std::uint32_t>(n);
                saw_fiber = true;
            } else {
                ref.install_id_at_capture = static_cast<std::uint32_t>(n);
            }
        }
        rest = pairs[p].cdr;
    }
    return ref;
}
#endif // AURA_QUERY_RESULT_DECODE_FRESHNESS_ONLY

} // namespace aura::compiler::query_result_decode

#endif // AURA_COMPILER_QUERY_RESULT_DECODE_HH
