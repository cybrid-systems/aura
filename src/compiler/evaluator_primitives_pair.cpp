// evaluator_primitives_pair.cpp — P0 step 2: pair/list/string heap primitives
// Issue #2996: migrate evaluator_primitives_pair.cpp onto register_prim + PrimSpec.
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.
//
// aura.compiler.evaluator module partition.
// Registration uses PrimRegistrar + heap refs (FFI/adt_runtime pattern).

module;
#include "core/scale_constants.hh"
#include "compiler/locked_string_heap.hh" // Issue #4543


#include "runtime_shared.h"
#include "float_repr.hh"      // Issue #4468
#include "utf8_scalar.hh"     // Issue #4472
#include "prim_heap_quota.hh" // Issue #2916

#include "prim_registrar_scaffold.hh" // Issue #2996
#include "security_side_effect.hh"    // Issue #4057: kEffectMutate on the isolation consult
#include "compiler/hash_meta.h"       // Issue #4614: FNV-1a 64 string hash (fnv1a_bytes)
#include "core/sandbox.hh"            // Issue #4057: is_strict() production-face arm
#include "core/provenance_tracker.hh" // Issue #4057: multi_tenant_env_active() face arm

module aura.compiler.evaluator;

import std;
import aura.compiler.value;
// Issue #4863: value_type_name lives in the pure evaluator module.
import aura.compiler.evaluator_pure;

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
using types::fits_fixnum;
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
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;

namespace {

    // Issue #5313: R7RS four-deep cxr. `steps` is the walk applied to the
    // value, left to right ('a' = car, 'd' = cdr), which is the reverse of
    // the letters between c and r. Each step takes the same per-slot tenant
    // gate as cadr/caddr (#4505) before the field read. A missing or
    // non-pair spine is void, matching caar/cadr; the final field is
    // returned even when it is not a pair.
    EvalValue cxr_walk(Evaluator& ev, PairHeap& pairs, std::span<const EvalValue> a,
                       const char* name, const char* steps) {
        if (a.empty() || !is_pair(a[0]) || steps == nullptr)
            return make_void();
        auto idx = as_pair_idx(a[0]);
        if (idx >= pairs.size())
            return make_void();
        for (const char* s = steps; *s != '\0'; ++s) {
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, name)) {
                return ev.make_typed_error(std::string(name) +
                                               ": cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            const auto field = (*s == 'a') ? pairs.load_car(PairSlotId::from_size(idx))
                                           : pairs.load_cdr(PairSlotId::from_size(idx));
            if (s[1] == '\0')
                return field;
            if (!is_pair(field))
                return make_void();
            idx = as_pair_idx(field);
            if (idx >= pairs.size())
                return make_void();
        }
        return make_void();
    }

    EvalValue radix_out_of_range(Evaluator& ev, std::vector<EvalValue>& error_values,
                                 const char* who) {
        auto idx = static_cast<std::uint64_t>(
            ev.push_string_heap(std::string(who) + ": radix out of range"));
        auto e = primitives_detail::push_error_cause(error_values, make_string(idx));
        return make_error(e);
    }

    // Issue #4472: live string->number. Optional radix 2..36, default 10.
    // Integer digits go through from_chars before any double conversion so
    // values past 2^53 stay exact and [2^62, 2^63) does not abort (#4462).
    // Parse failure stays #f ([SILENCE-PRIM-#615]). A radix outside 2..36
    // is an error, not a silent decimal parse.
    EvalValue parse_string_number(Evaluator& ev, ::aura::compiler::LockedStringHeap& string_heap,
                                  std::vector<EvalValue>& error_values,
                                  std::span<const EvalValue> a) {
        if (a.empty() || !is_string(a[0]))
            return make_bool(false);
        auto i = as_string_idx(a[0]);
        if (i >= string_heap.size())
            return make_bool(false);
        // Issue #4530: a foreign numeric string must not answer with its
        // parsed value; same reader gate as string->list (#4505).
        if (!ev.inrange_string_tenant_allows(i, /*required_effects=*/0, "string->number"))
            return ev.make_typed_error(
                "string->number: cross-tenant string slot read denied (#4505)",
                aura::diag::ErrorKind::EffectDenied);
        const auto& str = string_heap[i];
        if (str.empty())
            return make_bool(false);
        int base = 10;
        if (a.size() > 1) {
            if (!is_int(a[1]))
                return radix_out_of_range(ev, error_values, "string->number");
            const auto r = as_int(a[1]);
            if (r < 2 || r > ::aura::scale::kThirtySix)
                return radix_out_of_range(ev, error_values, "string->number");
            base = static_cast<int>(r);
        }
        const auto first = str.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
            return make_bool(false);
        const auto last = str.find_last_not_of(" \t\r\n");
        const std::string_view trimmed(str.data() + first, last - first + 1);
        const bool want_float = base == 10 && (trimmed.find('.') != std::string_view::npos ||
                                               trimmed.find('e') != std::string_view::npos ||
                                               trimmed.find('E') != std::string_view::npos);
        if (!want_float) {
            std::string_view body = trimmed;
            if (!body.empty() && body.front() == '+')
                body.remove_prefix(1);
            if (body.empty())
                return make_bool(false);
            std::int64_t iv = 0;
            const char* b0 = body.data();
            const char* b1 = b0 + body.size();
            const auto [pi, eci] = std::from_chars(b0, b1, iv, base);
            if (eci == std::errc{} && pi == b1)
                return make_int_or_promote(iv);
            if (base == 10 && eci == std::errc::result_out_of_range) {
                double wide = 0;
                const char* t0 = trimmed.data();
                const char* t1 = t0 + trimmed.size();
                const auto [pf, ecf] = std::from_chars(t0, t1, wide);
                if (ecf == std::errc{} && pf == t1)
                    return make_float(wide);
            }
            return make_bool(false);
        }
        const char* start = trimmed.data();
        const char* end = start + trimmed.size();
        double fval = 0;
        const auto [pfloat, ec_float] = std::from_chars(start, end, fval);
        if (ec_float == std::errc{} && pfloat == end)
            return make_float(fval);
        return make_bool(false);
    }

} // namespace

void RegSplitParts::register_string_basics(PrimRegistrar add, Evaluator& ev, PairHeap& pairs,
                                           ::aura::compiler::LockedStringHeap& string_heap,
                                           std::vector<EvalValue>& error_values,
                                           std::atomic<std::uint64_t>* primitive_error_counter) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    register_prim(
        add, ev, "string-copy",
        [&pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty() || !is_string(a[0]))
                return make_bool(false);
            // Strings are immutable-like; just return the same reference
            return a[0];
        },
        pure_general(1, "(string) -> string", "Copy a string."));
    register_prim(
        add, ev, "string-fill!",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_string(a[0]) || !is_int(a[1]))
                return make_void();
            // Issue #2651: serialize content mutate vs concurrent reallocate.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto idx = as_string_idx(a[0]);
            if (idx >= string_heap.size())
                return make_void();
            // Issue #4428: dispatch Mutate is not an owner check. Prod face
            // compares the intern stamp and leaves the bytes unchanged on
            // mismatch. Soft/Off does not read the stamp.
            if (!ev.inrange_string_tenant_allows(idx, aura::compiler::security::kEffectMutate,
                                                 "string-fill!")) {
                return ev.make_typed_error("string-fill!: cross-tenant string slot write "
                                           "denied (#4428)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto fill_char = static_cast<char>(as_int(a[1]));
            std::fill(string_heap[idx].begin(), string_heap[idx].end(), fill_char);
            string_heap.note_write(idx); // Issue #4548: same-size content write
            return make_void();
        },
        mutate_general(2, "(string char) -> void", "Fill a string with a character."));
    register_prim(
        add, ev, "string->list",
        [&ev, &pairs, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty() || !is_string(a[0]))
                return make_bool(false);
            // Issue #2651: pairs_ + string_heap_ under alloc_storage_lock_.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto idx = as_string_idx(a[0]);
            if (idx >= string_heap.size())
                return make_bool(false);
            // Issue #4505: reader gate before the code points are read.
            if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string->list")) {
                return ev.make_typed_error(
                    "string->list: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            const auto& s = string_heap[idx];
            // Issue #4472: one code point per element. Byte length is an
            // upper bound, so the #2916 quota check stays conservative.
            if (!ev.prim_heap_quota_allow(PrimHeapDim::Pairs, pairs.size() + s.size())) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Pairs)),
                    primitive_error_counter);
            }
            std::vector<std::int64_t> cps;
            cps.reserve(s.size());
            std::size_t bi = 0;
            Utf8Unit unit;
            while (utf8_unit_at(s, bi, unit)) {
                cps.push_back(static_cast<std::int64_t>(unit.cp));
                bi += unit.nbytes;
            }
            EvalValue result = make_void();
            for (auto it = cps.rbegin(); it != cps.rend(); ++it) {
                auto pid = pairs.size();
                pairs.push_back({make_int(*it), result});
                ev.note_inrange_pair_mint(pid); // Issue #4298
                result = make_pair(pid);
            }
            return result;
        },
        pure_general(1, "(string) -> list", "Convert a string to a list of code points."));
    register_prim(
        add, ev, "list->string",
        [&ev, &pairs, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty())
                return make_bool(false);
            // Issue #2651: snapshot under lock then intern.
            std::string result;
            {
                std::scoped_lock lock(ev.alloc_storage_lock_);
                auto v = a[0];
                while (is_pair(v)) {
                    auto p = as_pair_idx(v);
                    if (p >= pairs.size())
                        break;
                    auto car = pairs.load_car(PairSlotId::from_size(p));
                    if (is_int(car)) {
                        // Issue #4472: encode a code point. ASCII stays one byte.
                        utf8_append(result, as_int(car));
                    } else if (is_string(car)) {
                        auto sidx = as_string_idx(car);
                        if (sidx < string_heap.size())
                            result += string_heap[sidx];
                    }
                    v = pairs.load_cdr(PairSlotId::from_size(p));
                }
                if (!ev.prim_heap_quota_allow(PrimHeapDim::Strings, string_heap.size() + 1)) {
                    return make_primitive_error(
                        string_heap, error_values,
                        std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Strings)),
                        primitive_error_counter);
                }
                auto sidx = string_heap.mint(std::move(result));
                return make_string(sidx);
            }
        },
        pure_general(1, "(list) -> string", "Convert a list of chars to a string."));
    register_prim(
        add, ev, "string-join",
        [&ev, &pairs, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_string(a[1]))
                return make_bool(false);
            // Issue #2651: multi-fiber long joins (overnight pads) must lock.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto delim_idx = as_string_idx(a[1]);
            if (delim_idx >= string_heap.size())
                return make_bool(false);
            // Issue #4530: reader gates before any foreign byte is joined —
            // the delimiter, every visited spine slot, and every element
            // string. Helpers are lock-free; we hold alloc_storage_lock_.
            if (!ev.inrange_string_tenant_allows(delim_idx, /*required_effects=*/0, "string-join"))
                return ev.make_typed_error(
                    "string-join: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            auto& delim = string_heap[delim_idx];
            std::string result;
            bool first = true;
            auto v = a[0];
            while (is_pair(v)) {
                auto p = as_pair_idx(v);
                if (p >= pairs.size())
                    break;
                if (!ev.inrange_slot_tenant_allows(p, /*vector_heap=*/false,
                                                   /*required_effects=*/0, "string-join"))
                    return ev.make_typed_error(
                        "string-join: cross-tenant pair slot read denied (#4505)",
                        aura::diag::ErrorKind::EffectDenied);
                auto car = pairs.load_car(PairSlotId::from_size(p));
                if (is_string(car)) {
                    auto sidx = as_string_idx(car);
                    if (sidx < string_heap.size()) {
                        if (!ev.inrange_string_tenant_allows(sidx, /*required_effects=*/0,
                                                             "string-join"))
                            return ev.make_typed_error(
                                "string-join: cross-tenant string slot read denied (#4505)",
                                aura::diag::ErrorKind::EffectDenied);
                        if (!first)
                            result += delim;
                        result += string_heap[sidx];
                        first = false;
                    }
                }
                v = pairs.load_cdr(PairSlotId::from_size(p));
            }
            if (!ev.prim_heap_quota_allow(PrimHeapDim::Strings, string_heap.size() + 1)) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Strings)),
                    primitive_error_counter);
            }
            auto sidx = string_heap.mint(std::move(result));
            return make_string(sidx);
        },
        pure_general(2, "(list string) -> string", "Join string list with a separator."));
}

void RegSplitParts::register_pair_constructor(PrimRegistrar add, Evaluator& ev, PairHeap& pairs,
                                              ::aura::compiler::LockedStringHeap& string_heap,
                                              std::vector<EvalValue>& error_values,
                                              std::atomic<std::uint64_t>* primitive_error_counter) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    // ── Pair / List / String primitives ─────────────────────────
    register_prim(
        add, ev, "cons",
        [&ev, &string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            // Issue #2651 / #1397: mint_pair locks pairs_ (recursive).
            // Issue #2916: quota is the grow path only. A freelist hit (#4459)
            // does not change pairs.size(), so it must not fail the quota.
            const auto id = ev.mint_pair(a[0], a[1], /*check_quota=*/true);
            if (id == Evaluator::kFileHeapMintDenied) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Pairs)),
                    primitive_error_counter);
            }
            return make_pair(id);
        },
        pure_general(2, "(any any) -> pair", "Construct a pair."));
    register_prim(
        add, ev, "car",
        [&ev, &pairs, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            // Issue #4322: production (query :find) / (query :children) is a
            // schema-2 hash (#3449 / #3827). The historical locator is
            // (car (query :children (car found))), which is the first match
            // NodeId on the Soft bare list. Same car on the hash returns
            // that NodeId. A hash that is not a QueryResult stays "not a pair".
            if (!a.empty() && is_hash(a[0])) {
                std::scoped_lock hlock(ev.hash_tables_mutex());
                std::scoped_lock slock(ev.alloc_storage_lock_);
                const auto hidx = as_hash_idx(a[0]);
                if (hidx < g_hash_tables.size() && g_hash_tables[hidx] &&
                    !aura_hash_gate_checked(hidx, ev.capability_tenant_id(),
                                            ev.effect_sandbox_mode(), "car")) {
                    auto* ht = g_hash_tables[hidx];
                    auto meta = ht->metadata();
                    auto keys = ht->keys();
                    auto vals = ht->values();
                    auto lookup = [&](std::string_view want) -> EvalValue {
                        for (std::size_t i = 0; i < ht->capacity; ++i) {
                            // Issue #4612: a deleted slot (tombstone) is not a live key.
                            if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                                continue;
                            auto k = EvalValue{keys[i]};
                            if (!is_string(k))
                                continue;
                            auto ki = as_string_idx(k);
                            if (ki < string_heap.size() && string_heap[ki] == want)
                                return EvalValue{vals[i]};
                        }
                        return make_void();
                    };
                    auto tag = lookup("query-result-tag");
                    auto matches = lookup("matches");
                    if (is_int(tag) && as_int(tag) == 1 && is_pair(matches)) {
                        auto mid = as_pair_idx(matches);
                        if (mid < pairs.size() &&
                            is_pair(pairs.load_car(PairSlotId::from_size(mid)))) {
                            auto inner = as_pair_idx(pairs.load_car(PairSlotId::from_size(mid)));
                            if (inner < pairs.size() &&
                                is_int(pairs.load_car(PairSlotId::from_size(inner))))
                                return pairs.load_car(PairSlotId::from_size(inner));
                        }
                    }
                }
            }
            if (a.empty() || !is_pair(a[0])) {
                // #5241: a pair-shape mismatch is a type error at creation.
                return ev.make_typed_error("car: not a pair", aura::diag::ErrorKind::TypeError);
            }
            // Issue #5740: PairHeap blocks never reallocate, so in-range reads
            // when tenant stamps are inactive need no alloc_storage_lock_.
            const auto id = as_pair_idx(a[0]);
            if (id < pairs.size() && !ev.tenant_stamps_observable())
                return pairs.load_car_relaxed(id);
            std::scoped_lock lock(ev.alloc_storage_lock_);
            if (id < pairs.size()) {
                // Issue #4298: mailbox of an in-range pair index. Prod face
                // compares the mint stamp and does not return the payload.
                if (!ev.inrange_slot_tenant_allows(id, /*vector_heap=*/false,
                                                   /*required_effects=*/0, "car")) {
                    return ev.make_typed_error("car: cross-tenant pair slot read denied (#4298)",
                                               aura::diag::ErrorKind::EffectDenied);
                }
                return pairs.load_car_relaxed(id);
            }
            // Fallback to shared pair storage (JIT/arena pairs)
            if (id < g_pair_slots.size() && g_pair_slots[id]) {
                // Issue #4111: g_pair_slots index space is process-shared - the
                // same #4057 rationale as set-car!/set-cdr!: a foreign
                // tenant's JIT pair can land at idx >= the local pair
                // vector (mailbox handoff), so the index alone is not
                // ownership. Under the production face (sandbox != 0 and
                // Strict or Restricted+MT) compare the slot's owner stamp
                // against the caller principal BEFORE the read; a foreign
                // or unstamped (0) slot is refused with the slot unread.
                // IsolationDeny rides the existing check_workspace_isolation /
                // record_audit path (fiber id + Mutation epoch) with
                // required_effects = 0 - readers consume no effects and
                // dispatch stays the single Mutate choke for writers
                // (#4036). Soft/Off: the face probe short-circuits and
                // the tenant array is never read (zero-cost contract).
                const bool prod_pair_face =
                    ev.effect_sandbox_mode() != 0 &&
                    (ev.effect_sandbox_mode() == 2 || ::aura::core::sandbox::is_strict() ||
                     ::aura::core::provenance::multi_tenant_env_active());
                if (prod_pair_face) {
                    const std::uint64_t slot_tenant = (id < g_pair_slot_tenants.size())
                                                          ? g_pair_slot_tenants[id]
                                                          : std::uint64_t{0};
                    if (slot_tenant != ev.capability_tenant_id()) {
                        (void)ev.check_workspace_isolation(
                            /*target=*/ev.capability_tenant_id(), /*ref_tenant=*/slot_tenant,
                            /*required_effects=*/0, "car");
                        return ev.make_typed_error(
                            "car: cross-tenant pair slot read denied (#4111)",
                            aura::diag::ErrorKind::EffectDenied);
                    }
                }
                return types::EvalValue{g_pair_slots[id]->car};
            }
            // Issue #2998: corrupted pair index is a true error, not silent 0.
            return ev.make_typed_error("car: corrupted pair", aura::diag::ErrorKind::InternalError);
        },
        pure_general(1, "(pair) -> any", "First element of a pair."));
    register_prim(
        add, ev, "cdr",
        [&ev, &pairs, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty() || !is_pair(a[0])) {
                // #5241: same kind at creation as car.
                return ev.make_typed_error("cdr: not a pair", aura::diag::ErrorKind::TypeError);
            }
            // Issue #5740: PairHeap blocks never reallocate, so in-range reads
            // when tenant stamps are inactive need no alloc_storage_lock_.
            const auto id = as_pair_idx(a[0]);
            if (id < pairs.size() && !ev.tenant_stamps_observable())
                return pairs.load_cdr_relaxed(id);
            std::scoped_lock lock(ev.alloc_storage_lock_);
            if (id < pairs.size()) {
                // Issue #4298: same in-range read gate as car.
                if (!ev.inrange_slot_tenant_allows(id, /*vector_heap=*/false,
                                                   /*required_effects=*/0, "cdr")) {
                    return ev.make_typed_error("cdr: cross-tenant pair slot read denied (#4298)",
                                               aura::diag::ErrorKind::EffectDenied);
                }
                return pairs.load_cdr_relaxed(id);
            }
            // Fallback to shared pair storage (JIT/arena pairs)
            if (id < g_pair_slots.size() && g_pair_slots[id]) {
                // Issue #4111: g_pair_slots index space is process-shared - the
                // same #4057 rationale as set-car!/set-cdr!: a foreign
                // tenant's JIT pair can land at idx >= the local pair
                // vector (mailbox handoff), so the index alone is not
                // ownership. Under the production face (sandbox != 0 and
                // Strict or Restricted+MT) compare the slot's owner stamp
                // against the caller principal BEFORE the read; a foreign
                // or unstamped (0) slot is refused with the slot unread.
                // IsolationDeny rides the existing check_workspace_isolation /
                // record_audit path (fiber id + Mutation epoch) with
                // required_effects = 0 - readers consume no effects and
                // dispatch stays the single Mutate choke for writers
                // (#4036). Soft/Off: the face probe short-circuits and
                // the tenant array is never read (zero-cost contract).
                const bool prod_pair_face =
                    ev.effect_sandbox_mode() != 0 &&
                    (ev.effect_sandbox_mode() == 2 || ::aura::core::sandbox::is_strict() ||
                     ::aura::core::provenance::multi_tenant_env_active());
                if (prod_pair_face) {
                    const std::uint64_t slot_tenant = (id < g_pair_slot_tenants.size())
                                                          ? g_pair_slot_tenants[id]
                                                          : std::uint64_t{0};
                    if (slot_tenant != ev.capability_tenant_id()) {
                        (void)ev.check_workspace_isolation(
                            /*target=*/ev.capability_tenant_id(), /*ref_tenant=*/slot_tenant,
                            /*required_effects=*/0, "cdr");
                        return ev.make_typed_error(
                            "cdr: cross-tenant pair slot read denied (#4111)",
                            aura::diag::ErrorKind::EffectDenied);
                    }
                }
                return types::EvalValue{g_pair_slots[id]->cdr};
            }
            // Issue #2998: corrupted pair index is a true error, not silent 0.
            return ev.make_typed_error("cdr: corrupted pair", aura::diag::ErrorKind::InternalError);
        },
        pure_general(1, "(pair) -> any", "Rest of a pair."));

    // Issue #4111: the caar/cadr/... shorthands below read only the
    // evaluator-local pair vector (idx >= its size yields void) - they
    // never fall through to g_pair_slot_tenants, so the shorthand family has no
    // ungated shared-slot read face and nested composition cannot
    // bypass the #4111 car/cdr gate (documented no-fallthrough per
    // the issue AC).
    register_prim(
        add, ev, "pair?",
        [](const auto& a) {
            if (a.empty())
                return make_bool(false);
            return make_bool(is_pair(a[0]));
        },
        pure_general(1, "(any) -> bool", "True if value is a pair."));
}

void RegSplitParts::register_pair_shorthands_first(
    PrimRegistrar add, Evaluator& ev, PairHeap& pairs,
    ::aura::compiler::LockedStringHeap& string_heap, std::vector<EvalValue>& error_values,
    std::atomic<std::uint64_t>* primitive_error_counter) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    // ── Cadr / Caddr shorthands ────────────────────────────────────
    register_prim(
        add, ev, "caar",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: the shorthand family reads the same in-range
            // pairs_ slots as car/cdr (#4298) — stamp compare before each
            // field read, deny shape identical, no effect consumed.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caar")) {
                return ev.make_typed_error("caar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_car(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caar")) {
                return ev.make_typed_error("caar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_car(PairSlotId::from_size(ci));
        },
        pure_general(1, "(pair) -> any", "car of car."));
    register_prim(
        add, ev, "cadr",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cadr")) {
                return ev.make_typed_error("cadr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_cdr(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cadr")) {
                return ev.make_typed_error("cadr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_car(PairSlotId::from_size(ci));
        },
        pure_general(1, "(pair) -> any", "car of cdr."));
    register_prim(
        add, ev, "cdar",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdar")) {
                return ev.make_typed_error("cdar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_car(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdar")) {
                return ev.make_typed_error("cdar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_cdr(PairSlotId::from_size(ci));
        },
        pure_general(1, "(pair) -> any", "cdr of car."));
    register_prim(
        add, ev, "cddr",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cddr")) {
                return ev.make_typed_error("cddr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_cdr(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cddr")) {
                return ev.make_typed_error("cddr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_cdr(PairSlotId::from_size(ci));
        },
        pure_general(1, "(pair) -> any", "cdr of cdr."));
    register_prim(
        add, ev, "caaar",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar, one compare per slot.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caaar")) {
                return ev.make_typed_error("caaar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_car(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caaar")) {
                return ev.make_typed_error("caaar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto d = pairs.load_car(PairSlotId::from_size(ci));
            if (!is_pair(d))
                return make_void();
            auto di = as_pair_idx(d);
            if (!ev.inrange_slot_tenant_allows(di, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caaar")) {
                return ev.make_typed_error("caaar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_car(PairSlotId::from_size(di));
        },
        pure_general(1, "(pair) -> any", "car of caar."));
    register_prim(
        add, ev, "caadr",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar, one compare per slot.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caadr")) {
                return ev.make_typed_error("caadr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_cdr(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caadr")) {
                return ev.make_typed_error("caadr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto d = pairs.load_car(PairSlotId::from_size(ci));
            if (!is_pair(d))
                return make_void();
            auto di = as_pair_idx(d);
            if (!ev.inrange_slot_tenant_allows(di, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caadr")) {
                return ev.make_typed_error("caadr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_car(PairSlotId::from_size(di));
        },
        pure_general(1, "(pair) -> any", "car of cadr."));
    register_prim(
        add, ev, "cadar",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar, one compare per slot.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cadar")) {
                return ev.make_typed_error("cadar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_car(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cadar")) {
                return ev.make_typed_error("cadar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto d = pairs.load_cdr(PairSlotId::from_size(ci));
            if (!is_pair(d))
                return make_void();
            auto di = as_pair_idx(d);
            if (!ev.inrange_slot_tenant_allows(di, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cadar")) {
                return ev.make_typed_error("cadar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_car(PairSlotId::from_size(di));
        },
        pure_general(1, "(pair) -> any", "car of cdar."));
}

void RegSplitParts::register_pair_shorthands_rest(
    PrimRegistrar add, Evaluator& ev, PairHeap& pairs,
    ::aura::compiler::LockedStringHeap& string_heap, std::vector<EvalValue>& error_values,
    std::atomic<std::uint64_t>* primitive_error_counter) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    register_prim(
        add, ev, "caddr",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar, one compare per slot.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caddr")) {
                return ev.make_typed_error("caddr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_cdr(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caddr")) {
                return ev.make_typed_error("caddr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto d = pairs.load_cdr(PairSlotId::from_size(ci));
            if (!is_pair(d))
                return make_void();
            auto di = as_pair_idx(d);
            if (!ev.inrange_slot_tenant_allows(di, /*vector_heap=*/false,
                                               /*required_effects=*/0, "caddr")) {
                return ev.make_typed_error("caddr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_car(PairSlotId::from_size(di));
        },
        pure_general(1, "(pair) -> any", "car of cddr."));
    register_prim(
        add, ev, "cdaar",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar, one compare per slot.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdaar")) {
                return ev.make_typed_error("cdaar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_car(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdaar")) {
                return ev.make_typed_error("cdaar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto d = pairs.load_car(PairSlotId::from_size(ci));
            if (!is_pair(d))
                return make_void();
            auto di = as_pair_idx(d);
            if (!ev.inrange_slot_tenant_allows(di, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdaar")) {
                return ev.make_typed_error("cdaar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_cdr(PairSlotId::from_size(di));
        },
        pure_general(1, "(pair) -> any", "cdr of caar."));
    register_prim(
        add, ev, "cdadr",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar, one compare per slot.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdadr")) {
                return ev.make_typed_error("cdadr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_cdr(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdadr")) {
                return ev.make_typed_error("cdadr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto d = pairs.load_car(PairSlotId::from_size(ci));
            if (!is_pair(d))
                return make_void();
            auto di = as_pair_idx(d);
            if (!ev.inrange_slot_tenant_allows(di, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdadr")) {
                return ev.make_typed_error("cdadr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_cdr(PairSlotId::from_size(di));
        },
        pure_general(1, "(pair) -> any", "cdr of cadr."));
    register_prim(
        add, ev, "cddar",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar, one compare per slot.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cddar")) {
                return ev.make_typed_error("cddar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_car(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cddar")) {
                return ev.make_typed_error("cddar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto d = pairs.load_cdr(PairSlotId::from_size(ci));
            if (!is_pair(d))
                return make_void();
            auto di = as_pair_idx(d);
            if (!ev.inrange_slot_tenant_allows(di, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cddar")) {
                return ev.make_typed_error("cddar: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_cdr(PairSlotId::from_size(di));
        },
        pure_general(1, "(pair) -> any", "cdr of cdar."));
    register_prim(
        add, ev, "cdddr",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_pair(a[0]))
                return make_void();
            auto idx = as_pair_idx(a[0]);
            if (idx >= pairs.size())
                return make_void();
            // Issue #4505: same reader gate as caar, one compare per slot.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdddr")) {
                return ev.make_typed_error("cdddr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto c = pairs.load_cdr(PairSlotId::from_size(idx));
            if (!is_pair(c))
                return make_void();
            auto ci = as_pair_idx(c);
            if (!ev.inrange_slot_tenant_allows(ci, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdddr")) {
                return ev.make_typed_error("cdddr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto d = pairs.load_cdr(PairSlotId::from_size(ci));
            if (!is_pair(d))
                return make_void();
            auto di = as_pair_idx(d);
            if (!ev.inrange_slot_tenant_allows(di, /*vector_heap=*/false,
                                               /*required_effects=*/0, "cdddr")) {
                return ev.make_typed_error("cdddr: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return pairs.load_cdr(PairSlotId::from_size(di));
        },
        pure_general(1, "(pair) -> any", "cdr of cddr."));

    // Issue #5313: the four-deep names the R7RS cxr table already calls
    // kernel primitives. String literals stay on register_prim so the
    // surface scan sees them. The walk is the reverse of the letters
    // between c and r.
    register_prim(
        add, ev, "caaaar",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "caaaar", "aaaa");
        },
        pure_general(1, "(pair) -> any", "car of caaar."));
    register_prim(
        add, ev, "caaadr",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "caaadr", "daaa");
        },
        pure_general(1, "(pair) -> any", "car of caadr."));
    register_prim(
        add, ev, "caadar",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "caadar", "adaa");
        },
        pure_general(1, "(pair) -> any", "car of cadar."));
    register_prim(
        add, ev, "caaddr",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "caaddr", "ddaa");
        },
        pure_general(1, "(pair) -> any", "car of caddr."));
    register_prim(
        add, ev, "cadaar",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cadaar", "aada");
        },
        pure_general(1, "(pair) -> any", "car of cdaar."));
    register_prim(
        add, ev, "cadadr",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cadadr", "dada");
        },
        pure_general(1, "(pair) -> any", "car of cdadr."));
    register_prim(
        add, ev, "caddar",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "caddar", "adda");
        },
        pure_general(1, "(pair) -> any", "car of cddar."));
    register_prim(
        add, ev, "cadddr",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cadddr", "ddda");
        },
        pure_general(1, "(pair) -> any", "car of cdddr."));
    register_prim(
        add, ev, "cdaaar",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cdaaar", "aaad");
        },
        pure_general(1, "(pair) -> any", "cdr of caaar."));
    register_prim(
        add, ev, "cdaadr",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cdaadr", "daad");
        },
        pure_general(1, "(pair) -> any", "cdr of caadr."));
    register_prim(
        add, ev, "cdadar",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cdadar", "adad");
        },
        pure_general(1, "(pair) -> any", "cdr of cadar."));
    register_prim(
        add, ev, "cdaddr",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cdaddr", "ddad");
        },
        pure_general(1, "(pair) -> any", "cdr of caddr."));
    register_prim(
        add, ev, "cddaar",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cddaar", "aadd");
        },
        pure_general(1, "(pair) -> any", "cdr of cdaar."));
    register_prim(
        add, ev, "cddadr",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cddadr", "dadd");
        },
        pure_general(1, "(pair) -> any", "cdr of cdadr."));
    register_prim(
        add, ev, "cdddar",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cdddar", "addd");
        },
        pure_general(1, "(pair) -> any", "cdr of cddar."));
    register_prim(
        add, ev, "cddddr",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            return cxr_walk(ev, pairs, a, "cddddr", "dddd");
        },
        pure_general(1, "(pair) -> any", "cdr of cdddr."));
}

void RegSplitParts::register_mutable_pair_ops(PrimRegistrar add, Evaluator& ev, PairHeap& pairs,
                                              ::aura::compiler::LockedStringHeap& string_heap,
                                              std::vector<EvalValue>& error_values,
                                              std::atomic<std::uint64_t>* primitive_error_counter) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    // ── Mutable pair operations ───────────────────────────────────
    // Issue #1397 + #1399: set-car!/set-cdr! mutate an existing
    // pair slot. The pair-index resolution + field write must be
    // atomic relative to concurrent `pairs_.push_back` /
    // `pairs_.resize` that may reallocate the underlying vector
    // (invalidating the resolved index).
    //
    // #1397 wrapped the field write under `alloc_storage_lock_`,
    // but idx was resolved BEFORE the lock — leaving a window
    // where another fiber's push_back could realloc pairs_ between
    // idx capture and the locked write, producing a write to the
    // wrong slot (or to freed memory).
    //
    // #1399 fix: resolve idx INSIDE the lock_guard so the
    // (idx capture → bounds check → field write) sequence is one
    // atomic critical section. Combined with #1397, this closes
    // the cross-fiber pair-mutation race.
    register_prim(
        add, ev, "set-car!",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !is_pair(a[0]))
                return make_void();
            // Issue #5190: writing a workspace-reachable pair publishes the
            // new car. Sealer runs after the lock drops.
            struct SealOnReturn {
                Evaluator& ev;
                EvalValue value{};
                bool armed = false;
                EvalValue promote_val{};
                bool promote_armed = false;
                void arm(const EvalValue& v) {
                    value = v;
                    armed = true;
                }
                void arm_promote(const EvalValue& v) {
                    promote_val = v;
                    promote_armed = true;
                }
                ~SealOnReturn() {
                    if (promote_armed)
                        ev.arena_promote_value(promote_val, "pair-set");
                    if (armed)
                        ev.seal_workspace_value(value);
                }
            } seal_on_return{ev};
            // Issue #1397 + #1399: resolve idx + bounds check + field
            // write all under alloc_storage_lock_ so concurrent
            // push_back / resize cannot realloc pairs_ between
            // idx capture and write.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto idx = as_pair_idx(a[0]);
            if (idx < pairs.size()) {
                // Issue #4298: in-range pairs_ skipped the #4057 owner compare.
                // Prod face audits a foreign mint and leaves the slot unchanged.
                if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                                   aura::compiler::security::kEffectMutate,
                                                   "set-car!")) {
                    return ev.make_typed_error("set-car!: cross-tenant pair slot write "
                                               "denied (#4298)",
                                               aura::diag::ErrorKind::EffectDenied);
                }
                // #5736: one flag-word load covers SATB, card barrier, and arena promotion.
                const auto barrier = aura_gc_barrier_load();
                if ((barrier & kAuraGcBarrierSatb) != 0) {
                    ev.gc_satb_write_slow(pairs.load_car(PairSlotId::from_size(idx)));
                    ev.inc_gc_satb_push(a[1]);
                }
                (void)pairs.store_car(PairSlotId::from_size(idx), a[1]);
                if ((barrier & kAuraGcBarrierCard) != 0)
                    ev.gc_card_mark_pair(idx, a[1]);
                if (ev.pair_is_workspace_reachable(idx))
                    seal_on_return.arm(a[1]);
                if ((barrier & kAuraGcBarrierArena) != 0) {
                    if (auto* req_frame = aura::req_arena::current_frame()) {
                        if (ev.arena_owner_for_pair(idx) != req_frame->id)
                            seal_on_return.arm_promote(a[1]);
                    }
                }
            } else if (idx < g_pair_slots.size() && g_pair_slots[idx]) {
                // Issue #4057: g_pair_slots index space is process-shared — a
                // foreign tenant's JIT pair can land at idx >= pairs_.size()
                // (mailbox handoff), so the index alone is not ownership.
                // Production face (sandbox != 0 and Strict or Restricted+MT):
                // compare the slot's owner stamp (#4036-style parallel array)
                // against the caller principal BEFORE the write; a foreign or
                // unstamped (0) slot is refused with the slot unchanged.
                // IsolationDeny goes through the existing
                // check_workspace_isolation / record_audit path (fiber id +
                // Mutation epoch). Dispatch is the single Mutate choke
                // (#4036 body-choke contract) — no second effect check in the
                // body, a single-use grant must not double-consume.
                // Soft/Off: the tenant array is never read, write proceeds.
                const std::uint64_t slot_tenant = (idx < g_pair_slot_tenants.size())
                                                      ? g_pair_slot_tenants[idx]
                                                      : std::uint64_t{0};
                const bool prod_pair_face =
                    ev.effect_sandbox_mode() != 0 &&
                    (ev.effect_sandbox_mode() == 2 || ::aura::core::sandbox::is_strict() ||
                     ::aura::core::provenance::multi_tenant_env_active());
                if (prod_pair_face && slot_tenant != ev.capability_tenant_id()) {
                    (void)ev.check_workspace_isolation(
                        /*target=*/ev.capability_tenant_id(), /*ref_tenant=*/slot_tenant,
                        aura::compiler::security::kEffectMutate, "set-car!");
                    return ev.make_typed_error("set-car!: cross-tenant pair slot write "
                                               "denied (#4057)",
                                               aura::diag::ErrorKind::EffectDenied);
                }
                const auto barrier = aura_gc_barrier_load();
                if ((barrier & kAuraGcBarrierSatb) != 0)
                    ev.gc_satb_write_slow(EvalValue{g_pair_slots[idx]->car});
                ev.inc_gc_satb_push(a[1]);
                g_pair_slots[idx]->car = a[1].val;
                if ((barrier & kAuraGcBarrierCard) != 0)
                    ev.gc_card_mark_jit_pair(a[1]);
                if (ev.pair_is_workspace_reachable(idx))
                    seal_on_return.arm(a[1]);
                if ((barrier & kAuraGcBarrierArena) != 0 &&
                    aura::req_arena::current_frame() != nullptr) {
                    seal_on_return.arm_promote(a[1]);
                }
            }
            return make_void();
        },
        mutate_general(2, "(pair any) -> void", "Set the car of a pair."));
    register_prim(
        add, ev, "set-cdr!",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !is_pair(a[0]))
                return make_void();
            // Issue #5190: same publish rule as set-car!.
            struct SealOnReturn {
                Evaluator& ev;
                EvalValue value{};
                bool armed = false;
                EvalValue promote_val{};
                bool promote_armed = false;
                void arm(const EvalValue& v) {
                    value = v;
                    armed = true;
                }
                void arm_promote(const EvalValue& v) {
                    promote_val = v;
                    promote_armed = true;
                }
                ~SealOnReturn() {
                    if (promote_armed)
                        ev.arena_promote_value(promote_val, "pair-set");
                    if (armed)
                        ev.seal_workspace_value(value);
                }
            } seal_on_return{ev};
            // Issue #1397 + #1399: same atomic guard as set-car! —
            // idx capture inside lock_guard, not before.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto idx = as_pair_idx(a[0]);
            if (idx < pairs.size()) {
                // Issue #4298: same in-range write gate as set-car!.
                if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                                   aura::compiler::security::kEffectMutate,
                                                   "set-cdr!")) {
                    return ev.make_typed_error("set-cdr!: cross-tenant pair slot write "
                                               "denied (#4298)",
                                               aura::diag::ErrorKind::EffectDenied);
                }
                const auto barrier = aura_gc_barrier_load();
                if ((barrier & kAuraGcBarrierSatb) != 0) {
                    ev.gc_satb_write_slow(pairs.load_cdr(PairSlotId::from_size(idx)));
                    ev.inc_gc_satb_push(a[1]);
                }
                (void)pairs.store_cdr(PairSlotId::from_size(idx), a[1]);
                if ((barrier & kAuraGcBarrierCard) != 0)
                    ev.gc_card_mark_pair(idx, a[1]);
                if (ev.pair_is_workspace_reachable(idx))
                    seal_on_return.arm(a[1]);
                if ((barrier & kAuraGcBarrierArena) != 0) {
                    if (auto* req_frame = aura::req_arena::current_frame()) {
                        if (ev.arena_owner_for_pair(idx) != req_frame->id)
                            seal_on_return.arm_promote(a[1]);
                    }
                }
            } else if (idx < g_pair_slots.size() && g_pair_slots[idx]) {
                // Issue #4057: same cross-tenant arm as set-car! — the
                // process-shared slot's owner stamp must equal the caller
                // principal under the production face (foreign or unstamped
                // (0) refused, slot unchanged, IsolationDeny via
                // check_workspace_isolation); Soft/Off writes unchanged.
                const std::uint64_t slot_tenant = (idx < g_pair_slot_tenants.size())
                                                      ? g_pair_slot_tenants[idx]
                                                      : std::uint64_t{0};
                const bool prod_pair_face =
                    ev.effect_sandbox_mode() != 0 &&
                    (ev.effect_sandbox_mode() == 2 || ::aura::core::sandbox::is_strict() ||
                     ::aura::core::provenance::multi_tenant_env_active());
                if (prod_pair_face && slot_tenant != ev.capability_tenant_id()) {
                    (void)ev.check_workspace_isolation(
                        /*target=*/ev.capability_tenant_id(), /*ref_tenant=*/slot_tenant,
                        aura::compiler::security::kEffectMutate, "set-cdr!");
                    return ev.make_typed_error("set-cdr!: cross-tenant pair slot write "
                                               "denied (#4057)",
                                               aura::diag::ErrorKind::EffectDenied);
                }
                const auto barrier = aura_gc_barrier_load();
                if ((barrier & kAuraGcBarrierSatb) != 0)
                    ev.gc_satb_write_slow(EvalValue{g_pair_slots[idx]->cdr});
                ev.inc_gc_satb_push(a[1]);
                g_pair_slots[idx]->cdr = a[1].val;
                if ((barrier & kAuraGcBarrierCard) != 0)
                    ev.gc_card_mark_jit_pair(a[1]);
                if (ev.pair_is_workspace_reachable(idx))
                    seal_on_return.arm(a[1]);
                if ((barrier & kAuraGcBarrierArena) != 0 &&
                    aura::req_arena::current_frame() != nullptr) {
                    seal_on_return.arm_promote(a[1]);
                }
            }
            return make_void();
        },
        mutate_general(2, "(pair any) -> void", "Set the cdr of a pair."));
}

// Issue #5790: a fiber-private frame hides the content index, so each
// fiber minted and then bulk-freed its own copy of text the others
// already had. spawnA (300 waves × 8 short fibers) spent that storm
// under the heap lock, about 2× the shared heap, and the extra time
// was not in the GC pauses. Suppress the frame around the mint so
// identical append text shares one slot. number->string
// keeps a fresh arena slot: it does not consult the index, and a shared
// slot would only move the free onto the collector. Cons cells stay
// private.
struct ShareFiberPrivateString {
    std::optional<aura::req_arena::GlobalAllocGuard> guard;
    ShareFiberPrivateString() noexcept {
        const auto* frame = aura::req_arena::active_stack().raw_top();
        if (frame != nullptr && frame->fiber_private)
            guard.emplace();
    }
};

void RegSplitParts::register_string_ops(PrimRegistrar add, Evaluator& ev, PairHeap& pairs,
                                        ::aura::compiler::LockedStringHeap& string_heap,
                                        std::vector<EvalValue>& error_values,
                                        std::atomic<std::uint64_t>* primitive_error_counter) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    register_prim(
        add, ev, "string?",
        [&pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty())
                return make_bool(false);
            return make_bool(is_string(a[0]));
        },
        pure_general(1, "(any) -> bool", "True if value is a string."));
    register_prim(
        add, ev, "string-append",
        [&ev, &pairs, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            // Issue #5790: see ShareFiberPrivateString.
            ShareFiberPrivateString share_intern;
            // Issue #6112: inside a fiber body with tenant stamps inactive,
            // concatenate from the stable lock-free slot views and route the
            // result through the worker/per-fiber string TLAB (no shared
            // alloc_storage_lock_ serialization across workers).
            if (ev.tenant_stamps_observable() == false && ev.current_fiber_mint_id() != 0 &&
                !aura::req_arena::global_alloc_suppressed()) {
                bool all_strings = true;
                std::size_t total = 0;
                for (const auto& v : a) {
                    if (!is_string(v)) {
                        all_strings = false;
                        break;
                    }
                    const auto idx = as_string_idx(v);
                    if (idx < string_heap.size())
                        total += string_heap.view_at(idx).size();
                }
                if (all_strings) {
                    std::string result;
                    result.reserve(total);
                    for (const auto& v : a) {
                        const auto idx = as_string_idx(v);
                        if (idx < string_heap.size())
                            result.append(string_heap.view_at(idx));
                    }
                    return make_string(
                        static_cast<std::uint64_t>(ev.push_string_heap(std::move(result))));
                }
            }
            // Issue #2651: overnight multi-agent long-context pads call
            // string-append heavily under fiber fanout. Unlocked push_back
            // races pmr::vector / monotonic_buffer_resource → SIGSEGV in
            // allocate/deallocate (H9). Hold alloc_storage_lock_ for the
            // entire read-intern-push critical section.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            std::string result;
            for (std::size_t i = 0; i < a.size(); ++i) {
                const auto& v = a[i];
                // Issue #4863: string-append concatenates STRINGS. It used to
                // coerce an int silently and drop a symbol / list argument,
                // so a bad call produced a truncated prompt or key with no
                // diagnostic at all. Raise a type error that names the op,
                // the argument index and the ACTUAL type.
                if (!is_string(v)) {
                    return make_primitive_error(
                        string_heap, error_values,
                        std::string("type mismatch — expected String, got ") +
                            aura::compiler::pure::value_type_name(v) +
                            " (in string-append, argument " + std::to_string(i + 1) + ")",
                        primitive_error_counter);
                }
                auto idx = as_string_idx(v);
                if (idx < string_heap.size()) {
                    // Issue #4505: no foreign bytes in the concatenated
                    // copy; same reader gate as string=?.
                    if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0,
                                                         "string-append")) {
                        return ev.make_typed_error(
                            "string-append: cross-tenant string slot read denied (#4505)",
                            aura::diag::ErrorKind::EffectDenied);
                    }
                    result += string_heap[idx];
                }
            }
            // Issue #2577: content intern — repeated append of the same pieces
            // (hot PrimCall loops) reuses one heap slot instead of O(N) growth.
            // Issue #5146: the old walk was the whole high-water mark, so N
            // distinct appends were quadratic. The heap index is a lookup.
            // The caller already holds alloc_storage_lock_, which is the
            // heap mutex.
            if (const auto hit = string_heap.find_content_locked(result);
                hit != ::aura::compiler::LockedStringHeap::npos) {
                // A content-intern hit may name a slot that was unreachable at
                // the last incremental snapshot and is still awaiting sweep.
                // Publishing it to a live value must refresh its mark/seen bit.
                ev.inc_gc_note_string_mint(hit);
                return make_string(hit);
            }
            // Issue #2916: soft strings quota only when a new slot is required.
            if (!ev.prim_heap_quota_allow(PrimHeapDim::Strings, string_heap.size() + 1)) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Strings)),
                    primitive_error_counter);
            }
            auto id = string_heap.mint(std::move(result));
            return make_string(id);
        },
        pure_general(::aura::scale::kMaskFF, "(...strings) -> string", "Concatenate strings."));
    register_prim(
        add, ev, "string-length",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty())
                return make_int(0);
            // Issue #5942: strict runtime mode turns the historical
            // silent 0 for a non-string into a blamed TypeError.
            if (!is_string(a[0]) && ev.strict_runtime_types()) {
                return ev.make_typed_error(std::string("string-length: expected String, got ") +
                                               aura::compiler::pure::value_type_name(a[0]) +
                                               " — blame: caller",
                                           aura::diag::ErrorKind::TypeError);
            }
            std::size_t len = 0;
            // Issue #4472: code points, not UTF-8 bytes. A non-string is 0
            // (an integer is not measured as its decimal spelling).
            if (is_string(a[0])) {
                auto idx = as_string_idx(a[0]);
                if (idx < string_heap.size()) {
                    // Issue #4505: the count is foreign structure; same
                    // reader gate as the other string readers.
                    if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0,
                                                         "string-length")) {
                        return ev.make_typed_error(
                            "string-length: cross-tenant string slot read denied (#4505)",
                            aura::diag::ErrorKind::EffectDenied);
                    }
                    // Issue #4548: cached index, not a recount per call.
                    const auto n = ev.string_heap_code_point_count(idx);
                    len = n == ::aura::compiler::LockedStringHeap::npos ? 0 : n;
                }
            }
            return make_int(static_cast<std::int64_t>(len));
        },
        pure_general(1, "(string) -> int",
                     "Number of Unicode code points. An ill-formed byte counts as one."));
    // Issue #5448: O(1) UTF-8 byte count. Content-Length is bytes, which
    // string-length deliberately does not report. The stored std::string
    // size is the byte count; no per-code-point walk.
    register_prim(
        add, ev, "string-byte-length",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty())
                return make_int(0);
            if (!is_string(a[0]) && ev.strict_runtime_types()) {
                return ev.make_typed_error(
                    std::string("string-byte-length: expected String, got ") +
                        aura::compiler::pure::value_type_name(a[0]) + " — blame: caller",
                    aura::diag::ErrorKind::TypeError);
            }
            std::size_t len = 0;
            if (is_string(a[0])) {
                auto idx = as_string_idx(a[0]);
                if (idx < string_heap.size()) {
                    if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0,
                                                         "string-byte-length")) {
                        return ev.make_typed_error(
                            "string-byte-length: cross-tenant string slot read denied (#4505)",
                            aura::diag::ErrorKind::EffectDenied);
                    }
                    const auto n = ev.string_heap_byte_length(idx);
                    len = n == ::aura::compiler::LockedStringHeap::npos ? 0 : n;
                }
            }
            return make_int(static_cast<std::int64_t>(len));
        },
        pure_general(1, "(string) -> int",
                     "Number of UTF-8 bytes. An ill-formed byte counts as one."));
    // Issue #4614: native string-hash. Hashing a key in Aura used to cost
    // ~50 us for 8 characters (a string->list fold). The hash table already
    // hashes string keys with FNV-1a 64 over the UTF-8 bytes
    // (eval_hash_key_hash). Equal strings always produce equal codes, the
    // value is stable across calls, and distinct strings differ with
    // overwhelming probability.
    //
    // Issue #5145: make_int aborts outside [-2^62, 2^62-1]. A raw FNV-1a
    // code is 64 bits, so about half of all strings SIGABRT (the high bits
    // 01 and 10). Codes that already fit stay bit-identical, which keeps
    // the #4614 "abc" pin. An out-of-range code flips bit 62: the positive
    // overflow quadrant lands on [0, 2^62-1] and the negative one lands on
    // [-2^62, -1], so the fold is injective across the codes that used to
    // abort. The hash table keeps the raw uint64 and does not fold.
    register_prim(
        add, ev, "string-hash",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty() || !is_string(a[0])) {
                return make_primitive_error(string_heap, error_values, "string-hash: not a string",
                                            ev.primitive_error_counter_ptr());
            }
            auto idx = as_string_idx(a[0]);
            // Issue #4505: the bytes are payload — the in-range stamp
            // compare runs before the slot is read.
            if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string-hash")) {
                return ev.make_typed_error(
                    "string-hash: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            // Issue #2651 / #2652: the heap read runs under the alloc lock
            // (the string heap shares it as its own mutex).
            std::scoped_lock lock(ev.alloc_storage_lock_);
            if (idx >= string_heap.size())
                return make_primitive_error(string_heap, error_values, "string-hash: corrupt slot",
                                            ev.primitive_error_counter_ptr());
            const std::string& s = string_heap[idx];
            const auto h = ::aura::compiler::hash::fnv1a_bytes(std::string_view(s));
            // Issue #5145: bit 62 is the fixnum overflow bit. Flip it only
            // when the raw code is outside [-2^62, 2^62-1], so make_int's
            // contract holds and an in-range code stays unchanged.
            constexpr std::int64_t kFixnumOverflowBit = std::int64_t{1} << 62;
            auto code = static_cast<std::int64_t>(h);
            if (!fits_fixnum(code))
                code ^= kFixnumOverflowBit;
            return make_int(code);
        },
        pure_general(1, "(string) -> int",
                     "Stable fixnum digest of the UTF-8 bytes (FNV-1a; may be negative). "
                     "A code outside the fixnum range flips bit 62."));
    // Issue #5339 follow-up: the 32-bit FNV-1 digest std/evo-core computes
    // in Aura (offset 2166136261, prime 16777619, per CODE POINT, modulo
    // 2^32). The Aura loop is ~2.3 us per code point, which dominated a
    // 16k-element candidate id; the native walk keeps the exact digest so
    // every stored candidate id is unchanged.
    register_prim(
        add, ev, "string-fnv1-32",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty() || !is_string(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "string-fnv1-32: not a string",
                                            ev.primitive_error_counter_ptr());
            auto idx = as_string_idx(a[0]);
            if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string-fnv1-32")) {
                return ev.make_typed_error(
                    "string-fnv1-32: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            std::scoped_lock lock(ev.alloc_storage_lock_);
            if (idx >= string_heap.size())
                return make_primitive_error(string_heap, error_values,
                                            "string-fnv1-32: corrupt slot",
                                            ev.primitive_error_counter_ptr());
            const std::string& s = string_heap[idx];
            std::uint32_t h = 2166136261u;
            std::size_t bi = 0;
            Utf8Unit u;
            while (utf8_unit_at(s, bi, u)) {
                h = (h + static_cast<std::uint32_t>(u.cp)) * 16777619u;
                bi += u.nbytes;
            }
            return make_int(static_cast<std::int64_t>(h));
        },
        pure_general(1, "(string) -> int",
                     "32-bit FNV-1 over the string's code points (std/evo-core ids)."));
    // Issue #5369: native ASCII case conversion. std/string used to run an
    // interpreted closure per character (map up (string->list s)); these two
    // prims apply the same mapping (a-z <-> A-Z, every other byte unchanged)
    // to the UTF-8 bytes in one pass. A multi-byte code point is >= 0x80 in
    // every byte, so the ASCII-only contract is byte-exact.
    register_prim(
        add, ev, "string-upcase",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty() || !is_string(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "string-upcase: not a string",
                                            ev.primitive_error_counter_ptr());
            auto idx = as_string_idx(a[0]);
            if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string-upcase")) {
                return ev.make_typed_error(
                    "string-upcase: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            std::string out;
            {
                std::scoped_lock lock(ev.alloc_storage_lock_);
                if (idx >= string_heap.size())
                    return make_primitive_error(string_heap, error_values,
                                                "string-upcase: corrupt slot",
                                                ev.primitive_error_counter_ptr());
                const std::string& s = string_heap[idx];
                out.reserve(s.size());
                for (unsigned char c : s) {
                    if (c >= 'a' && c <= 'z')
                        c = static_cast<unsigned char>(c - ::aura::scale::kBits32);
                    out.push_back(static_cast<char>(c));
                }
            }
            return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(out))));
        },
        pure_general(1, "(string) -> string", "ASCII upper case; other bytes unchanged."));
    register_prim(
        add, ev, "string-downcase",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty() || !is_string(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "string-downcase: not a string",
                                            ev.primitive_error_counter_ptr());
            auto idx = as_string_idx(a[0]);
            if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string-downcase")) {
                return ev.make_typed_error(
                    "string-downcase: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            std::string out;
            {
                std::scoped_lock lock(ev.alloc_storage_lock_);
                if (idx >= string_heap.size())
                    return make_primitive_error(string_heap, error_values,
                                                "string-downcase: corrupt slot",
                                                ev.primitive_error_counter_ptr());
                const std::string& s = string_heap[idx];
                out.reserve(s.size());
                for (unsigned char c : s) {
                    if (c >= 'A' && c <= 'Z')
                        c = static_cast<unsigned char>(c + ::aura::scale::kBits32);
                    out.push_back(static_cast<char>(c));
                }
            }
            return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(out))));
        },
        pure_general(1, "(string) -> string", "ASCII lower case; other bytes unchanged."));
    // Issue #5369: native word scan. The Aura body paid an interpreted loop
    // step and two comparisons per character; a word is a maximal run of
    // bytes in (32, 127). Byte-wise is code-point-exact: every byte of a
    // non-ASCII code point is >= 0x80, so it never splits an ASCII run.
    register_prim(
        add, ev, "string-split-words",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty() || !is_string(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "string-split-words: not a string",
                                            ev.primitive_error_counter_ptr());
            auto idx = as_string_idx(a[0]);
            if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0,
                                                 "string-split-words")) {
                return ev.make_typed_error(
                    "string-split-words: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            std::vector<std::string> words;
            {
                std::scoped_lock lock(ev.alloc_storage_lock_);
                if (idx >= string_heap.size())
                    return make_primitive_error(string_heap, error_values,
                                                "string-split-words: corrupt slot",
                                                ev.primitive_error_counter_ptr());
                const std::string& s = string_heap[idx];
                const auto word_byte = [](unsigned char c) {
                    return c > ::aura::scale::kBits32 && c < ::aura::scale::kOneTwentySeven;
                };
                std::size_t i = 0;
                const std::size_t n = s.size();
                while (i < n) {
                    while (i < n && !word_byte(static_cast<unsigned char>(s[i])))
                        ++i;
                    if (i >= n)
                        break;
                    const std::size_t start = i;
                    while (i < n && word_byte(static_cast<unsigned char>(s[i])))
                        ++i;
                    words.push_back(s.substr(start, i - start));
                }
            }
            if (words.empty())
                return make_void();
            std::scoped_lock lock(ev.alloc_storage_lock_);
            if (!ev.prim_heap_quota_allow(PrimHeapDim::Pairs, pairs.size() + words.size()))
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Pairs)),
                    ev.primitive_error_counter_ptr());
            if (!ev.prim_heap_quota_allow(PrimHeapDim::Strings, string_heap.size() + words.size()))
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Strings)),
                    ev.primitive_error_counter_ptr());
            EvalValue result = make_void();
            for (auto it = words.rbegin(); it != words.rend(); ++it) {
                auto sidx = string_heap.mint(std::move(*it));
                auto pid = pairs.size();
                pairs.push_back({make_string(sidx), result});
                ev.note_inrange_pair_mint(pid);
                result = make_pair(pid);
            }
            return result;
        },
        pure_general(1, "(string) -> list",
                     "Split into runs of printable ASCII (33..126); every other "
                     "code point separates."));
    register_prim(
        add, ev, "string-ref",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.size() < 2) {
                auto __i =
                    static_cast<std::uint64_t>(ev.push_string_heap("string-ref: too few args"));
                auto __e = primitives_detail::push_error_cause(error_values, make_string(__i));
                return make_error(__e);
            }
            // Issue #5166: as_int's hot contract aborts on a non-int index.
            // A float stays an error (same rule as vector-ref, #4456).
            if (!is_int(a[1])) {
                return make_primitive_error(string_heap, error_values,
                                            "string-ref: index must be an integer",
                                            ev.primitive_error_counter_ptr());
            }
            auto pos = static_cast<std::size_t>(as_int(a[1]));
            auto oob = [&]() {
                auto __i = static_cast<std::uint64_t>(
                    ev.push_string_heap("string-ref: index out of bounds"));
                auto __e = primitives_detail::push_error_cause(error_values, make_string(__i));
                return make_error(__e);
            };
            // Issue #4320 / #4472: one locked scan, not a copy of the heap
            // string. The result is the code point (a character fixnum).
            if (is_string(a[0])) {
                auto idx = as_string_idx(a[0]);
                // Issue #4505: the code point is payload; compare the intern
                // stamp before the locked scan. Same error shape as oob().
                if (!ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string-ref")) {
                    auto __i = static_cast<std::uint64_t>(ev.push_string_heap(
                        "string-ref: cross-tenant string slot read denied (#4505)"));
                    auto __e = primitives_detail::push_error_cause(error_values, make_string(__i));
                    return make_error(__e);
                }
                int cp = ev.string_heap_code_point_at(idx, pos);
                if (cp < 0)
                    return oob();
                return make_int(cp);
            }
            return oob();
        },
        pure_general(2, "(string int) -> int", "Code point at a character index."));
    register_prim(
        add, ev, "substring",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.size() < 3)
                return make_int(0);
            // Issue #2652: copy under lock then push via locked helper.
            // Issue #4548: only the slice is copied, located through the
            // heap's cached code-point index (one locked call).
            std::string s;
            if (is_string(a[0])) {
                // Issue #4505: the bytes are payload; compare the intern
                // stamp before the copy.
                if (!ev.inrange_string_tenant_allows(as_string_idx(a[0]), /*required_effects=*/0,
                                                     "substring")) {
                    return ev.make_typed_error(
                        "substring: cross-tenant string slot read denied (#4505)",
                        aura::diag::ErrorKind::EffectDenied);
                }
            } else
                return make_int(0);
            // Issue #4472: indexes are code points, so a slice never splits
            // a well-formed UTF-8 sequence. Past-the-end clamps; an OOB slot
            // reads as "" like copy_string_heap_at did.
            // Issue #5166: both indexes are checked before either as_int.
            if (!is_int(a[1])) {
                return make_primitive_error(string_heap, error_values,
                                            "substring: start index must be an integer",
                                            ev.primitive_error_counter_ptr());
            }
            if (!is_int(a[2])) {
                return make_primitive_error(string_heap, error_values,
                                            "substring: end index must be an integer",
                                            ev.primitive_error_counter_ptr());
            }
            auto start = static_cast<std::size_t>(as_int(a[1]));
            auto end = static_cast<std::size_t>(as_int(a[2]));
            if (!ev.string_heap_code_point_slice(as_string_idx(a[0]), start, end, s))
                s.clear();
            return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(s))));
        },
        pure_general(3, "(string int int) -> string",
                     "Substring from start to end, in code points."));
    register_prim(
        add, ev, "string=?",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2)
                return make_bool(false);
            // Issue #4505: a foreign operand must not answer byte equality —
            // the intern stamp compare runs before to_str reads the heap.
            auto tenant_allows = [&](const EvalValue& v) {
                if (!is_string(v))
                    return true;
                auto idx = as_string_idx(v);
                return idx >= string_heap.size() ||
                       ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string=?");
            };
            if (!tenant_allows(a[0]) || !tenant_allows(a[1])) {
                return ev.make_typed_error("string=?: cross-tenant string slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            auto to_str = [&string_heap](const EvalValue& v) -> std::string {
                if (is_string(v)) {
                    auto idx = as_string_idx(v);
                    return (idx < string_heap.size()) ? std::string(string_heap.view_at(idx)) : "";
                }
                if (is_int(v))
                    return std::to_string(as_int(v));
                return "";
            };
            return make_bool(to_str(a[0]) == to_str(a[1]));
        },
        pure_general(2, "(string string) -> bool", "String equality."));
    register_prim(
        add, ev, "string<?",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.size() < 2)
                return make_bool(false);
            // Issue #4530: lexicographic compares answer byte facts — same
            // reader gate as string=? (#4505), one IsolationDeny per call.
            auto tenant_allows = [&](const EvalValue& v) {
                if (!is_string(v))
                    return true;
                auto idx = as_string_idx(v);
                return idx >= string_heap.size() ||
                       ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string<?");
            };
            if (!tenant_allows(a[0]) || !tenant_allows(a[1]))
                return ev.make_typed_error("string<?: cross-tenant string slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            auto to_str = [&string_heap](const EvalValue& v) -> std::string {
                if (is_string(v)) {
                    auto idx = as_string_idx(v);
                    return (idx < string_heap.size()) ? std::string(string_heap.view_at(idx)) : "";
                }
                if (is_int(v))
                    return std::to_string(as_int(v));
                return "";
            };
            return make_bool(to_str(a[0]) < to_str(a[1]));
        },
        pure_general(2, "(string string) -> bool", "Lexicographic string less-than."));
}

void RegSplitParts::register_string_number_ops(
    PrimRegistrar add, Evaluator& ev, PairHeap& pairs,
    ::aura::compiler::LockedStringHeap& string_heap, std::vector<EvalValue>& error_values,
    std::atomic<std::uint64_t>* primitive_error_counter) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    // Issue #4175: complete the R7RS string comparison suite — string>?,
    // string>=?, string<=? mirror the string<? registration shape (same
    // string domain, lexicographic compare, 2-arg minimum). Left unbound,
    // aura-build kernel modules using string>? tie-breaks failed with
    // "unbound variable: string>?" (aura/orch.aura select-best).
    register_prim(
        add, ev, "string>?",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.size() < 2)
                return make_bool(false);
            // Issue #4530: same reader gate as string<? (#4505).
            auto tenant_allows = [&](const EvalValue& v) {
                if (!is_string(v))
                    return true;
                auto idx = as_string_idx(v);
                return idx >= string_heap.size() ||
                       ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string>?");
            };
            if (!tenant_allows(a[0]) || !tenant_allows(a[1]))
                return ev.make_typed_error("string>?: cross-tenant string slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            auto to_str = [&string_heap](const EvalValue& v) -> std::string {
                if (is_string(v)) {
                    auto idx = as_string_idx(v);
                    return (idx < string_heap.size()) ? std::string(string_heap.view_at(idx)) : "";
                }
                if (is_int(v))
                    return std::to_string(as_int(v));
                return "";
            };
            return make_bool(to_str(a[0]) > to_str(a[1]));
        },
        pure_general(2, "(string string) -> bool", "Lexicographic string greater-than."));
    register_prim(
        add, ev, "string>=?",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.size() < 2)
                return make_bool(false);
            // Issue #4530: same reader gate as string<? (#4505).
            auto tenant_allows = [&](const EvalValue& v) {
                if (!is_string(v))
                    return true;
                auto idx = as_string_idx(v);
                return idx >= string_heap.size() ||
                       ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string>=?");
            };
            if (!tenant_allows(a[0]) || !tenant_allows(a[1]))
                return ev.make_typed_error(
                    "string>=?: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            auto to_str = [&string_heap](const EvalValue& v) -> std::string {
                if (is_string(v)) {
                    auto idx = as_string_idx(v);
                    return (idx < string_heap.size()) ? std::string(string_heap.view_at(idx)) : "";
                }
                if (is_int(v))
                    return std::to_string(as_int(v));
                return "";
            };
            return make_bool(to_str(a[0]) >= to_str(a[1]));
        },
        pure_general(2, "(string string) -> bool", "Lexicographic string greater-or-equal."));
    register_prim(
        add, ev, "string<=?",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.size() < 2)
                return make_bool(false);
            // Issue #4530: same reader gate as string<? (#4505).
            auto tenant_allows = [&](const EvalValue& v) {
                if (!is_string(v))
                    return true;
                auto idx = as_string_idx(v);
                return idx >= string_heap.size() ||
                       ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string<=?");
            };
            if (!tenant_allows(a[0]) || !tenant_allows(a[1]))
                return ev.make_typed_error(
                    "string<=?: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            auto to_str = [&string_heap](const EvalValue& v) -> std::string {
                if (is_string(v)) {
                    auto idx = as_string_idx(v);
                    return (idx < string_heap.size()) ? std::string(string_heap.view_at(idx)) : "";
                }
                if (is_int(v))
                    return std::to_string(as_int(v));
                return "";
            };
            return make_bool(to_str(a[0]) <= to_str(a[1]));
        },
        pure_general(2, "(string string) -> bool", "Lexicographic string less-or-equal."));
    // Both registrations share parse_string_number. The later one wins
    // name lookup; keeping the same body means the earlier slot agrees.
    register_prim(
        add, ev, "string->number",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) {
            return parse_string_number(ev, string_heap, error_values, a);
        },
        pure_general(2, "(string int) -> any",
                     "Parse a string as a number. Optional radix 2..36."));

    register_prim(
        add, ev, "string-index",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.size() < 2)
                return make_int(-1);
            // Issue #4530: gate before haystack/needle bytes are copied.
            auto tenant_allows = [&](const EvalValue& v) {
                if (!is_string(v))
                    return true;
                auto idx = as_string_idx(v);
                return idx >= string_heap.size() ||
                       ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "string-index");
            };
            if (!tenant_allows(a[0]) || !tenant_allows(a[1]))
                return ev.make_typed_error(
                    "string-index: cross-tenant string slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            // Issue #4472: start and the result are code-point indexes,
            // the same unit substring uses.
            auto start_cp =
                (a.size() > 2 && is_int(a[2])) ? static_cast<std::size_t>(as_int(a[2])) : 0;
            if (!is_string(a[0]))
                return make_int(-1);
            if (!is_string(a[1]))
                return make_int(-1);
            // Issue #5341: the lookup reads both slots under the heap lock
            // (no whole-string copies) and converts both offsets through
            // the cached code-point index.
            const auto cp =
                ev.string_heap_find_from(as_string_idx(a[0]), as_string_idx(a[1]), start_cp);
            if (cp == LockedStringHeap::npos)
                return make_int(-1);
            return make_int(static_cast<std::int64_t>(cp));
        },
        pure_general(3, "(string string int) -> int", "Code-point index of substring or -1."));

    register_prim(
        add, ev, "number->string",
        [&ev, &pairs, &string_heap, &error_values](std::span<const EvalValue> a) {
            if (a.empty())
                return make_int(0);
            int radix = 10;
            if (a.size() > 1) {
                if (!is_int(a[1]))
                    return radix_out_of_range(ev, error_values, "number->string");
                const auto r = as_int(a[1]);
                if (r < 2 || r > ::aura::scale::kThirtySix)
                    return radix_out_of_range(ev, error_values, "number->string");
                radix = static_cast<int>(r);
            }
            std::string s;
            // Issue #4468: display, write, and number->string share one spelling.
            // std::to_string keeps 6 digits after the point, so 1e-9 became "0".
            // Radix 10 keeps that spelling. Another radix formats integers only.
            if (is_float(a[0])) {
                if (radix != 10)
                    return radix_out_of_range(ev, error_values, "number->string");
                s = aura::compiler::format_float_shortest(as_float(a[0]));
            } else if (is_int(a[0]))
                s = format_int_radix(as_int(a[0]), radix);
            else
                s = "0";
            // Issue #2652: locked push.
            return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(s))));
        },
        pure_general(2, "(number int) -> string",
                     "Render a number as a string. Optional radix 2..36."));
    register_prim(
        add, ev, "string->number",
        [&ev, &string_heap, &error_values](std::span<const EvalValue> a) {
            return parse_string_number(ev, string_heap, error_values, a);
        },
        pure_general(2, "(string int) -> any",
                     "Parse a string as a number. Optional radix 2..36."));
}

void register_pair_and_string_primitives(PrimRegistrar add, Evaluator& ev, PairHeap& pairs,
                                         ::aura::compiler::LockedStringHeap& string_heap,
                                         std::vector<EvalValue>& error_values,
                                         std::atomic<std::uint64_t>* primitive_error_counter) {
    RegSplitParts::register_string_basics(add, ev, pairs, string_heap, error_values,
                                          primitive_error_counter);
    RegSplitParts::register_pair_constructor(add, ev, pairs, string_heap, error_values,
                                             primitive_error_counter);
    RegSplitParts::register_pair_shorthands_first(add, ev, pairs, string_heap, error_values,
                                                  primitive_error_counter);
    RegSplitParts::register_pair_shorthands_rest(add, ev, pairs, string_heap, error_values,
                                                 primitive_error_counter);
    RegSplitParts::register_mutable_pair_ops(add, ev, pairs, string_heap, error_values,
                                             primitive_error_counter);
    RegSplitParts::register_string_ops(add, ev, pairs, string_heap, error_values,
                                       primitive_error_counter);
    RegSplitParts::register_string_number_ops(add, ev, pairs, string_heap, error_values,
                                              primitive_error_counter);
}

} // namespace aura::compiler::primitives_detail
