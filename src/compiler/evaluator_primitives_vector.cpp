// evaluator_primitives_vector.cpp — P0 step 5: vector/hash primitives
// Issue #2996: migrate onto register_prim + PrimSpec (core TU).
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.
module;
#include "core/scale_constants.hh"
#include "compiler/locked_string_heap.hh" // Issue #4543
#include "runtime_shared.h"
#include "prim_heap_quota.hh"         // Issue #2916
#include "hash_meta.h"                // FNV constants (#901)
#include "prim_registrar_scaffold.hh" // Issue #2996
#include "security_side_effect.hh"    // Issue #4298: kEffectMutate on the in-range consult
#include "lib/rt/hot_prims_core.h"    // Issue #5723: Aho-Corasick & f32/f64 batch top-k
#include "core/request_arena.hh"      // Issue #6182: global COW clone publication
#include "core/simd_kernels.hh"       // Issue #6176: SIMD vector fill/copy kernels
#include <cstring>                    // Issue #4614: hash-copy slot-for-slot table copy
module aura.compiler.evaluator;
import std;
import aura.compiler.value;
namespace aura::compiler::primitives_detail {
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_imm_hash_idx;
using types::as_imm_vector_idx;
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
using types::is_imm_hash;
using types::is_imm_vector;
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
using types::make_imm_hash;
using types::make_imm_vector;
using types::make_int;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
namespace {
    // Issue #2654: language hash key hash (FNV for strings, mix for ints).
    // Keep in sync with hash / hash-set! / grow rehash placement.
    // Issue #4612: "no slot" sentinel for the probe result.
    constexpr std::size_t kNoHashSlot = static_cast<std::size_t>(-1);
    // Issue #4855: name the key a hash lookup missed. A string key is
    // quoted so the message reads like the source that asked for it; an
    // integer key is printed as the number.
    [[nodiscard]] std::string hash_ref_key_text(const EvalValue& key,
                                                const ::aura::compiler::LockedStringHeap& heap) {
        if (is_string(key)) {
            const auto idx = as_string_idx(key);
            if (idx < heap.size())
                return "\"" + std::string(heap.view_at(idx)) + "\"";
        }
        if (is_int(key))
            return std::to_string(as_int(key));
        return {};
    }
    [[nodiscard]] std::uint64_t eval_hash_key_hash(const EvalValue& k,
                                                   ::aura::compiler::StringPoolView sh) noexcept {
        if (is_int(k))
            return static_cast<std::uint64_t>(as_int(k)) * 0x9e3779b97f4a7c15ull;
        if (is_string(k)) {
            auto i = as_string_idx(k);
            if (i < sh.size()) {
                // Issue #4612: the SAME FNV-1a the native string-hash
                // primitive starts from (#4614) -- hash_meta.h fnv1a_bytes.
                // The table keeps this raw uint64. string-hash folds a code
                // that does not fit a fixnum (#5145).
                return ::aura::compiler::hash::fnv1a_bytes(std::string_view(sh[i]));
            }
        }
        return 0x9e3779b97f4a7c15ull;
    }
    [[nodiscard]] std::uint8_t eval_hash_fingerprint(std::uint64_t h) noexcept {
        const auto fp = ::aura::compiler::hash::fingerprint(h);
        return fp;
    }
    // Issue #2654 / #2481 sibling: grow FlatHashTable at 0.7 load or when full.
    // Interpreter path stores EvalValue bits + fingerprint meta — cannot use
    // FlatHashTable::rebuild (JIT HASH_OCCUPIED + splitmix64). Replaces *htp.
    //
    // destroy_old: free the previous block. Only safe when the table is not
    // yet reachable via g_hash_tables / JIT bridges (those use workspace
    // locks, not hash_tables_mutex_). Published tables: leave old block
    // orphaned so concurrent readers cannot UAF after pointer swap.
    [[nodiscard]] bool flat_hash_rehash_eval(FlatHashTable*& htp, std::uint64_t new_cap,
                                             ::aura::compiler::StringPoolView sh,
                                             bool destroy_old) {
        auto* ht = htp;
        if (!ht)
            return false;
        auto old_cap = ht->capacity;
        if (new_cap < 8)
            new_cap = 8;
        auto* new_ht = FlatHashTable::create(new_cap);
        if (!new_ht)
            return false;
        auto old_meta = ht->metadata();
        auto old_keys = ht->keys();
        auto old_vals = ht->values();
        auto new_meta = new_ht->metadata();
        auto new_keys = new_ht->keys();
        auto new_vals = new_ht->values();
        for (std::uint64_t i = 0; i < old_cap; ++i) {
            if (old_meta[i] == ::aura::scale::kMaskFF)
                continue;
            // Issue #4612: a deleted slot (tombstone) must NOT be
            // resurrected by the rehash -- the key is gone.
            if (old_meta[i] == ::aura::compiler::hash::kTombstoneSlot)
                continue;
            EvalValue kv{old_keys[i]};
            auto kh = eval_hash_key_hash(kv, sh);
            auto fp = old_meta[i];
            bool placed = false;
            for (std::uint64_t at = 0; at < new_cap; ++at) {
                auto idx = ((kh >> 1) + at) & (new_cap - 1);
                if (new_meta[idx] == ::aura::scale::kMaskFF) {
                    new_meta[idx] = fp;
                    new_keys[idx] = old_keys[i];
                    new_vals[idx] = old_vals[i];
                    new_ht->size++;
                    placed = true;
                    break;
                }
            }
            if (!placed) {
                FlatHashTable::destroy(new_ht);
                return false;
            }
        }
        if (destroy_old)
            FlatHashTable::destroy(ht);
        else
            aura_retire_hash_table(ht); // Issue #5519: free at a safepoint
        htp = new_ht;
        return true;
    }
    // Insert key/val into ht (must not already contain key). Grows as needed.
    // destroy_old_on_grow: see flat_hash_grow_eval (false for published tables).
    [[nodiscard]] bool flat_hash_insert_eval(FlatHashTable*& htp, const EvalValue& key,
                                             const EvalValue& val,
                                             ::aura::compiler::StringPoolView sh,
                                             bool destroy_old_on_grow) {
        if (!htp)
            return false;
        auto kh = eval_hash_key_hash(key, sh);
        auto fp = eval_hash_fingerprint(kh);
        auto try_insert = [&]() -> bool {
            auto meta = htp->metadata();
            auto keys = htp->keys();
            auto vals = htp->values();
            auto cap = htp->capacity;
            // Issue #4612: reuse the first deleted slot of the chain
            // (the JIT runtime does the same) so a remove/insert cycle
            // does not grow the probe chain without bound.
            std::size_t first_tombstone = cap;
            for (std::uint64_t at = 0; at < cap; ++at) {
                auto idx = ((kh >> 1) + at) & (cap - 1);
                if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                    const bool reused_tombstone = (first_tombstone < cap);
                    auto use = reused_tombstone ? first_tombstone : static_cast<std::size_t>(idx);
                    meta[use] = fp;
                    keys[use] = key.val;
                    vals[use] = val.val;
                    htp->size++;
                    if (reused_tombstone && htp->tombstones() > 0)
                        htp->tombstones()--;
                    return true;
                }
                if (meta[idx] == ::aura::compiler::hash::kTombstoneSlot && first_tombstone >= cap)
                    first_tombstone = static_cast<std::size_t>(idx);
            }
            return false;
        };
        // Issue #6126: account for tombstones in the 0.7 load threshold.
        // When live size alone is below 0.7, rehash at the same capacity to
        // reclaim tombstones without doubling memory; otherwise grow 2x.
        const auto used = htp->size + htp->tombstones();
        if (used * 10 > htp->capacity * 7) {
            const auto new_cap =
                (htp->size * 10 > htp->capacity * 7) ? (htp->capacity * 2) : htp->capacity;
            if (!flat_hash_rehash_eval(htp, new_cap, sh, destroy_old_on_grow))
                return false;
        }
        if (try_insert())
            return true;
        // Full table (collisions): force grow + retry once.
        if (!flat_hash_rehash_eval(htp, htp->capacity * 2, sh, destroy_old_on_grow))
            return false;
        return try_insert();
    }
    // Issue #4489: key equality for every hash probe (ref / has-key? / set!
    // / remove!). Ints and strings as before; floats by eqv? (same double
    // bits, so 1.5 finds 1.5 while 0.0 and -0.0 stay distinct); pairs and
    // vectors structurally (Racket make-hash is equal?-based). Anything
    // else keeps identity. Probes are linear scans, so the bucket hash
    // only affects placement and can stay coarse for these key kinds.
    // Issue #4505: the equality walk is a byte/element oracle. When
    // tenant_ev is wired (every interpreter hash prim passes the executing
    // evaluator + its own prim name), the in-range stamp compare runs
    // before a pair car/cdr, vector element, or string byte is read; a
    // foreign mismatch reads as inequality. Soft/Off the helpers return
    // true before any stamp load. IsolationDeny rides the helper (op =
    // the probing prim).
    // Issue #4855: denied_out reports that the comparison was refused by
    // the cross-tenant isolation gate (#4505). A denied probe is NOT a
    // "missing key" in the diagnostic sense: the caller must read it as
    // absent (void), never raise a "key not found" error on it.
    [[nodiscard]] bool
    eval_hash_keys_eq(const EvalValue& a, const EvalValue& b, ::aura::compiler::StringPoolView sh,
                      const PairHeap* pairs = nullptr, const std::vector<EvalVector>* vh = nullptr,
                      int depth = 0, Evaluator* tenant_ev = nullptr,
                      std::string_view tenant_op = {}, bool* denied_out = nullptr) noexcept {
        if (a.val == b.val)
            return true;
        if (is_int(a) && is_int(b))
            return as_int(a) == as_int(b);
        if (is_string(a) && is_string(b)) {
            auto ai = as_string_idx(a), bi = as_string_idx(b);
            if (tenant_ev &&
                (!tenant_ev->inrange_string_tenant_allows(ai, /*required_effects=*/0, tenant_op) ||
                 !tenant_ev->inrange_string_tenant_allows(bi, /*required_effects=*/0, tenant_op))) {
                if (denied_out)
                    *denied_out = true;
                return false;
            }
            return (ai < sh.size() && bi < sh.size()) && sh[ai] == sh[bi];
        }
        if (is_float(a) && is_float(b))
            return std::bit_cast<std::uint64_t>(as_float(a)) ==
                   std::bit_cast<std::uint64_t>(as_float(b));
        if (depth > ::aura::scale::kBits64)
            return false;
        if (pairs && is_pair(a) && is_pair(b)) {
            // Issue #4780: walk the cdr spine iteratively at a constant
            // depth so a list key longer than 64 elements can still match
            // an equal key (the recursive cdr hit the depth cap -> false).
            EvalValue ca = a, cb = b;
            std::size_t steps = 0;
            const std::size_t spine_cap = pairs->size() + 1;
            while (is_pair(ca) && is_pair(cb)) {
                if (ca.val == cb.val)
                    return true;
                auto ai = as_pair_idx(ca), bi = as_pair_idx(cb);
                if (ai >= pairs->size() || bi >= pairs->size())
                    return false;
                if (tenant_ev &&
                    (!tenant_ev->inrange_slot_tenant_allows(ai, /*vector_heap=*/false,
                                                            /*required_effects=*/0, tenant_op) ||
                     !tenant_ev->inrange_slot_tenant_allows(bi, /*vector_heap=*/false,
                                                            /*required_effects=*/0, tenant_op))) {
                    if (denied_out)
                        *denied_out = true;
                    return false;
                }
                if (++steps > spine_cap) // cyclic spine
                    return false;
                if (!eval_hash_keys_eq((*pairs)[ai].car, (*pairs)[bi].car, sh, pairs, vh, depth + 1,
                                       tenant_ev, tenant_op, denied_out))
                    return false;
                ca = (*pairs)[ai].cdr;
                cb = (*pairs)[bi].cdr;
            }
            return eval_hash_keys_eq(ca, cb, sh, pairs, vh, depth + 1, tenant_ev, tenant_op,
                                     denied_out);
        }
        if (vh && is_vector(a) && is_vector(b)) {
            auto ai = as_vector_idx(a), bi = as_vector_idx(b);
            if (ai >= vh->size() || bi >= vh->size())
                return false;
            if (tenant_ev &&
                (!tenant_ev->inrange_slot_tenant_allows(ai, /*vector_heap=*/true,
                                                        /*required_effects=*/0, tenant_op) ||
                 !tenant_ev->inrange_slot_tenant_allows(bi, /*vector_heap=*/true,
                                                        /*required_effects=*/0, tenant_op))) {
                if (denied_out)
                    *denied_out = true;
                return false;
            }
            const auto& va = (*vh)[ai];
            const auto& vb = (*vh)[bi];
            if (va.size() != vb.size())
                return false;
            for (std::size_t i = 0; i < va.size(); ++i)
                if (!eval_hash_keys_eq(va[i], vb[i], sh, pairs, vh, depth + 1, tenant_ev, tenant_op,
                                       denied_out))
                    return false;
            return true;
        }
        return false;
    }
    // Issue #4612: the open-addressed probe. A key whose hash is kh
    // lives at ((kh >> 1) + at) & (cap - 1) -- the first free slot at
    // or after its home slot (linear probing) -- so a lookup walks THAT
    // chain instead of every slot of the table. The miss used to cost
    // O(capacity): hash-ref / hash-has-key? / hash-set! / hash-remove!
    // each scanned the whole table and compared every key.
    //
    // The chain ends at the first empty slot. A deleted slot
    // (kTombstoneSlot) is skipped, NOT treated as the end of the chain:
    // a removal used to punch a hole (0xFF) into the middle of a chain
    // and the key that had been displaced past the hole became
    // unreachable. hash-remove! now writes a tombstone instead.
    //
    // The key comparison is still eval_hash_keys_eq, so the equal?
    // semantics for list / vector keys (#4489) and the in-range tenant
    // stamp compare (#4505) are unchanged.
    //
    // Returns the slot index of the match, or kNoHashSlot for a miss.
    [[nodiscard]] std::size_t
    eval_hash_probe(const FlatHashTable* ht, std::uint64_t kh, const EvalValue& key,
                    ::aura::compiler::StringPoolView sh, const PairHeap* pairs,
                    const std::vector<EvalVector>* vh, Evaluator* tenant_ev,
                    std::string_view tenant_op, bool* denied_out = nullptr) noexcept {
        const auto* meta = ht->metadata();
        const auto* keys = ht->keys();
        const auto cap = ht->capacity;
        for (std::uint64_t at = 0; at < cap; ++at) {
            const auto idx = ((kh >> 1) + at) & (cap - 1);
            const auto m = meta[idx];
            if (m == ::aura::compiler::hash::kEmptySlot)
                return kNoHashSlot; // empty slot: the chain ends here
            if (m == ::aura::compiler::hash::kTombstoneSlot)
                continue; // deleted slot: keep probing
            if (eval_hash_keys_eq(EvalValue{keys[idx]}, key, sh, pairs, vh, 0, tenant_ev, tenant_op,
                                  denied_out))
                return static_cast<std::size_t>(idx);
        }
        return kNoHashSlot;
    }
    // ── Issue #4638: native persistent map (32-way bitmap HAMT) ─────
    // Nodes live in an append-only arena and are NEVER mutated: a write
    // builds a new path and shares every untouched subtree, so a version
    // is just a root index and forking a checkpoint is O(1).
    struct ImmNode {
        enum Kind : std::uint8_t { Leaf = 0, Branch = 1, Collision = 2 };
        std::uint8_t kind = Leaf;
        std::uint32_t bitmap = 0;
        std::uint32_t count = 0;
        std::uint64_t hash = 0;
        EvalValue key{};
        EvalValue value{};
        std::vector<std::uint32_t> children;
    };
    struct ImmMapHead {
        std::uint32_t root = 0;
        std::uint32_t count = 0;
        std::uint64_t stamp = 0;
    };
    struct ImmHashArena {
        std::mutex mtx;
        std::vector<ImmNode> nodes;
        std::vector<ImmMapHead> maps;
        // Issue #5741: bytes handed to malloc by this arena (node header
        // + children capacity + map heads). The persistent structures
        // live outside the tracing heap, so #5741's allocation
        // comparison accounts for them here.
        std::uint64_t bytes = 0;
        ImmHashArena() {
            nodes.push_back(ImmNode{}); // 0 = null
            maps.push_back(ImmMapHead{});
        }
        [[nodiscard]] std::uint32_t new_map(std::uint64_t stamp) {
            bytes += sizeof(ImmMapHead);
            maps.push_back(ImmMapHead{0, 0, stamp});
            return static_cast<std::uint32_t>(maps.size() - 1);
        }
        void note_map() { bytes += sizeof(ImmMapHead); }
        [[nodiscard]] std::uint32_t add_node(const ImmNode& n) {
            bytes += sizeof(ImmNode) + n.children.capacity() * sizeof(std::uint32_t);
            nodes.push_back(n);
            return static_cast<std::uint32_t>(nodes.size() - 1);
        }
        [[nodiscard]] std::uint32_t leaf(std::uint64_t h, const EvalValue& k, const EvalValue& v) {
            ImmNode n;
            n.kind = ImmNode::Leaf;
            n.hash = h;
            n.count = 1;
            n.key = k;
            n.value = v;
            return add_node(n);
        }
        [[nodiscard]] std::uint32_t branch(std::uint32_t bitmap, std::vector<std::uint32_t> kids,
                                           std::uint32_t count) {
            ImmNode n;
            n.kind = ImmNode::Branch;
            n.bitmap = bitmap;
            n.count = count;
            n.children = std::move(kids);
            return add_node(n);
        }
        [[nodiscard]] std::uint32_t collision(std::uint64_t h, std::vector<std::uint32_t> kids,
                                              std::uint32_t count) {
            ImmNode n;
            n.kind = ImmNode::Collision;
            n.hash = h;
            n.count = count;
            n.children = std::move(kids);
            return add_node(n);
        }
    };
    inline ImmHashArena& imm_arena() {
        static ImmHashArena arena;
        return arena;
    }
    [[nodiscard]] inline bool imm_key_eq(const EvalValue& a, const EvalValue& b,
                                         ::aura::compiler::StringPoolView sh) {
        if (a.val == b.val)
            return true;
        if (is_string(a) && is_string(b)) {
            const auto ia = as_string_idx(a);
            const auto ib = as_string_idx(b);
            if (ia < sh.size() && ib < sh.size())
                return sh[ia] == sh[ib];
        }
        return false;
    }
    constexpr int kImmBits = 5;
    constexpr std::uint64_t kImmMask = 31;
    [[nodiscard]] std::uint32_t imm_merge(ImmHashArena& ar, std::uint64_t ha, std::uint32_t a,
                                          std::uint64_t hb, std::uint32_t b, int shift) {
        const auto ia = static_cast<unsigned>((ha >> shift) & kImmMask);
        const auto ib = static_cast<unsigned>((hb >> shift) & kImmMask);
        if (ia == ib) {
            if (shift + kImmBits >= ::aura::scale::kBits64)
                return ar.collision(ha, {a, b}, 2);
            const auto child = imm_merge(ar, ha, a, hb, b, shift + kImmBits);
            return ar.branch(static_cast<std::uint32_t>(1u << ia), {child}, 2);
        }
        const auto bit = static_cast<std::uint32_t>((1u << ia) | (1u << ib));
        std::vector<std::uint32_t> kids;
        kids.reserve(2);
        if (ia < ib) {
            kids.push_back(a);
            kids.push_back(b);
        } else {
            kids.push_back(b);
            kids.push_back(a);
        }
        return ar.branch(bit, std::move(kids), 2);
    }
    [[nodiscard]] std::uint32_t imm_insert(ImmHashArena& ar, std::uint32_t node, std::uint64_t h,
                                           int shift, const EvalValue& k, const EvalValue& v,
                                           bool& added, ::aura::compiler::StringPoolView sh) {
        if (node == 0) {
            added = true;
            return ar.leaf(h, k, v);
        }
        const ImmNode n = ar.nodes[node]; // by value: the arena may reallocate
        if (n.kind == ImmNode::Leaf) {
            if (n.hash == h && imm_key_eq(n.key, k, sh)) {
                added = false;
                return ar.leaf(h, k, v);
            }
            added = true;
            const auto fresh = ar.leaf(h, k, v);
            if (n.hash == h)
                return ar.collision(h, {node, fresh}, 2);
            return imm_merge(ar, n.hash, node, h, fresh, shift);
        }
        if (n.kind == ImmNode::Collision) {
            std::vector<std::uint32_t> kids = n.children;
            for (std::size_t i = 0; i < kids.size(); ++i) {
                const ImmNode c = ar.nodes[kids[i]];
                if (imm_key_eq(c.key, k, sh)) {
                    added = false;
                    kids[i] = ar.leaf(h, k, v);
                    return ar.collision(h, std::move(kids), n.count);
                }
            }
            added = true;
            kids.push_back(ar.leaf(h, k, v));
            return ar.collision(h, std::move(kids), n.count + 1);
        }
        const auto idx = static_cast<unsigned>((h >> shift) & kImmMask);
        const auto bit = static_cast<std::uint32_t>(1u << idx);
        const auto slot =
            static_cast<std::size_t>(std::popcount(static_cast<unsigned>(n.bitmap & (bit - 1))));
        std::vector<std::uint32_t> kids = n.children;
        if ((n.bitmap & bit) == 0) {
            kids.insert(kids.begin() + static_cast<std::ptrdiff_t>(slot), ar.leaf(h, k, v));
            added = true;
            return ar.branch(static_cast<std::uint32_t>(n.bitmap | bit), std::move(kids),
                             n.count + 1);
        }
        bool sub_added = false;
        kids[slot] = imm_insert(ar, kids[slot], h, shift + kImmBits, k, v, sub_added, sh);
        added = sub_added;
        return ar.branch(n.bitmap, std::move(kids), sub_added ? n.count + 1 : n.count);
    }
    [[nodiscard]] std::uint32_t imm_erase(ImmHashArena& ar, std::uint32_t node, std::uint64_t h,
                                          int shift, const EvalValue& k, bool& removed,
                                          ::aura::compiler::StringPoolView sh) {
        if (node == 0)
            return 0;
        const ImmNode n = ar.nodes[node];
        if (n.kind == ImmNode::Leaf) {
            if (n.hash == h && imm_key_eq(n.key, k, sh)) {
                removed = true;
                return 0;
            }
            return node;
        }
        if (n.kind == ImmNode::Collision) {
            std::vector<std::uint32_t> kids;
            for (auto cid : n.children) {
                const ImmNode c = ar.nodes[cid];
                if (!removed && c.hash == h && imm_key_eq(c.key, k, sh)) {
                    removed = true;
                    continue;
                }
                kids.push_back(cid);
            }
            if (!removed)
                return node;
            if (kids.empty())
                return 0;
            if (kids.size() == 1)
                return kids[0];
            // Issue #4936: size first; argument evaluation order is unspecified
            // and `kids` is moved into the by-value parameter.
            const auto kid_count = static_cast<std::uint32_t>(kids.size());
            return ar.collision(h, std::move(kids), kid_count);
        }
        const auto idx = static_cast<unsigned>((h >> shift) & kImmMask);
        const auto bit = static_cast<std::uint32_t>(1u << idx);
        if ((n.bitmap & bit) == 0)
            return node;
        const auto slot =
            static_cast<std::size_t>(std::popcount(static_cast<unsigned>(n.bitmap & (bit - 1))));
        std::vector<std::uint32_t> kids = n.children;
        bool sub_removed = false;
        const auto child = imm_erase(ar, kids[slot], h, shift + kImmBits, k, sub_removed, sh);
        if (!sub_removed)
            return node;
        removed = true;
        if (child == 0) {
            kids.erase(kids.begin() + static_cast<std::ptrdiff_t>(slot));
            if (kids.empty())
                return 0;
            if (kids.size() == 1)
                return kids[0];
            return ar.branch(static_cast<std::uint32_t>(n.bitmap & ~bit), std::move(kids),
                             n.count - 1);
        }
        kids[slot] = child;
        return ar.branch(n.bitmap, std::move(kids), n.count - 1);
    }
    [[nodiscard]] bool imm_lookup(ImmHashArena& ar, std::uint32_t node, std::uint64_t h,
                                  const EvalValue& k, ::aura::compiler::StringPoolView sh,
                                  EvalValue& out) {
        int shift = 0;
        while (node != 0) {
            const ImmNode n = ar.nodes[node];
            if (n.kind == ImmNode::Leaf) {
                if (n.hash == h && imm_key_eq(n.key, k, sh)) {
                    out = n.value;
                    return true;
                }
                return false;
            }
            if (n.kind == ImmNode::Collision) {
                for (auto cid : n.children) {
                    const ImmNode c = ar.nodes[cid];
                    if (c.hash == h && imm_key_eq(c.key, k, sh)) {
                        out = c.value;
                        return true;
                    }
                }
                return false;
            }
            const auto idx = static_cast<unsigned>((h >> shift) & kImmMask);
            const auto bit = static_cast<std::uint32_t>(1u << idx);
            if ((n.bitmap & bit) == 0)
                return false;
            const auto slot = static_cast<std::size_t>(
                std::popcount(static_cast<unsigned>(n.bitmap & (bit - 1))));
            node = n.children[slot];
            shift += kImmBits;
        }
        return false;
    }
    void imm_collect(ImmHashArena& ar, std::uint32_t node, std::vector<EvalValue>& out) {
        if (node == 0)
            return;
        const ImmNode n = ar.nodes[node];
        if (n.kind == ImmNode::Leaf) {
            out.push_back(n.key);
            return;
        }
        for (auto cid : n.children)
            imm_collect(ar, cid, out);
    }
    // ── Issue #5741: native persistent vector (32-way trie) ─────────
    // Leaves hold up to 32 elements. Every write copies only the nodes
    // on the path from the root to the change and shares every
    // untouched subtree, so ivector-set / ivector-push allocate
    // O(log32 n) nodes and never touch the argument. A version is a
    // root index plus an element count.
    //
    // Invariant kept by construction: every node is "packed" — all
    // leaves except the overall rightmost one are full, children of a
    // branch are level-uniform, and a branch holds 1..32 children.
    // That makes index arithmetic (idx / capacity(level)) exact, so
    // neither read nor write needs a per-node size scan.
    struct ImmVecNode {
        enum Kind : std::uint8_t { Leaf = 0, Branch = 1 };
        std::uint8_t kind = Leaf;
        std::uint8_t level = 0;          // 0 = leaf, L = branch over level L-1 nodes
        std::uint32_t count = 0;         // elements under this node
        std::vector<EvalValue> items;    // leaf payload
        std::vector<std::uint32_t> kids; // branch payload
    };
    struct ImmVecHead {
        std::uint32_t root = 0;
        std::uint32_t count = 0;
    };
    struct ImmVecArena {
        std::mutex mtx;
        std::vector<ImmVecNode> nodes;
        std::vector<ImmVecHead> vecs;
        // Issue #5741: bytes this arena has handed to malloc (node
        // headers + payload capacity). The persistent structures live
        // outside the tracing heap, so this is the only accounting
        // #5741's allocation comparison can use for them.
        std::uint64_t bytes = 0;
        ImmVecArena() { nodes.push_back(ImmVecNode{}); } // 0 = null
        [[nodiscard]] std::uint32_t add_node(ImmVecNode n) {
            bytes += sizeof(ImmVecNode) + n.items.capacity() * sizeof(EvalValue) +
                     n.kids.capacity() * sizeof(std::uint32_t);
            nodes.push_back(std::move(n));
            return static_cast<std::uint32_t>(nodes.size() - 1);
        }
        [[nodiscard]] std::uint32_t leaf(const EvalValue& v) {
            ImmVecNode n;
            n.kind = ImmVecNode::Leaf;
            n.level = 0;
            n.count = 1;
            n.items.reserve(1);
            n.items.push_back(v);
            return add_node(std::move(n));
        }
        [[nodiscard]] std::uint32_t leaf_of(std::vector<EvalValue> items) {
            ImmVecNode n;
            n.kind = ImmVecNode::Leaf;
            n.level = 0;
            n.count = static_cast<std::uint32_t>(items.size());
            n.items = std::move(items);
            return add_node(std::move(n));
        }
        [[nodiscard]] std::uint32_t branch(int level, std::vector<std::uint32_t> kids,
                                           std::uint32_t count) {
            ImmVecNode n;
            n.kind = ImmVecNode::Branch;
            n.level = static_cast<std::uint8_t>(level);
            n.count = count;
            n.kids = std::move(kids);
            return add_node(std::move(n));
        }
    };
    inline ImmVecArena& imm_vec_arena() {
        static ImmVecArena arena;
        return arena;
    }
    // Elements a full node at this level can hold (32^(level+1)).
    [[nodiscard]] inline std::uint64_t imm_vec_capacity(int level) noexcept {
        std::uint64_t c = ::aura::scale::kBits32;
        for (int i = 0; i < level; ++i)
            c *= ::aura::scale::kBits32;
        return c;
    }
    // Right spine down to a fresh leaf, used when the root is full.
    [[nodiscard]] inline std::uint32_t imm_vec_spine(ImmVecArena& ar, int level,
                                                     const EvalValue& v) {
        if (level == 0)
            return ar.leaf(v);
        std::vector<std::uint32_t> kids;
        kids.push_back(imm_vec_spine(ar, level - 1, v));
        return ar.branch(level, std::move(kids), 1);
    }
    [[nodiscard]] bool imm_vec_push(ImmVecArena& ar, std::uint32_t node, const EvalValue& v,
                                    std::uint32_t& out) {
        if (node == 0) {
            out = ar.leaf(v);
            return true;
        }
        const ImmVecNode n = ar.nodes[node]; // by value: the arena may reallocate
        if (n.kind == ImmVecNode::Leaf) {
            if (n.items.size() < ::aura::scale::kBits32) {
                std::vector<EvalValue> items = n.items;
                items.push_back(v);
                out = ar.leaf_of(std::move(items));
                return true;
            }
            return false;
        }
        std::uint32_t kid = 0;
        if (imm_vec_push(ar, n.kids.back(), v, kid)) {
            std::vector<std::uint32_t> kids = n.kids;
            kids.back() = kid;
            out = ar.branch(n.level, std::move(kids), n.count + 1);
            return true;
        }
        if (n.kids.size() < ::aura::scale::kBits32) {
            // The new child must sit at the same level as its siblings:
            // a level-L branch takes a level-(L-1) spine down to the leaf.
            std::vector<std::uint32_t> kids = n.kids;
            kids.push_back(imm_vec_spine(ar, n.level - 1, v));
            out = ar.branch(n.level, std::move(kids), n.count + 1);
            return true;
        }
        return false;
    }
    // Appends and returns the next version (root + count). The arena may
    // grow its node table, so heads are values, not references.
    [[nodiscard]] ImmVecHead imm_vec_push_head(ImmVecArena& ar, ImmVecHead head,
                                               const EvalValue& v) {
        ImmVecHead next{head.root, head.count + 1};
        if (head.root == 0) {
            next.root = ar.leaf(v);
            return next;
        }
        std::uint32_t nr = 0;
        if (imm_vec_push(ar, head.root, v, nr)) {
            next.root = nr;
            return next;
        }
        const auto old_level = static_cast<int>(ar.nodes[head.root].level);
        const int new_level = old_level + 1;
        std::vector<std::uint32_t> kids;
        kids.push_back(head.root);
        kids.push_back(imm_vec_spine(ar, new_level - 1, v));
        next.root = ar.branch(new_level, std::move(kids), head.count + 1);
        return next;
    }
    [[nodiscard]] bool imm_vec_ref(ImmVecArena& ar, std::uint32_t node, std::uint32_t idx,
                                   EvalValue& out) {
        while (node != 0) {
            const ImmVecNode n = ar.nodes[node];
            if (n.kind == ImmVecNode::Leaf) {
                if (idx >= n.items.size())
                    return false;
                out = n.items[idx];
                return true;
            }
            const auto child_cap = imm_vec_capacity(n.level - 1);
            const auto k = static_cast<std::size_t>(idx / child_cap);
            if (k >= n.kids.size())
                return false;
            node = n.kids[k];
            idx = static_cast<std::uint32_t>(idx % child_cap);
        }
        return false;
    }
    [[nodiscard]] std::uint32_t imm_vec_set(ImmVecArena& ar, std::uint32_t node, std::uint32_t idx,
                                            const EvalValue& v) {
        const ImmVecNode n = ar.nodes[node];
        if (n.kind == ImmVecNode::Leaf) {
            std::vector<EvalValue> items = n.items;
            items[idx] = v;
            return ar.leaf_of(std::move(items));
        }
        const auto child_cap = imm_vec_capacity(n.level - 1);
        const auto k = static_cast<std::size_t>(idx / child_cap);
        std::vector<std::uint32_t> kids = n.kids;
        kids[k] = imm_vec_set(ar, kids[k], static_cast<std::uint32_t>(idx % child_cap), v);
        return ar.branch(n.level, std::move(kids), n.count);
    }
    void imm_vec_collect(ImmVecArena& ar, std::uint32_t node, std::vector<EvalValue>& out) {
        if (node == 0)
            return;
        const ImmVecNode n = ar.nodes[node];
        if (n.kind == ImmVecNode::Leaf) {
            out.insert(out.end(), n.items.begin(), n.items.end());
            return;
        }
        for (auto cid : n.kids)
            imm_vec_collect(ar, cid, out);
    }
    void imm_collect_pairs(ImmHashArena& ar, std::uint32_t node, std::vector<EvalValue>& keys,
                           std::vector<EvalValue>& vals) {
        if (node == 0)
            return;
        const ImmNode n = ar.nodes[node];
        if (n.kind == ImmNode::Leaf) {
            keys.push_back(n.key);
            vals.push_back(n.value);
            return;
        }
        for (auto cid : n.children)
            imm_collect_pairs(ar, cid, keys, vals);
    }
} // namespace
// ── Issue #5741: structural-equality bridges for the persistent ───
// structures. equal? lives in evaluator_primitives_runtime.cpp, which
// owns the recursive structural walk; these accessors hand it the
// entries without exporting the arenas (the arenas stay TU-private).
bool RegSplitParts::imm_hash_snapshot(const EvalValue& map, std::vector<EvalValue>& keys,
                                      std::vector<EvalValue>& vals) {
    keys.clear();
    vals.clear();
    if (!is_imm_hash(map))
        return false;
    auto& ar = imm_arena();
    std::scoped_lock lk(ar.mtx);
    const auto mi = as_imm_hash_idx(map);
    if (mi == 0 || mi >= ar.maps.size())
        return false;
    imm_collect_pairs(ar, ar.maps[mi].root, keys, vals);
    return true;
}
bool RegSplitParts::imm_hash_lookup_value(const EvalValue& map, const EvalValue& key,
                                          ::aura::compiler::StringPoolView sh, EvalValue& out) {
    if (!is_imm_hash(map))
        return false;
    auto& ar = imm_arena();
    std::scoped_lock lk(ar.mtx);
    const auto mi = as_imm_hash_idx(map);
    if (mi == 0 || mi >= ar.maps.size())
        return false;
    const auto h = eval_hash_key_hash(key, sh);
    return imm_lookup(ar, ar.maps[mi].root, h, key, sh, out);
}
bool RegSplitParts::imm_vector_snapshot(const EvalValue& vec, std::vector<EvalValue>& out) {
    out.clear();
    if (!is_imm_vector(vec))
        return false;
    auto& ar = imm_vec_arena();
    std::scoped_lock lk(ar.mtx);
    const auto vi = as_imm_vector_idx(vec);
    if (vi >= ar.vecs.size())
        return false;
    // An empty vector is a real head with root 0 and count 0, so the
    // handle is valid even though there is nothing to walk.
    imm_vec_collect(ar, ar.vecs[vi].root, out);
    return true;
}
std::uint64_t RegSplitParts::immutable_hash_arena_bytes() {
    auto& ar = imm_arena();
    std::scoped_lock lk(ar.mtx);
    return ar.bytes;
}
std::uint64_t RegSplitParts::immutable_vector_arena_bytes() {
    auto& ar = imm_vec_arena();
    std::scoped_lock lk(ar.mtx);
    return ar.bytes;
}
void RegSplitParts::register_vector_core_primitives(
    PrimRegistrar add, PairHeap& pairs, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::vector<EvalVector>& vector_heap,
    std::atomic<std::uint64_t>* primitive_error_counter, Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;
    register_prim(
        add, ev, "vector",
        [&string_heap, &error_values, primitive_error_counter, &ev](std::span<const EvalValue> a) {
            // Issue #2916: quota is inside mint_vector, and only when the
            // slot freelist is empty (#4459). Reuse does not grow the heap.
            std::vector<EvalValue> elems(a.begin(), a.end());
            const auto idx = ev.mint_vector(std::move(elems), /*check_quota=*/true);
            if (idx == Evaluator::kFileHeapMintDenied) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Vectors)),
                    primitive_error_counter);
            }
            return make_vector(idx);
        },
        pure_general(::aura::scale::kMaskFF, "(...vals) -> vector",
                     "Construct a vector from arguments."));
    register_prim(
        add, ev, "vector-ref",
        [&ev, &vector_heap, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_vector(a[0])) {
                return make_primitive_error(string_heap, error_values, "vector-ref: not a vector",
                                            primitive_error_counter);
            }
            // Issue #4456: a float index must error, not abort in as_int.
            // 1.0 stays an error. make-vector's exact-float length (#2965)
            // does not apply to an index.
            if (!is_int(a[1])) {
                return make_primitive_error(string_heap, error_values,
                                            "vector-ref: index must be an integer",
                                            primitive_error_counter);
            }
            auto idx = as_vector_idx(a[0]);
            auto pos = static_cast<std::size_t>(as_int(a[1]));
            // Issue #6001 follow-up: vector-length/ref/equal?/channel codec
            // read vector_heap_ concurrently with fibers minting vectors.
            // mint_vector reallocates vector_heap_ under alloc_storage_lock_;
            // an unlocked read can dereference the freed old buffer.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            // Issue #4298 / #4505: the owner compare runs BEFORE the #4497
            // out-of-range branch formats vector_heap[idx].size() into the
            // error — a foreign length is payload too. The in-range element
            // return below shares this single gate.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/true, /*required_effects=*/0,
                                               "vector-ref")) {
                return ev.make_typed_error(
                    "vector-ref: cross-tenant vector slot read denied (#4298)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            if (idx >= vector_heap.size() || pos >= vector_heap[idx].size()) {
                // Issue #4497: name the index and length.
                const std::size_t len = idx < vector_heap.size() ? vector_heap[idx].size() : 0;
                return make_primitive_error(
                    string_heap, error_values,
                    std::format("vector-ref: index {} out of range for vector of length {}",
                                as_int(a[1]), len),
                    primitive_error_counter);
            }
            return vector_heap[idx][pos];
        },
        pure_general(2, "(vector int) -> any", "Element at index in a vector."));
    register_prim(
        add, ev, "vector-set!",
        [&ev, &vector_heap, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 3 || !is_vector(a[0])) {
                return make_primitive_error(string_heap, error_values, "vector-set!: not a vector",
                                            primitive_error_counter);
            }
            if (!is_int(a[1])) {
                return make_primitive_error(string_heap, error_values,
                                            "vector-set!: index must be an integer",
                                            primitive_error_counter);
            }
            // Issue #5190: a write into a workspace-reachable vector publishes
            // the new element. Sealer runs after the lock drops.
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
                    if (promote_armed) {
                        // Issue #5736: AURA_GC_VERIFY_INJECT_MISS test hook.
                        if (!ev.gc_verify_inject_miss())
                            ev.arena_promote_value(promote_val, "vector-set");
                    }
                    if (armed)
                        ev.seal_workspace_value(value);
                }
            } seal_on_return{ev};
            // Issue #3235: lock symmetry with set-car! / hash-set! (#1397/#1399).
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto idx = as_vector_idx(a[0]);
            auto pos = static_cast<std::size_t>(as_int(a[1]));
            if (idx >= vector_heap.size() || pos >= vector_heap[idx].size()) {
                return make_primitive_error(string_heap, error_values,
                                            "vector-set!: index out of bounds",
                                            primitive_error_counter);
            }
            // Issue #4298: in-range vector_heap had no owner compare. Prod face
            // audits a foreign mint and leaves the element unchanged.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/true,
                                               aura::compiler::security::kEffectMutate,
                                               "vector-set!")) {
                return ev.make_typed_error(
                    "vector-set!: cross-tenant vector slot write denied (#4298)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            const auto barrier = aura_gc_barrier_load();
            if ((barrier & kAuraGcBarrierSatb) != 0) {
                ev.gc_satb_write_slow(vector_heap[idx][pos]);
                ev.inc_gc_satb_push(a[2]);
            }
            vector_heap[idx][pos] = a[2];
            ev.note_vector_write_layout(idx, a[2]);
            if (!(types::is_int(a[2]) || types::is_bool(a[2]) || types::is_void(a[2]))) {
                if ((barrier & kAuraGcBarrierCard) != 0)
                    ev.gc_card_mark_vector(idx, a[2]);
                if (ev.vector_is_workspace_reachable(idx))
                    seal_on_return.arm(a[2]);
                if ((barrier & kAuraGcBarrierArena) != 0) {
                    if (auto* req_frame = aura::req_arena::current_frame()) {
                        if (ev.arena_owner_for_vector(idx) != req_frame->id)
                            seal_on_return.arm_promote(a[2]);
                    }
                }
            }
            return make_void();
        },
        mutate_general(3, "(vector int any) -> void", "Set vector element at index."));
    register_prim(
        add, ev, "vector-length",
        [&ev, &vector_heap, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty() || !is_vector(a[0])) {
                return make_primitive_error(string_heap, error_values,
                                            "vector-length: not a vector", primitive_error_counter);
            }
            auto idx = as_vector_idx(a[0]);
            // Issue #6001 follow-up: snapshot/read under the allocation lock;
            // see vector-ref above.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            if (idx >= vector_heap.size()) {
                return make_primitive_error(string_heap, error_values,
                                            "vector-length: corrupted vector",
                                            primitive_error_counter);
            }
            // Issue #4505: the size is foreign structure; same reader gate
            // as vector-ref before it is returned.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/true, /*required_effects=*/0,
                                               "vector-length")) {
                return ev.make_typed_error(
                    "vector-length: cross-tenant vector slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            return make_int(static_cast<std::int64_t>(vector_heap[idx].size()));
        },
        pure_general(1, "(vector) -> int", "Number of elements in a vector."));
    register_prim(
        add, ev, "vector?",
        [](std::span<const EvalValue> a) {
            if (a.empty())
                return make_bool(false);
            return make_bool(is_vector(a[0]));
        },
        pure_general(1, "(any) -> bool", "True if value is a vector."));
    // Issue #2965: accept exact integer-valued floats as length (floor/round
    // results); never reinterpret float bits via as_int → max_size() noise.
    register_prim(
        add, ev, "make-vector",
        [&string_heap, &error_values, primitive_error_counter, &ev](std::span<const EvalValue> a) {
            std::size_t n = 0;
            if (!a.empty()) {
                std::int64_t len = 0;
                if (is_int(a[0])) {
                    len = as_int(a[0]);
                } else if (is_float(a[0])) {
                    const double d = as_float(a[0]);
                    constexpr double kMaxI64 =
                        static_cast<double>(std::numeric_limits<std::int64_t>::max());
                    // Exact integer-valued, finite, non-negative, in int64 range.
                    if (!(d == d) || d < 0.0 || d >= kMaxI64 || d != std::trunc(d)) {
                        return make_primitive_error(
                            string_heap, error_values,
                            std::string(
                                "make-vector: length must be a non-negative integer, got ") +
                                std::to_string(d) + " (float)",
                            primitive_error_counter);
                    }
                    len = static_cast<std::int64_t>(d);
                } else {
                    return make_primitive_error(
                        string_heap, error_values,
                        "make-vector: length must be a non-negative integer",
                        primitive_error_counter);
                }
                if (len < 0) {
                    return make_primitive_error(
                        string_heap, error_values,
                        std::string("make-vector: length must be a non-negative integer, got ") +
                            std::to_string(len),
                        primitive_error_counter);
                }
                n = static_cast<std::size_t>(len);
                // Pre-check max_size so callers never see the raw std::vector message.
                if (n > std::vector<EvalValue>{}.max_size()) {
                    return make_primitive_error(
                        string_heap, error_values,
                        std::string("make-vector: length exceeds maximum vector size, got ") +
                            std::to_string(len),
                        primitive_error_counter);
                }
            }
            // Issue #2916 / #4459: quota before the buffer exists, and only
            // when no dead slot can take the fill. mint_vector_fill assigns
            // into a cleared slot so capacity stays put.
            EvalValue init = a.size() > 1 ? a[1] : make_void();
            const auto idx = ev.mint_vector_fill(n, init, /*check_quota=*/true);
            if (idx == Evaluator::kFileHeapMintDenied) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Vectors)),
                    primitive_error_counter);
            }
            return make_vector(idx);
        },
        pure_general(2, "(int any) -> vector", "Allocate a vector filled with a value."));
    register_prim(
        add, ev, "list->vector",
        [&ev, &pairs, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            // Issue #4613: hold the per-heap lock across the walk. The
            // pairs are read from pairs_ and the result is minted into
            // vector_heap_; a reclaim that ran in between could poison
            // the pair slots the walk is reading (the same shape the
            // list constructors use).
            Evaluator::ListCtorLockHold hold(ev);
            std::vector<EvalValue> elems;
            if (!a.empty()) {
                auto v = a[0];
                while (is_pair(v)) {
                    auto idx = as_pair_idx(v);
                    if (idx >= pairs.size())
                        break;
                    // Issue #4505: deny before the car is copied into the
                    // new vector's element storage.
                    if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                                       /*required_effects=*/0, "list->vector")) {
                        return ev.make_typed_error(
                            "list->vector: cross-tenant pair slot read denied (#4505)",
                            aura::diag::ErrorKind::EffectDenied);
                    }
                    elems.push_back(pairs.load_car(PairSlotId::from_size(idx)));
                    v = pairs.load_cdr(PairSlotId::from_size(idx));
                }
            }
            // Issue #4613: mint the result vector through the
            // evaluator's vector heap. A raw vector_heap.push_back grew
            // the heap by one slot - and one element buffer - per call
            // and never consulted the file-mode reclaim's vector free
            // list, so a loop that converted a list to a vector leaked
            // the whole buffer every iteration.
            const auto idx = ev.mint_vector(std::move(elems), /*check_quota=*/true);
            if (idx == Evaluator::kFileHeapMintDenied) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Vectors)),
                    primitive_error_counter);
            }
            return make_vector(idx);
        },
        pure_general(1, "(list) -> vector", "Convert a list to a vector."));
}
void RegSplitParts::register_vector_seq_primitives(
    PrimRegistrar add, PairHeap& pairs, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::vector<EvalVector>& vector_heap,
    std::atomic<std::uint64_t>* primitive_error_counter, Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;
    register_prim(
        add, ev, "vector->list",
        [&ev, &vector_heap, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty() || !is_vector(a[0])) {
                return make_primitive_error(string_heap, error_values, "vector->list: not a vector",
                                            primitive_error_counter);
            }
            auto idx = as_vector_idx(a[0]);
            // Issue #6001 follow-up: keep the size/tenant check and the copy
            // under one allocation-lock scope (vector_heap_ can reallocate).
            Evaluator::ListCtorLockHold hold(ev);
            if (idx >= vector_heap.size()) {
                return make_primitive_error(string_heap, error_values,
                                            "vector->list: corrupted vector",
                                            primitive_error_counter);
            }
            // Issue #4505: no foreign element is copied into the new pairs.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/true, /*required_effects=*/0,
                                               "vector->list")) {
                return ev.make_typed_error(
                    "vector->list: cross-tenant vector slot read denied (#4505)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            // Issue #4613: mint the pairs through the evaluator's pair
            // heap. A raw pairs.push_back grew the heap by one slot per
            // element and never consulted the file-mode reclaim's pair
            // free list, so a loop that converted a vector to a list
            // leaked every pair it minted (and the mint never counted
            // toward the reclaim window, so the reclaim never ran).
            // The ListCtorLockHold keeps the reclaim out while the list
            // is half-built: the pairs are not reachable from any root
            // until the list is returned.
            std::vector<EvalValue> elems(vector_heap[idx].begin(), vector_heap[idx].end());
            EvalValue result = make_void();
            for (auto it = elems.rbegin(); it != elems.rend(); ++it) {
                const auto pid = ev.mint_pair(*it, result, /*check_quota=*/true);
                if (pid == Evaluator::kFileHeapMintDenied) {
                    return make_primitive_error(
                        string_heap, error_values,
                        std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Pairs)),
                        primitive_error_counter);
                }
                result = make_pair(pid);
            }
            ev.bump_pair_alloc_count_n(static_cast<std::uint64_t>(elems.size()));
            return result;
        },
        pure_general(1, "(vector) -> list", "Convert a vector to a list."));
    // Issue #4614: native vector-copy. The stdlib loop it replaces
    // (make-vector + one vector-set! per slot) cost 564 us for a 64-slot
    // vector — 80x slower than a native element copy. This is a single
    // O(n) element copy into a freshly minted vector (5.75 us on the
    // release build of this tree, vs 425 us for the interpreted loop --
    // a 74x win; the AC is <= 10 us for 64 slots).
    register_prim(
        add, ev, "vector-copy",
        [&ev, &vector_heap, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty() || !is_vector(a[0])) {
                return make_primitive_error(string_heap, error_values, "vector-copy: not a vector",
                                            primitive_error_counter);
            }
            auto idx = as_vector_idx(a[0]);
            // Issue #6001 follow-up: vector_heap_ reads must hold the
            // allocation lock; vector-copy is a pure primitive and runs
            // concurrently with vector minting on other fibers.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            if (idx >= vector_heap.size()) {
                return make_primitive_error(string_heap, error_values,
                                            "vector-copy: corrupted vector",
                                            primitive_error_counter);
            }
            // Issue #4298 / #4505: the source slots are payload — the owner
            // compare runs before any element is copied out.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/true, /*required_effects=*/0,
                                               "vector-copy")) {
                return ev.make_typed_error(
                    "vector-copy: cross-tenant vector slot read denied (#4298)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            const auto len = vector_heap[idx].size();
            // start / end are optional; out-of-range clamps like the stdlib
            // loop did (a reversed range yields an empty vector).
            std::size_t start = 0;
            std::size_t end = len;
            if (a.size() > 1) {
                if (!is_int(a[1])) {
                    return make_primitive_error(string_heap, error_values,
                                                "vector-copy: start must be an integer",
                                                primitive_error_counter);
                }
                const auto s = as_int(a[1]);
                start = s < 0 ? 0 : static_cast<std::size_t>(s);
            }
            if (a.size() > 2) {
                if (!is_int(a[2])) {
                    return make_primitive_error(string_heap, error_values,
                                                "vector-copy: end must be an integer",
                                                primitive_error_counter);
                }
                const auto e = as_int(a[2]);
                end = e < 0 ? 0 : static_cast<std::size_t>(e);
            }
            if (end > len)
                end = len;
            if (start > end)
                start = end;
            // Copy the slice out BEFORE the mint: mint_vector may reuse a
            // dead slot and reallocate the heap's element storage.
            static_assert(sizeof(EvalValue) == sizeof(std::uint64_t) &&
                              std::is_trivially_copyable_v<EvalValue>,
                          "vector SIMD copy requires 8-byte trivially copyable EvalValue");
            std::vector<EvalValue> elems(end - start);
            if (end > start) {
                const std::span<const EvalValue> source(vector_heap[idx].data(),
                                                        vector_heap[idx].size());
                const auto slice = source.subspan(start, end - start);
                aura::simd::copy_u64(elems.data(), slice.data(), end - start);
            }
            const auto out = ev.mint_vector(std::move(elems), /*check_quota=*/true);
            if (out == Evaluator::kFileHeapMintDenied) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Vectors)),
                    primitive_error_counter);
            }
            return make_vector(out);
        },
        pure_general(::aura::scale::kMaskFF, "(vector [int] [int]) -> vector",
                     "Copy a vector (optionally the start..end slice) into a new vector."));
    // Issue #4614: native vector-fill!. Same contract as the stdlib loop it
    // replaces: every slot takes the value and the vector itself is returned.
    register_prim(
        add, ev, "vector-fill!",
        [&ev, &vector_heap, &string_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_vector(a[0])) {
                return make_primitive_error(string_heap, error_values, "vector-fill!: not a vector",
                                            primitive_error_counter);
            }
            // Issue #5190: filling a workspace-reachable vector publishes the
            // fill value. Sealer runs after the lock drops.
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
                    if (promote_armed) {
                        // Issue #5736: AURA_GC_VERIFY_INJECT_MISS test hook.
                        if (!ev.gc_verify_inject_miss())
                            ev.arena_promote_value(promote_val, "vector-set");
                    }
                    if (armed)
                        ev.seal_workspace_value(value);
                }
            } seal_on_return{ev};
            // Issue #3235: lock symmetry with set-car! / hash-set!.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto idx = as_vector_idx(a[0]);
            if (idx >= vector_heap.size()) {
                return make_primitive_error(string_heap, error_values,
                                            "vector-fill!: corrupted vector",
                                            primitive_error_counter);
            }
            // Issue #4298: the in-range write face compares the owner stamp
            // before the store (same gate as vector-set!).
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/true,
                                               aura::compiler::security::kEffectMutate,
                                               "vector-fill!")) {
                return ev.make_typed_error(
                    "vector-fill!: cross-tenant vector slot write denied (#4298)",
                    aura::diag::ErrorKind::EffectDenied);
            }
            const auto barrier = aura_gc_barrier_load();
            if ((barrier & kAuraGcBarrierSatb) != 0) {
                for (const auto& slot : vector_heap[idx])
                    ev.gc_satb_write_slow(slot);
                ev.inc_gc_satb_push(a[1]);
            }
            static_assert(sizeof(EvalValue) == sizeof(std::uint64_t) &&
                              std::is_trivially_copyable_v<EvalValue>,
                          "vector SIMD fill requires 8-byte trivially copyable EvalValue");
            auto vector_slots =
                std::span<EvalValue>(vector_heap[idx].data(), vector_heap[idx].size());
            aura::simd::fill_u64(
                std::span<std::uint64_t>(reinterpret_cast<std::uint64_t*>(vector_slots.data()),
                                         vector_slots.size()),
                static_cast<std::uint64_t>(a[1].val));
            if ((barrier & kAuraGcBarrierCard) != 0)
                ev.gc_card_mark_vector(idx, a[1]);
            ev.set_vector_layout_fill(idx, a[1]);
            if (ev.vector_is_workspace_reachable(idx))
                seal_on_return.arm(a[1]);
            if ((barrier & kAuraGcBarrierArena) != 0) {
                if (auto* req_frame = aura::req_arena::current_frame()) {
                    if (ev.arena_owner_for_vector(idx) != req_frame->id)
                        seal_on_return.arm_promote(a[1]);
                }
            }
            return a[0];
        },
        mutate_general(2, "(vector any) -> vector", "Fill every slot of a vector with a value."));
}
void RegSplitParts::register_vector_mutate_primitives(
    PrimRegistrar add, PairHeap& pairs, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::vector<EvalVector>& vector_heap,
    std::atomic<std::uint64_t>* primitive_error_counter, Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;
    register_prim(
        add, ev, "hash",
        [&ev, &string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            // Issue #2652: lock string_heap reads + g_hash_tables push.
            // Issue #2654: grow past fixed capacity 8 so 16+ k/v pairs are not
            // silently dropped (same class as #2481 json-parse). Pre-size so
            // common N≤16 literals need no grow.
            // Issue #4800: an odd argument count used to drop the trailing
            // key silently ((hash "a") was an empty table, (hash "a" 1 "b")
            // lost "b"). Key/value pairs only — raise like other arity errors.
            if (a.size() % 2 != 0)
                return make_primitive_error(string_heap, error_values,
                                            "hash: odd number of arguments (expects key/value "
                                            "pairs: (hash k1 v1 k2 v2 ...))",
                                            primitive_error_counter);
            // Issue #6065: construct and populate the private, unpublished
            // FlatHashTable without holding hash_tables_mutex() or
            // alloc_storage_lock_ (StringSlotStore reads are lock-free).
            const std::size_t npairs = a.size() / 2;
            // Min capacity 32 so sequential hash-set! of 16 keys (AC2 / denseness
            // stats) never needs an immediate grow under multi-fiber pressure.
            std::uint64_t init_cap = ::aura::scale::kBits32;
            while (npairs * 10 > init_cap * 7)
                init_cap *= 2;
            auto* ht = FlatHashTable::create(init_cap);
            if (!ht)
                return make_void();
            for (std::size_t i = 0; i + 1 < a.size(); i += 2) {
                // Issue #4631: the empty string is an ORDINARY key. The #2652
                // guard treated "" as a corruption sentinel (make_string(0))
                // and SKIPPED the pair, so (hash "" v) lost its entry with no
                // error at all. Only a genuinely corrupt string INDEX is
                // invalid now, and it RAISES instead of silently dropping
                // the pair.
                if (is_string(a[i])) {
                    auto ki = as_string_idx(a[i]);
                    if (ki >= string_heap.size()) {
                        FlatHashTable::destroy(ht);
                        return make_primitive_error(string_heap, error_values,
                                                    "hash: corrupt string key (index out of range)",
                                                    primitive_error_counter);
                    }
                }
                // Unpublished table: safe to free old blocks on grow.
                if (!flat_hash_insert_eval(ht, a[i], a[i + 1], string_heap,
                                           /*destroy_old_on_grow=*/true)) {
                    FlatHashTable::destroy(ht);
                    return make_void();
                }
            }
            // Issue #4613: publish the table through the evaluator's
            // hash free list. A table the file-mode reclaim proved
            // unreachable was freed and its slot released, so the next
            // (hash) mint reuses that slot instead of leaking another
            // table block (~560 bytes) per iteration. With no released
            // slot the table is published into a fresh slot, exactly as
            // before. The mint counts toward the reclaim window too:
            // without that a hash-only loop never reached the trigger.
            const auto hidx = ev.mint_hash_table(ht);
            return make_hash(hidx);
        },
        pure_general(::aura::scale::kMaskFF, "(...kvs) -> hash",
                     "Construct a hash from key/value pairs."));
    // Issue #4614: native hash-copy — the copy-on-write primitive behind the
    // stdlib hash-set / hash-remove wrappers, which now return a FRESH
    // table instead of mutating the argument in place (the aliasing trap
    // that broke checkpoint / replay / forked-worldline code).
    register_prim(
        add, ev, "hash-copy",
        [&ev, &string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty() || !is_hash(a[0])) {
                return make_primitive_error(string_heap, error_values, "hash-copy: not a hash",
                                            primitive_error_counter);
            }
            // Issue #2652 / #6065 / #6067: hold only the shard lock while
            // reading the source table and cloning its raw slot buffers into a
            // private FlatHashTable. Release aura_hash_shard_mutex(hidx) before
            // calling mint_hash_table (which acquires aura_hash_registry_mutex()
            // -> alloc_storage_lock_), and never lock alloc_storage_lock_ here,
            // preserving the global lock order:
            //   aura_hash_registry_mutex() -> aura_hash_shard_mutex(hidx) -> alloc_storage_lock_.
            auto hidx = as_hash_idx(a[0]);
            // Issue #6182: a COW copy of a shared-heap hash is itself a fresh,
            // independent table whose values are all shared-heap by the write
            // barrier invariant (hash-set! promotes incoming arena values into
            // a global target). Creating the clone on the shared heap avoids
            // tagging/promotion of the whole table on the following set!.
            const bool source_global = ev.arena_owner_for_hash(hidx) == 0;
            FlatHashTable* copy = nullptr;
            {
                std::scoped_lock hlock(aura_hash_shard_mutex(hidx));
                if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx]) {
                    return make_primitive_error(string_heap, error_values, "hash-copy: not a hash",
                                                primitive_error_counter);
                }
                // Issue #4110 / #4296: armed + foreign stamp -> deny BEFORE the
                // table is read (same gate the other table readers use; the
                // caller/face are this executing evaluator).
                if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(),
                                           ev.effect_sandbox_mode(), "hash-copy"))
                    return ev.make_typed_error("hash-copy: cross-tenant hash read denied (#4110)",
                                               aura::diag::ErrorKind::EffectDenied);
                auto* ht = g_hash_tables[hidx];
                copy = FlatHashTable::create(ht->capacity);
                if (!copy)
                    return make_primitive_error(string_heap, error_values,
                                                "hash-copy: out of memory",
                                                primitive_error_counter);
                // Slot-for-slot copy: the new table owns its own metadata /
                // keys / values arrays, so the two tables are independent.
                std::memcpy(copy->metadata(), ht->metadata(), ht->capacity);
                std::memcpy(copy->keys(), ht->keys(), ht->capacity * sizeof(std::int64_t));
                std::memcpy(copy->values(), ht->values(), ht->capacity * sizeof(std::int64_t));
                copy->size = ht->size;
                copy->tombstones() = ht->tombstones();
            }
            // Issue #5662 / #6067: publish through mint_hash_table after
            // releasing the shard lock. A raw g_hash_tables.push_back bypassed
            // hash_owned_ and the reuse freelist, so every hash-copy leaked one
            // 560-byte table per call (two per evo:trial). mint also stamps the
            // tenant, the mint serial, the local marker and the reclaim charge.
            if (source_global && aura::req_arena::current_frame() != nullptr) {
                aura::req_arena::GlobalAllocGuard global_clone;
                const auto newidx = ev.mint_hash_table(copy);
                return make_hash(newidx);
            }
            const auto newidx = ev.mint_hash_table(copy);
            return make_hash(newidx);
        },
        pure_general(1, "(hash) -> hash", "Copy a hash into a new, independent table."));
    register_prim(
        add, ev, "hash-ref",
        [&ev, &string_heap, &pairs, &vector_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            // Issue #2569: honor optional 3rd-arg default when key is missing
            // (Racket-compatible).
            // Issue #4855: a 2-arg miss (no default) RAISES an error that
            // names the key, like Racket / R7RS-large. The old silent ()
            // hid a typo'd key behind a "works but empty" result; the
            // explicit-default form keeps the old behaviour available.
            if (a.size() < 2 || !is_hash(a[0]))
                return a.size() >= 3 ? a[2] : make_void();
            // Issue #2652 / #6065: serialize per-table probe on the 64-way
            // sharded hash mutex instead of the process-global registry lock.
            auto hidx = as_hash_idx(a[0]);
            std::scoped_lock hlock(aura_hash_shard_mutex(hidx));
            // Issue #6043: scalar hash probes never dereference the pair/vector
            // heaps, so they do not need the global alloc storage lock.
            std::unique_lock<std::recursive_mutex> slock(ev.alloc_storage_lock_, std::defer_lock);
            if (!(is_string(a[1]) || is_int(a[1]) || is_float(a[1]) || is_bool(a[1]) ||
                  is_void(a[1])))
                slock.lock();
            if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                return a.size() >= 3 ? a[2] : make_void();
            // Issue #4110 / #4296: same armed-face compare the JIT checked
            // seams run, but the caller and face are this evaluator's
            // (not the JIT owner). Armed + foreign stamp reads as missing
            // (3rd-arg default / void, table untouched); the deny fires
            // through check_workspace_isolation. Unarmed (face == 0):
            // today's probe, no tenant load.
            if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                       "hash-ref"))
                return a.size() >= 3 ? a[2] : make_void();
            auto* ht = g_hash_tables[hidx];
            // Issue #4905: the key slot's intern stamp gates the bytes too.
            // Consult it BEFORE the hash reads them and before the miss
            // error copies them; a refused key reads as absent (3-arg
            // default) and the 2-arg raise names it "<key>".
            if (is_string(a[1]) &&
                !ev.inrange_string_tenant_allows(as_string_idx(a[1]),
                                                 /*required_effects=*/0, "hash-ref")) {
                if (a.size() >= 3)
                    return a[2];
                return make_primitive_error(string_heap, error_values,
                                            "hash-ref: key <key> not found",
                                            primitive_error_counter);
            }
            // Issue #4612: probe by hash (open addressing) instead of
            // scanning every slot -- a miss used to cost O(capacity).
            const auto kh = eval_hash_key_hash(a[1], string_heap);
            // Issue #4505: a probe REFUSED by the cross-tenant isolation gate
            // reads as MISSING (void) -- it must not become the #4855
            // "key not found" error, or a denied read would abort the
            // caller instead of reading as absent.
            bool denied = false;
            const auto slot = eval_hash_probe(ht, kh, a[1], string_heap, &pairs, &vector_heap, &ev,
                                              "hash-ref", &denied);
            if (slot != kNoHashSlot)
                return EvalValue{ht->values()[slot]};
            if (a.size() >= 3)
                return a[2];
            if (denied)
                return make_void();
            // Issue #4855: no default and the key is absent -> name the key.
            auto key_text = hash_ref_key_text(a[1], string_heap);
            if (key_text.empty())
                key_text = "<key>";
            return make_primitive_error(string_heap, error_values,
                                        "hash-ref: key " + key_text + " not found",
                                        primitive_error_counter);
        },
        pure_general(2, "(hash any) -> any", "Lookup a key in a hash."));
    register_prim(
        add, ev, "hash-has-key?",
        [&ev, &string_heap, &pairs, &vector_heap](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_hash(a[0]))
                return make_bool(false);
            auto hidx = as_hash_idx(a[0]);
            std::scoped_lock hlock(aura_hash_shard_mutex(hidx));
            std::unique_lock<std::recursive_mutex> slock(ev.alloc_storage_lock_, std::defer_lock);
            if (!(is_string(a[1]) || is_int(a[1]) || is_float(a[1]) || is_bool(a[1]) ||
                  is_void(a[1])))
                slock.lock();
            if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                return make_bool(false);
            // Issue #4110 / #4296: armed + foreign stamp → #f without the
            // probe. Caller/face are the executing evaluator.
            if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                       "hash-has-key?"))
                return make_bool(false);
            auto* ht = g_hash_tables[hidx];
            // Issue #4612: probe by hash (open addressing) -- the miss
            // used to scan every slot of the table.
            const auto kh = eval_hash_key_hash(a[1], string_heap);
            const auto slot = eval_hash_probe(ht, kh, a[1], string_heap, &pairs, &vector_heap, &ev,
                                              "hash-has-key?");
            return make_bool(slot != kNoHashSlot);
        },
        pure_general(2, "(hash any) -> bool", "True if hash contains the key."));
    register_prim(
        add, ev, "hash-set!",
        [&ev, &string_heap, &pairs, &vector_heap, &error_values,
         primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 3 || !is_hash(a[0]))
                return make_void();
            // Issue #5190: if this write lands in a workspace-reachable table,
            // the stored value becomes reachable too. The sealer is declared
            // before the locks so it runs after they drop (hash mutex is not
            // recursive).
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
                    if (promote_armed) {
                        // Issue #5736: AURA_GC_VERIFY_INJECT_MISS test hook.
                        if (!ev.gc_verify_inject_miss())
                            ev.arena_promote_value(promote_val, "vector-set");
                    }
                    if (armed)
                        ev.seal_workspace_value(value);
                }
            } seal_on_return{ev};
            // Issue #5714 / #5736: one flag word. Arena promotion and the
            // later SATB record share this load.
            const auto barrier = aura_gc_barrier_load();
            if ((barrier & kAuraGcBarrierArena) != 0) {
                if (auto* req_frame = aura::req_arena::current_frame()) {
                    if (ev.arena_owner_for_hash(static_cast<std::size_t>(as_hash_idx(a[0]))) !=
                        req_frame->id) {
                        ev.arena_promote_value(a[1], "hash-set");
                        ev.arena_promote_value(a[2], "hash-set");
                    }
                }
            }
            // Issue #2652 / #6065 / #6069: serialize per-table mutation on the
            // 64-way sharded hash mutex instead of the global registry mutex,
            // and only acquire alloc_storage_lock_ for composite keys that may
            // dereference pair/vector heaps during equality probes (matching hash-ref).
            // Issue #2654: grow when full / load > 0.7 — never silent-drop keys.
            auto hidx = as_hash_idx(a[0]);
            std::scoped_lock hlock(aura_hash_shard_mutex(hidx));
            std::unique_lock<std::recursive_mutex> slock(ev.alloc_storage_lock_, std::defer_lock);
            if (!(is_string(a[1]) || is_int(a[1]) || is_float(a[1]) || is_bool(a[1]) ||
                  is_void(a[1])))
                slock.lock();
            if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                return make_void();
            // Issue #4631: the empty string is an ORDINARY key. The #2652
            // guard REFUSED "" as if it were a corruption sentinel
            // (make_string(0)), so the write was dropped with no error at all
            // -- a silent data loss (a missing field, the root namespace, a
            // default tenant). Only a genuinely corrupt string INDEX is
            // invalid now, and it RAISES instead of no-op'ing. Checked before
            // the tenant gate: a corrupt key is a caller-side fault, not a
            // tenancy decision.
            if (is_string(a[1])) {
                auto bi = as_string_idx(a[1]);
                if (bi >= string_heap.size()) {
                    return make_primitive_error(
                        string_heap, error_values,
                        "hash-set!: corrupt string key (index out of range)",
                        primitive_error_counter);
                }
            }
            // Issue #4110 / #4296: armed + foreign stamp → void WITHOUT
            // storing. Caller/face are the executing evaluator; the deny
            // fires through check_workspace_isolation. Unarmed: no load.
            if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                       "hash-set!"))
                return make_void();
            auto* ht = g_hash_tables[hidx];
            // Issue #4612: probe by hash (open addressing) -- finding the
            // existing key used to scan every slot of the table.
            const auto kh = eval_hash_key_hash(a[1], string_heap);
            const auto slot =
                eval_hash_probe(ht, kh, a[1], string_heap, &pairs, &vector_heap, &ev, "hash-set!");
            if (slot != kNoHashSlot) {
                if ((barrier & kAuraGcBarrierSatb) != 0) {
                    ev.gc_satb_write_slow(EvalValue{ht->values()[slot]});
                    // Issue #5987: the marker may already have scanned this
                    // table; shade the incoming value as well (it can be an
                    // old object held only in a temporary).
                    ev.inc_gc_satb_push(a[2]);
                }
                ht->values()[slot] = a[2].val;
                if ((barrier & kAuraGcBarrierCard) != 0)
                    ev.gc_card_mark_hash(hidx, a[1], a[2]);
                aura_hash_note_kv_layout(hidx, a[1].val, a[2].val);
                if (aura_hash_is_workspace_reachable(hidx) != 0)
                    seal_on_return.arm(a[2]);
                return make_void();
            }
            // New key: insert with grow. Published table — do NOT free old
            // blocks (JIT / concurrent readers may still hold the prior
            // pointer under workspace lock, not hash_tables_mutex_). Always
            // publish the possibly-new pointer.
            (void)flat_hash_insert_eval(ht, a[1], a[2], string_heap,
                                        /*destroy_old_on_grow=*/false);
            g_hash_tables[hidx] = ht;
            // A new key inserted into a hash the mark already traced must
            // keep its key/value alive for this cycle (SATB over-approximates
            // the insertion; the replace path above records the old value).
            if ((barrier & kAuraGcBarrierSatb) != 0) {
                ev.gc_satb_write_slow(a[1]);
                ev.gc_satb_write_slow(a[2]);
            }
            if ((barrier & kAuraGcBarrierCard) != 0)
                ev.gc_card_mark_hash(hidx, a[1], a[2]);
            aura_hash_note_kv_layout(hidx, a[1].val, a[2].val);
            if (aura_hash_is_workspace_reachable(hidx) != 0)
                seal_on_return.arm(a[2]);
            return make_void();
        },
        mutate_general(3, "(hash any any) -> void", "Insert or replace a hash entry."));
}
void RegSplitParts::register_hash_basic_primitives(
    PrimRegistrar add, PairHeap& pairs, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::vector<EvalVector>& vector_heap,
    std::atomic<std::uint64_t>* primitive_error_counter, Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;
    register_prim(
        add, ev, "hash-length",
        [&ev](std::span<const EvalValue> a) {
            if (a.empty() || !is_hash(a[0]))
                return make_int(0);
            auto hidx = as_hash_idx(a[0]);
            std::scoped_lock hlock(aura_hash_shard_mutex(hidx));
            if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                return make_int(0);
            // Issue #4429: metadata is still a table read. Armed foreign
            // or unstamped returns 0; Soft/Off does not load the stamp.
            if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                       "hash-length"))
                return make_int(0);
            return make_int(static_cast<std::int64_t>(g_hash_tables[hidx]->size));
        },
        pure_general(1, "(hash) -> int", "Number of keys in a hash."));
    register_prim(
        add, ev, "hash-keys",
        [&ev, &pairs](std::span<const EvalValue> a) {
            if (a.empty() || !is_hash(a[0]))
                return make_void();
            // Issue #2652: lock hash store + pairs_ growth.
            std::scoped_lock hlock(ev.hash_tables_mutex());
            std::scoped_lock slock(ev.alloc_storage_lock_);
            auto hidx = as_hash_idx(a[0]);
            if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                return make_void();
            // Issue #4429: same armed-face compare as hash-ref, before any
            // key is copied into pairs_.
            if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                       "hash-keys"))
                return make_void();
            auto* ht = g_hash_tables[hidx];
            auto meta = ht->metadata();
            auto keys = ht->keys();
            // Issue #1398 contract: hash-keys returns BY VALUE — each key
            // is copied into a freshly-constructed EvalValue and cons'd into
            // a brand-new pair list. The returned list is independent of the
            // underlying hash table's internal storage. Caller can safely
            // invoke (hash-set!) / (hash-remove!) / (hash-clear!) etc. on
            // the same hash after this call without invalidating the returned
            // list. Verified by tests/test_hash_iter_invalidation.cpp.
            EvalValue result = make_void();
            for (std::size_t i = ht->capacity; i > 0; --i) {
                // Issue #4612: a deleted slot (tombstone) is not a key.
                if (::aura::compiler::hash::hash_slot_is_live(meta[i - 1])) {
                    auto pid = pairs.size();
                    pairs.push_back({EvalValue{keys[i - 1]}, result});
                    ev.note_inrange_pair_mint(pid); // Issue #4431
                    result = make_pair(pid);
                }
            }
            return result;
        },
        pure_general(1, "(hash) -> list", "List of keys in a hash."));
    register_prim(
        add, ev, "hash-values",
        [&ev, &pairs](std::span<const EvalValue> a) {
            if (a.empty() || !is_hash(a[0]))
                return make_void();
            std::scoped_lock hlock(ev.hash_tables_mutex());
            std::scoped_lock slock(ev.alloc_storage_lock_);
            auto hidx = as_hash_idx(a[0]);
            if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                return make_void();
            // Issue #4429: deny before any value is copied into pairs_.
            if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                       "hash-values"))
                return make_void();
            auto* ht = g_hash_tables[hidx];
            auto meta = ht->metadata();
            auto vals = ht->values();
            // Issue #1398 contract: hash-values returns BY VALUE — each
            // value is copied into a freshly-constructed EvalValue and
            // cons'd into a brand-new pair list. Independent of the hash
            // table's internal storage; safe to mutate the hash afterward.
            // Verified by tests/test_hash_iter_invalidation.cpp.
            EvalValue result = make_void();
            for (std::size_t i = ht->capacity; i > 0; --i) {
                // Issue #4612: a deleted slot (tombstone) is not a value.
                if (::aura::compiler::hash::hash_slot_is_live(meta[i - 1])) {
                    auto pid = pairs.size();
                    pairs.push_back({EvalValue{vals[i - 1]}, result});
                    ev.note_inrange_pair_mint(pid); // Issue #4431
                    result = make_pair(pid);
                }
            }
            return result;
        },
        pure_general(1, "(hash) -> list", "List of values in a hash."));
    register_prim(
        add, ev, "hash?",
        [](std::span<const EvalValue> a) {
            if (a.empty())
                return make_bool(false);
            return make_bool(is_hash(a[0]));
        },
        pure_general(1, "(any) -> bool", "True if value is a hash."));
    register_prim(
        add, ev, "immutable-hash",
        [](std::span<const EvalValue>) {
            auto& ar = imm_arena();
            std::scoped_lock lk(ar.mtx);
            return make_imm_hash(ar.new_map(0));
        },
        pure_general(0, "() -> immutable-hash", "Empty persistent map."));
    register_prim(
        add, ev, "immutable-hash?",
        [](std::span<const EvalValue> a) { return make_bool(!a.empty() && is_imm_hash(a[0])); },
        pure_general(1, "(any) -> bool", "True if the value is a persistent map."));
    register_prim(
        add, ev, "ihash-set",
        [&string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 3 || !is_imm_hash(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "ihash-set: not an immutable hash",
                                            primitive_error_counter);
            auto& ar = imm_arena();
            std::scoped_lock lk(ar.mtx);
            const auto mi = as_imm_hash_idx(a[0]);
            if (mi == 0 || mi >= ar.maps.size())
                return make_primitive_error(string_heap, error_values,
                                            "ihash-set: stale map handle", primitive_error_counter);
            const auto head = ar.maps[mi];
            bool added = false;
            const auto h = eval_hash_key_hash(a[1], string_heap);
            const auto root = imm_insert(ar, head.root, h, 0, a[1], a[2], added, string_heap);
            ar.note_map();
            ar.maps.push_back(ImmMapHead{root, head.count + (added ? 1u : 0u), head.stamp});
            return make_imm_hash(static_cast<std::uint64_t>(ar.maps.size() - 1));
        },
        pure_general(3, "(immutable-hash any any) -> immutable-hash",
                     "Persistent insert: returns a new map, shares untouched nodes."));
    // Issue #5741: persistent vector surface. Every write returns a new
    // version; the argument keeps its own root, so old versions stay
    // readable (structural sharing, no copy of the untouched subtrees).
    register_prim(
        add, ev, "immutable-vector",
        [](std::span<const EvalValue> a) {
            auto& ar = imm_vec_arena();
            std::scoped_lock lk(ar.mtx);
            ImmVecHead head{};
            for (const auto& v : a)
                head = imm_vec_push_head(ar, head, v);
            ar.vecs.push_back(head);
            return make_imm_vector(static_cast<std::uint64_t>(ar.vecs.size() - 1));
        },
        pure_general(0, "() -> immutable-vector", "Empty persistent vector."));
    register_prim(
        add, ev, "immutable-vector?",
        [](std::span<const EvalValue> a) { return make_bool(!a.empty() && is_imm_vector(a[0])); },
        pure_general(1, "(any) -> bool", "True if the value is a persistent vector."));
    register_prim(
        add, ev, "ivector-count",
        [](std::span<const EvalValue> a) {
            if (a.empty() || !is_imm_vector(a[0]))
                return make_int(0);
            auto& ar = imm_vec_arena();
            std::scoped_lock lk(ar.mtx);
            const auto vi = as_imm_vector_idx(a[0]);
            if (vi >= ar.vecs.size())
                return make_int(0);
            return make_int(static_cast<std::int64_t>(ar.vecs[vi].count));
        },
        pure_general(1, "(immutable-vector) -> int", "Number of elements (O(1))."));
    register_prim(
        add, ev, "ivector-ref",
        [&string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_imm_vector(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "ivector-ref: not an immutable vector",
                                            primitive_error_counter);
            if (!is_int(a[1]))
                return make_primitive_error(string_heap, error_values,
                                            "ivector-ref: index must be an integer",
                                            primitive_error_counter);
            auto& ar = imm_vec_arena();
            std::scoped_lock lk(ar.mtx);
            const auto vi = as_imm_vector_idx(a[0]);
            if (vi >= ar.vecs.size())
                return make_primitive_error(string_heap, error_values,
                                            "ivector-ref: stale vector handle",
                                            primitive_error_counter);
            const auto head = ar.vecs[vi];
            const auto pos = as_int(a[1]);
            if (pos < 0 || static_cast<std::uint64_t>(pos) >= head.count) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::format("ivector-ref: index {} out of range for vector of length {}", pos,
                                head.count),
                    primitive_error_counter);
            }
            EvalValue out{};
            if (!imm_vec_ref(ar, head.root, static_cast<std::uint32_t>(pos), out))
                return make_primitive_error(string_heap, error_values,
                                            "ivector-ref: index out of range",
                                            primitive_error_counter);
            return out;
        },
        pure_general(2, "(immutable-vector int) -> any", "Element at index."));
    register_prim(
        add, ev, "ivector-set",
        [&string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 3 || !is_imm_vector(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "ivector-set: not an immutable vector",
                                            primitive_error_counter);
            if (!is_int(a[1]))
                return make_primitive_error(string_heap, error_values,
                                            "ivector-set: index must be an integer",
                                            primitive_error_counter);
            auto& ar = imm_vec_arena();
            std::scoped_lock lk(ar.mtx);
            const auto vi = as_imm_vector_idx(a[0]);
            if (vi >= ar.vecs.size())
                return make_primitive_error(string_heap, error_values,
                                            "ivector-set: stale vector handle",
                                            primitive_error_counter);
            const auto head = ar.vecs[vi];
            const auto pos = as_int(a[1]);
            if (pos < 0 || static_cast<std::uint64_t>(pos) >= head.count) {
                return make_primitive_error(
                    string_heap, error_values,
                    std::format("ivector-set: index {} out of range for vector of length {}", pos,
                                head.count),
                    primitive_error_counter);
            }
            const auto root = imm_vec_set(ar, head.root, static_cast<std::uint32_t>(pos), a[2]);
            ar.vecs.push_back(ImmVecHead{root, head.count});
            return make_imm_vector(static_cast<std::uint64_t>(ar.vecs.size() - 1));
        },
        pure_general(3, "(immutable-vector int any) -> immutable-vector",
                     "Persistent update: returns a new vector, shares untouched subtrees."));
    register_prim(
        add, ev, "ivector-push",
        [&string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_imm_vector(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "ivector-push: not an immutable vector",
                                            primitive_error_counter);
            auto& ar = imm_vec_arena();
            std::scoped_lock lk(ar.mtx);
            const auto vi = as_imm_vector_idx(a[0]);
            if (vi >= ar.vecs.size())
                return make_primitive_error(string_heap, error_values,
                                            "ivector-push: stale vector handle",
                                            primitive_error_counter);
            const auto head = imm_vec_push_head(ar, ar.vecs[vi], a[1]);
            ar.vecs.push_back(head);
            return make_imm_vector(static_cast<std::uint64_t>(ar.vecs.size() - 1));
        },
        pure_general(2, "(immutable-vector any) -> immutable-vector",
                     "Persistent append: returns a new vector."));
}
void RegSplitParts::register_hash_mutate_primitives(
    PrimRegistrar add, PairHeap& pairs, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::vector<EvalVector>& vector_heap,
    std::atomic<std::uint64_t>* primitive_error_counter, Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;
    register_prim(
        add, ev, "ihash-remove",
        [&string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_imm_hash(a[0]))
                return make_primitive_error(string_heap, error_values,
                                            "ihash-remove: not an immutable hash",
                                            primitive_error_counter);
            auto& ar = imm_arena();
            std::scoped_lock lk(ar.mtx);
            const auto mi = as_imm_hash_idx(a[0]);
            if (mi == 0 || mi >= ar.maps.size())
                return make_primitive_error(string_heap, error_values,
                                            "ihash-remove: stale map handle",
                                            primitive_error_counter);
            const auto head = ar.maps[mi];
            bool removed = false;
            const auto h = eval_hash_key_hash(a[1], string_heap);
            const auto root = imm_erase(ar, head.root, h, 0, a[1], removed, string_heap);
            ar.note_map();
            ar.maps.push_back(ImmMapHead{
                root, removed && head.count > 0 ? head.count - 1 : head.count, head.stamp});
            return make_imm_hash(static_cast<std::uint64_t>(ar.maps.size() - 1));
        },
        pure_general(2, "(immutable-hash any) -> immutable-hash",
                     "Persistent remove: returns a new map, shares untouched nodes."));
    register_prim(
        add, ev, "ihash-ref",
        [&string_heap](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_imm_hash(a[0]))
                return a.size() >= 3 ? a[2] : make_void();
            auto& ar = imm_arena();
            std::scoped_lock lk(ar.mtx);
            const auto mi = as_imm_hash_idx(a[0]);
            if (mi == 0 || mi >= ar.maps.size())
                return a.size() >= 3 ? a[2] : make_void();
            const auto head = ar.maps[mi];
            EvalValue out{};
            const auto h = eval_hash_key_hash(a[1], string_heap);
            if (imm_lookup(ar, head.root, h, a[1], string_heap, out))
                return out;
            return a.size() >= 3 ? a[2] : make_void();
        },
        pure_general(2, "(immutable-hash any [any]) -> any", "Persistent lookup."));
    register_prim(
        add, ev, "ihash-has-key?",
        [&string_heap](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_imm_hash(a[0]))
                return make_bool(false);
            auto& ar = imm_arena();
            std::scoped_lock lk(ar.mtx);
            const auto mi = as_imm_hash_idx(a[0]);
            if (mi == 0 || mi >= ar.maps.size())
                return make_bool(false);
            EvalValue out{};
            const auto h = eval_hash_key_hash(a[1], string_heap);
            return make_bool(imm_lookup(ar, ar.maps[mi].root, h, a[1], string_heap, out));
        },
        pure_general(2, "(immutable-hash any) -> bool", "True if the key is present."));
    register_prim(
        add, ev, "ihash-count",
        [](std::span<const EvalValue> a) {
            if (a.empty() || !is_imm_hash(a[0]))
                return make_int(0);
            auto& ar = imm_arena();
            std::scoped_lock lk(ar.mtx);
            const auto mi = as_imm_hash_idx(a[0]);
            if (mi == 0 || mi >= ar.maps.size())
                return make_int(0);
            return make_int(static_cast<std::int64_t>(ar.maps[mi].count));
        },
        pure_general(1, "(immutable-hash) -> int", "Number of entries (O(1))."));
    register_prim(
        add, ev, "ihash-keys",
        [&pairs](std::span<const EvalValue> a) {
            if (a.empty() || !is_imm_hash(a[0]))
                return make_void();
            auto& ar = imm_arena();
            std::scoped_lock lk(ar.mtx);
            const auto mi = as_imm_hash_idx(a[0]);
            if (mi == 0 || mi >= ar.maps.size())
                return make_void();
            std::vector<EvalValue> keys;
            imm_collect(ar, ar.maps[mi].root, keys);
            EvalValue result = make_void();
            for (auto it = keys.rbegin(); it != keys.rend(); ++it) {
                auto pid = pairs.size();
                pairs.push_back({*it, result});
                result = make_pair(pid);
            }
            return result;
        },
        pure_general(1, "(immutable-hash) -> list", "Keys of a persistent map."));
    // Issue #278 follow-up #3: (hash->alist hash) — return the
    // hash as a list of (key . value) pairs in arbitrary order.
    // Pairs Aura's existing hash API (which has hash-ref /
    // hash-set / hash-keys / hash-values but no enumeration
    // primitive) with a way to iterate. Common use case: AI
    // agent wants to render a mutation-log:summary hash as a
    // string by iterating the alist.
    register_prim(
        add, ev, "hash->alist",
        [&ev, &pairs](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_hash(a[0]))
                return make_void();
            const std::scoped_lock hlock(ev.hash_tables_mutex());
            auto hidx = as_hash_idx(a[0]);
            if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                return make_void();
            // Issue #4429: deny before any (key . value) cons is built.
            if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                       "hash->alist"))
                return make_void();
            auto* ht = g_hash_tables[hidx];
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            EvalValue result = make_void();
            // Walk in reverse so the resulting alist is in
            // insertion / hash order.
            // Issue #1398 contract: hash->alist returns BY VALUE — each
            // (key . value) cons cell is built from freshly-constructed
            // EvalValue copies, so the returned alist is independent of the
            // hash table's internal storage. Safe to mutate the hash
            // afterward. Verified by tests/test_hash_iter_invalidation.cpp.
            for (std::size_t i = ht->capacity; i > 0; --i) {
                // Issue #4612: a deleted slot (tombstone) is not a key.
                if (::aura::compiler::hash::hash_slot_is_live(meta[i - 1])) {
                    // Build (key . value) cons cell.
                    auto kv_pid = pairs.size();
                    pairs.push_back({EvalValue{keys[i - 1]}, EvalValue{vals[i - 1]}});
                    ev.note_inrange_pair_mint(kv_pid); // Issue #4431
                    // Prepend to the result list.
                    auto list_pid = pairs.size();
                    pairs.push_back({make_pair(kv_pid), result});
                    ev.note_inrange_pair_mint(list_pid); // Issue #4431
                    result = make_pair(list_pid);
                }
            }
            return result;
        },
        pure_general(1, "(hash) -> list", "Convert a hash to an association list."));
    register_prim(
        add, ev, "hash-remove!",
        [&ev, &string_heap, &pairs, &vector_heap](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_hash(a[0]))
                return make_void();
            auto hidx = as_hash_idx(a[0]);
            const std::scoped_lock hlock(aura_hash_shard_mutex(hidx));
            if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                return make_void();
            // Issue #4110 / #4296: armed + foreign stamp → #f WITHOUT the
            // tombstone write. Caller/face are the executing evaluator.
            if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                       "hash-remove!"))
                return make_bool(false);
            auto* ht = g_hash_tables[hidx];
            // Issue #4612: probe by hash (open addressing) -- finding the
            // key used to scan every slot of the table.
            const auto kh = eval_hash_key_hash(a[1], string_heap);
            const auto slot = eval_hash_probe(ht, kh, a[1], string_heap, &pairs, &vector_heap, &ev,
                                              "hash-remove!");
            if (slot == kNoHashSlot)
                return make_bool(false);
            // Issue #4612: tombstone, NOT an empty slot. An empty slot
            // ends the probe chain and would hide the keys that were
            // displaced past the hole.
            const auto barrier = aura_gc_barrier_load();
            if ((barrier & kAuraGcBarrierSatb) != 0) {
                ev.gc_satb_write_slow(EvalValue{ht->keys()[slot]});
                ev.gc_satb_write_slow(EvalValue{ht->values()[slot]});
            }
            ht->metadata()[slot] = ::aura::compiler::hash::kTombstoneSlot;
            ht->size--;
            ht->tombstones()++;
            // Issue #6126: purge accumulated tombstones via same-capacity rehash
            // so bulk-delete followed by pure lookups never scans long tombstone chains.
            const auto used = ht->size + ht->tombstones();
            if (ht->tombstones() * 2 > ht->capacity || used * 10 > ht->capacity * 7) {
                const auto new_cap =
                    (ht->size * 10 > ht->capacity * 7) ? (ht->capacity * 2) : ht->capacity;
                if (flat_hash_rehash_eval(ht, new_cap, string_heap,
                                          /*destroy_old=*/false)) {
                    g_hash_tables[hidx] = ht;
                }
            }
            return make_bool(true);
        },
        mutate_general(2, "(hash any) -> bool", "Remove a key from a hash."));
}
namespace {
    // ── Issue #5723: Native Aho-Corasick & f32/f64 batch vector top-k ────────
    [[nodiscard]] bool hot_as_double(const EvalValue& v, double& out) noexcept {
        if (is_int(v)) {
            out = static_cast<double>(as_int(v));
            return true;
        }
        if (is_float(v)) {
            out = as_float(v);
            return true;
        }
        return false;
    }
    [[nodiscard]] std::string hot_sym_or_str(const EvalValue& v, Evaluator& ev,
                                             const ::aura::compiler::LockedStringHeap& sh) {
        if (is_string(v)) {
            const auto idx = as_string_idx(v);
            if (idx < sh.size())
                return sh[idx];
        }
        if (types::is_symbol(v)) {
            const auto sidx = types::as_symbol_idx(v);
            const auto syms = ev.symbol_table_snapshot();
            if (sidx < syms.size())
                return syms[sidx];
        }
        return {};
    }
    [[nodiscard]] std::uint32_t
    hot_parse_ac_flag_atom(const EvalValue& v, Evaluator& ev,
                           const ::aura::compiler::LockedStringHeap& sh) {
        const std::string s = hot_sym_or_str(v, ev, sh);
        if (s == "case-fold" || s == ":case-fold")
            return AURA_AC_FLAG_CASE_FOLD;
        if (s == "fullwidth" || s == ":fullwidth" || s == "width-fold")
            return AURA_AC_FLAG_FULLWIDTH;
        return 0u;
    }
    [[nodiscard]] std::uint32_t hot_parse_ac_flags(const EvalValue& v, Evaluator& ev,
                                                   const PairHeap& pairs,
                                                   const ::aura::compiler::LockedStringHeap& sh,
                                                   const std::vector<EvalVector>& vh) {
        if (is_int(v))
            return static_cast<std::uint32_t>(as_int(v));
        std::uint32_t flags = 0u;
        if (is_pair(v)) {
            EvalValue cur = v;
            while (is_pair(cur)) {
                const auto pid = as_pair_idx(cur);
                if (pid >= pairs.size())
                    break;
                flags |= hot_parse_ac_flag_atom(pairs.load_car(PairSlotId::from_size(pid)), ev, sh);
                cur = pairs.load_cdr(PairSlotId::from_size(pid));
            }
            return flags;
        }
        if (is_vector(v)) {
            const auto vid = as_vector_idx(v);
            if (vid < vh.size()) {
                for (const auto& item : vh[vid])
                    flags |= hot_parse_ac_flag_atom(item, ev, sh);
            }
            return flags;
        }
        if (is_hash(v)) {
            const std::scoped_lock registry_lock(ev.hash_tables_mutex());
            const auto hidx = as_hash_idx(v);
            if (hidx < g_hash_tables.size() && g_hash_tables[hidx]) {
                auto* ht = g_hash_tables[hidx];
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                for (std::size_t i = 0; i < ht->capacity; ++i) {
                    if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                        continue;
                    const EvalValue val{vals[i]};
                    if (is_bool(val) && !as_bool(val))
                        continue;
                    flags |= hot_parse_ac_flag_atom(EvalValue{keys[i]}, ev, sh);
                }
            }
            return flags;
        }
        return hot_parse_ac_flag_atom(v, ev, sh);
    }
    [[nodiscard]] int hot_parse_metric(const EvalValue& v, Evaluator& ev,
                                       const ::aura::compiler::LockedStringHeap& sh) {
        std::string s = hot_sym_or_str(v, ev, sh);
        if (!s.empty() && s.front() == ':')
            s.erase(s.begin());
        if (s == "dot")
            return AURA_METRIC_DOT;
        if (s == "l2")
            return AURA_METRIC_L2;
        if (s == "l2-sq")
            return AURA_METRIC_L2_SQ;
        return AURA_METRIC_COSINE;
    }
    [[nodiscard]] bool hot_extract_1d_f64(const EvalValue& v, const PairHeap& pairs,
                                          const std::vector<EvalVector>& vh,
                                          std::vector<double>& out) {
        out.clear();
        if (is_vector(v)) {
            const auto vid = as_vector_idx(v);
            if (vid >= vh.size() || vh[vid].empty())
                return false;
            out.reserve(vh[vid].size());
            for (const auto& e : vh[vid]) {
                double d = 0.0;
                if (!hot_as_double(e, d))
                    return false;
                out.push_back(d);
            }
            return true;
        }
        if (is_pair(v)) {
            EvalValue cur = v;
            while (is_pair(cur)) {
                const auto pid = as_pair_idx(cur);
                if (pid >= pairs.size())
                    return false;
                double d = 0.0;
                if (!hot_as_double(pairs.load_car(PairSlotId::from_size(pid)), d))
                    return false;
                out.push_back(d);
                cur = pairs.load_cdr(PairSlotId::from_size(pid));
            }
            return !out.empty();
        }
        return false;
    }
    [[nodiscard]] bool hot_extract_matrix_f64(const EvalValue& v, const PairHeap& pairs,
                                              const std::vector<EvalVector>& vh,
                                              std::vector<double>& out, std::size_t& out_rows,
                                              std::size_t& out_dim) {
        out.clear();
        out_rows = 0;
        out_dim = 0;
        std::vector<EvalValue> row_vals;
        if (is_vector(v)) {
            const auto vid = as_vector_idx(v);
            if (vid >= vh.size() || vh[vid].empty())
                return false;
            row_vals.assign(vh[vid].begin(), vh[vid].end());
        } else if (is_pair(v)) {
            EvalValue cur = v;
            while (is_pair(cur)) {
                const auto pid = as_pair_idx(cur);
                if (pid >= pairs.size())
                    return false;
                row_vals.push_back(pairs.load_car(PairSlotId::from_size(pid)));
                cur = pairs.load_cdr(PairSlotId::from_size(pid));
            }
            if (row_vals.empty())
                return false;
        } else {
            return false;
        }
        std::vector<double> tmp;
        if (!hot_extract_1d_f64(row_vals[0], pairs, vh, tmp) || tmp.empty())
            return false;
        const std::size_t dim = tmp.size();
        const std::size_t rows = row_vals.size();
        out.reserve(rows * dim);
        out.insert(out.end(), tmp.begin(), tmp.end());
        for (std::size_t r = 1; r < rows; ++r) {
            if (!hot_extract_1d_f64(row_vals[r], pairs, vh, tmp) || tmp.size() != dim)
                return false;
            out.insert(out.end(), tmp.begin(), tmp.end());
        }
        out_rows = rows;
        out_dim = dim;
        return true;
    }
    // Issue #5711: the numeric tower std/vector-math's reference code walks.
    // An int stays exact until a float joins (+ and * promote), and a fixnum
    // product or sum outside [-2^62, 2^62-1] is the same "integer overflow"
    // error + and * raise, so the native dot/axpy equal the reference result
    // bit for bit (same left-to-right order, no reassociation).
    struct HotNum {
        bool exact = true;
        std::int64_t i = 0;
        double d = 0.0;
    };
    enum class HotNumRc : std::uint8_t { Ok, NotNumber, Overflow };
    [[nodiscard]] HotNumRc hot_num_of(const EvalValue& v, HotNum& out) noexcept {
        if (is_int(v)) {
            out = HotNum{true, as_int(v), 0.0};
            return HotNumRc::Ok;
        }
        if (is_float(v)) {
            out = HotNum{false, 0, as_float(v)};
            return HotNumRc::Ok;
        }
        return HotNumRc::NotNumber;
    }
    [[nodiscard]] double hot_num_double(const HotNum& n) noexcept {
        return n.exact ? static_cast<double>(n.i) : n.d;
    }
    [[nodiscard]] HotNumRc hot_num_mul(const HotNum& a, const HotNum& b, HotNum& out) noexcept {
        if (a.exact && b.exact) {
            std::int64_t p = 0;
            if (__builtin_mul_overflow(a.i, b.i, &p) || !types::fits_fixnum(p))
                return HotNumRc::Overflow;
            out = HotNum{true, p, 0.0};
            return HotNumRc::Ok;
        }
        out = HotNum{false, 0, hot_num_double(a) * hot_num_double(b)};
        return HotNumRc::Ok;
    }
    [[nodiscard]] HotNumRc hot_num_add(const HotNum& a, const HotNum& b, HotNum& out) noexcept {
        if (a.exact && b.exact) {
            std::int64_t s = 0;
            if (__builtin_add_overflow(a.i, b.i, &s) || !types::fits_fixnum(s))
                return HotNumRc::Overflow;
            out = HotNum{true, s, 0.0};
            return HotNumRc::Ok;
        }
        out = HotNum{false, 0, hot_num_double(a) + hot_num_double(b)};
        return HotNumRc::Ok;
    }
    [[nodiscard]] EvalValue hot_num_value(const HotNum& n) noexcept {
        return n.exact ? make_int(n.i) : make_float(n.d);
    }
    // Elements of a vector (borrowed) or a proper list (copied into scratch).
    [[nodiscard]] bool hot_elems(const EvalValue& v, const PairHeap& pairs,
                                 const std::vector<EvalVector>& vh, std::vector<EvalValue>& scratch,
                                 std::span<const EvalValue>& out) {
        if (is_vector(v)) {
            const auto vid = as_vector_idx(v);
            if (vid >= vh.size())
                return false;
            out = std::span<const EvalValue>(vh[vid]);
            return true;
        }
        if (!is_pair(v))
            return false;
        scratch.clear();
        EvalValue cur = v;
        while (is_pair(cur)) {
            const auto pid = as_pair_idx(cur);
            if (pid >= pairs.size())
                return false;
            scratch.push_back(pairs.load_car(PairSlotId::from_size(pid)));
            cur = pairs.load_cdr(PairSlotId::from_size(pid));
        }
        out = std::span<const EvalValue>(scratch);
        return true;
    }
    // (dot a b) over the tower; Overflow and NotNumber are reported through rc.
    [[nodiscard]] HotNumRc hot_exact_dot(std::span<const EvalValue> xa,
                                         std::span<const EvalValue> xb, HotNum& acc) noexcept {
        acc = HotNum{};
        for (std::size_t i = 0; i < xa.size(); ++i) {
            HotNum x, y, p;
            if (hot_num_of(xa[i], x) != HotNumRc::Ok || hot_num_of(xb[i], y) != HotNumRc::Ok)
                return HotNumRc::NotNumber;
            if (!x.exact && !y.exact && !acc.exact) {
                acc.d += x.d * y.d; // the all-float steady state
                continue;
            }
            if (hot_num_mul(x, y, p) != HotNumRc::Ok || hot_num_add(acc, p, acc) != HotNumRc::Ok)
                return HotNumRc::Overflow;
        }
        return HotNumRc::Ok;
    }
    void register_hot_native_primitives(PrimRegistrar add, PairHeap& pairs,
                                        ::aura::compiler::LockedStringHeap& string_heap,
                                        std::vector<EvalVector>& vector_heap, Evaluator& ev) {
        // (ac:build patterns [flags ...]) -> handle:int | ()
        register_prim(
            add, ev, "ac:build",
            [&ev, &pairs, &string_heap, &vector_heap](std::span<const EvalValue> a) -> EvalValue {
                if (a.empty())
                    return make_void();
                std::uint32_t flags = 0u;
                for (std::size_t i = 1; i < a.size(); ++i)
                    flags |= hot_parse_ac_flags(a[i], ev, pairs, string_heap, vector_heap);
                std::vector<std::string> owned;
                if (is_vector(a[0])) {
                    const auto vid = as_vector_idx(a[0]);
                    if (vid >= vector_heap.size())
                        return make_void();
                    owned.reserve(vector_heap[vid].size());
                    for (const auto& item : vector_heap[vid]) {
                        if (is_string(item)) {
                            const auto sidx = as_string_idx(item);
                            owned.push_back(sidx < string_heap.size()
                                                ? std::string(string_heap.view_at(sidx))
                                                : std::string{});
                        } else {
                            owned.emplace_back();
                        }
                    }
                } else if (is_pair(a[0])) {
                    EvalValue cur = a[0];
                    while (is_pair(cur)) {
                        const auto pid = as_pair_idx(cur);
                        if (pid >= pairs.size())
                            break;
                        const auto hd = pairs.load_car(PairSlotId::from_size(pid));
                        if (is_string(hd)) {
                            const auto sidx = as_string_idx(hd);
                            owned.push_back(sidx < string_heap.size()
                                                ? std::string(string_heap.view_at(sidx))
                                                : std::string{});
                        } else {
                            owned.emplace_back();
                        }
                        cur = pairs.load_cdr(PairSlotId::from_size(pid));
                    }
                } else if (!is_void(a[0])) {
                    return make_void();
                }
                std::vector<const char*> ptrs;
                std::vector<std::size_t> lens;
                ptrs.reserve(owned.size());
                lens.reserve(owned.size());
                for (const auto& s : owned) {
                    ptrs.push_back(s.data());
                    lens.push_back(s.size());
                }
                const auto h = aura_ac_build(ptrs.data(), lens.data(), ptrs.size(), flags);
                return h > 0 ? make_int(h) : make_void();
            },
            pure_general(-1, "(patterns [flags ...]) -> int",
                         "Build an immutable Aho-Corasick multi-pattern matcher handle."));
        // (ac:find-all handle text) -> list of (pos . pattern-id)
        register_prim(
            add, ev, "ac:find-all",
            [&ev, &string_heap](std::span<const EvalValue> a) -> EvalValue {
                if (a.size() < 2 || !is_int(a[0]) || !is_string(a[1]))
                    return make_void();
                const auto sidx = as_string_idx(a[1]);
                if (sidx >= string_heap.size())
                    return make_void();
                const std::string text = string_heap[sidx];
                AuraAcMatch* matches = nullptr;
                std::size_t mcount = 0;
                if (aura_ac_find_all(as_int(a[0]), text.data(), text.size(), &matches, &mcount) !=
                    0)
                    return make_void();
                EvalValue result = make_void();
                for (std::size_t i = mcount; i > 0; --i) {
                    const auto kv = ev.mint_pair(make_int(matches[i - 1].pos),
                                                 make_int(matches[i - 1].pat_id), false);
                    const auto node = ev.mint_pair(make_pair(kv), result, false);
                    result = make_pair(node);
                }
                aura_ac_free_matches(matches);
                return result;
            },
            pure_general(2, "(handle text) -> list",
                         "Find all Aho-Corasick matches as (codepoint-pos . pattern-id) pairs."));
        register_prim(
            add, ev, "ac:pattern-count",
            [](std::span<const EvalValue> a) -> EvalValue {
                if (a.empty() || !is_int(a[0]))
                    return make_void();
                const auto n = aura_ac_pattern_count(as_int(a[0]));
                return n >= 0 ? make_int(n) : make_void();
            },
            pure_general(1, "(handle) -> int", "Return pattern count in an Aho-Corasick handle."));
        register_prim(
            add, ev, "ac:release!",
            [](std::span<const EvalValue> a) -> EvalValue {
                if (a.empty() || !is_int(a[0]))
                    return make_bool(false);
                return make_bool(aura_ac_release(as_int(a[0])) != 0);
            },
            impure_general(1, "(handle) -> bool", "Release an Aho-Corasick handle."));
        // (vec:f32-pack v) / (vec:f64-pack v) -> handle:int
        auto pack_1d_fn = [&pairs, &vector_heap](bool is_f32) {
            return [&pairs, &vector_heap, is_f32](std::span<const EvalValue> a) -> EvalValue {
                if (a.empty())
                    return make_void();
                std::vector<double> buf;
                if (!hot_extract_1d_f64(a[0], pairs, vector_heap, buf))
                    return make_void();
                const auto h = is_f32 ? aura_vec_pack_f32_from_f64(buf.data(), 1, buf.size())
                                      : aura_vec_pack_f64(buf.data(), 1, buf.size());
                return h > 0 ? make_int(h) : make_void();
            };
        };
        register_prim(add, ev, "vec:f32-pack", pack_1d_fn(true),
                      pure_general(1, "(vec) -> int", "Pack a numeric vector into an f32 handle."));
        register_prim(add, ev, "vec:f64-pack", pack_1d_fn(false),
                      pure_general(1, "(vec) -> int", "Pack a numeric vector into an f64 handle."));
        // (vec:f32-matrix rows-or-nested ...) / (vec:f64-matrix ...) -> handle:int
        auto pack_mat_fn = [&pairs, &vector_heap](bool is_f32) {
            return [&pairs, &vector_heap, is_f32](std::span<const EvalValue> a) -> EvalValue {
                if (a.empty())
                    return make_void();
                std::vector<double> mat;
                std::size_t rows = 0, dim = 0;
                if (a.size() >= 3 && is_int(a[0]) && is_int(a[1])) {
                    const auto r = as_int(a[0]);
                    const auto d = as_int(a[1]);
                    if (r <= 0 || d <= 0 || !hot_extract_1d_f64(a[2], pairs, vector_heap, mat) ||
                        mat.size() != static_cast<std::size_t>(r) * static_cast<std::size_t>(d))
                        return make_void();
                    rows = static_cast<std::size_t>(r);
                    dim = static_cast<std::size_t>(d);
                } else if (!hot_extract_matrix_f64(a[0], pairs, vector_heap, mat, rows, dim)) {
                    return make_void();
                }
                const auto h = is_f32 ? aura_vec_pack_f32_from_f64(mat.data(), rows, dim)
                                      : aura_vec_pack_f64(mat.data(), rows, dim);
                return h > 0 ? make_int(h) : make_void();
            };
        };
        register_prim(add, ev, "vec:f32-matrix", pack_mat_fn(true),
                      pure_general(-1, "(matrix | rows dim flat) -> int",
                                   "Pack a numeric matrix into a contiguous f32 handle."));
        register_prim(add, ev, "vec:f64-matrix", pack_mat_fn(false),
                      pure_general(-1, "(matrix | rows dim flat) -> int",
                                   "Pack a numeric matrix into a contiguous f64 handle."));
        // (vec:top-k query corpus k [metric]) -> list of (index . score)
        register_prim(
            add, ev, "vec:top-k",
            [&ev, &pairs, &string_heap, &vector_heap](std::span<const EvalValue> a) -> EvalValue {
                if (a.size() < 3 || !is_int(a[2]))
                    return make_void();
                const auto k_raw = as_int(a[2]);
                if (k_raw <= 0)
                    return make_void();
                const auto k = static_cast<std::size_t>(k_raw);
                const int metric =
                    a.size() >= 4 ? hot_parse_metric(a[3], ev, string_heap) : AURA_METRIC_COSINE;
                std::int64_t corpus_h = 0;
                bool temp_corpus = false;
                if (is_int(a[1])) {
                    corpus_h = as_int(a[1]);
                } else {
                    std::vector<double> mat;
                    std::size_t rows = 0, dim = 0;
                    if (!hot_extract_matrix_f64(a[1], pairs, vector_heap, mat, rows, dim))
                        return make_void();
                    corpus_h = aura_vec_pack_f64(mat.data(), rows, dim);
                    if (corpus_h <= 0)
                        return make_void();
                    temp_corpus = true;
                }
                std::size_t c_rows = 0, c_dim = 0;
                if (!aura_vec_info(corpus_h, nullptr, &c_rows, &c_dim)) {
                    if (temp_corpus)
                        aura_vec_release(corpus_h);
                    return make_void();
                }
                const std::size_t keep = std::min(k, c_rows);
                std::vector<AuraTopKItem> items(keep > 0 ? keep : 1);
                std::size_t out_n = 0;
                int rc = -1;
                if (is_int(a[0])) {
                    rc = aura_vec_topk_handles(as_int(a[0]), corpus_h, keep, metric, items.data(),
                                               &out_n);
                } else {
                    std::vector<double> qbuf;
                    if (hot_extract_1d_f64(a[0], pairs, vector_heap, qbuf)) {
                        rc = aura_vec_topk_query_f64(qbuf.data(), qbuf.size(), corpus_h, keep,
                                                     metric, items.data(), &out_n);
                    }
                }
                if (temp_corpus)
                    aura_vec_release(corpus_h);
                if (rc != 0)
                    return make_void();
                EvalValue result = make_void();
                for (std::size_t i = out_n; i > 0; --i) {
                    const auto kv = ev.mint_pair(make_int(items[i - 1].index),
                                                 make_float(items[i - 1].score), false);
                    const auto node = ev.mint_pair(make_pair(kv), result, false);
                    result = make_pair(node);
                }
                return result;
            },
            pure_general(-1, "(query corpus k [metric]) -> list",
                         "Batch f32/f64 top-k nearest search (cosine, dot, l2, l2-sq)."));
        auto pair_metric_fn = [&pairs, &vector_heap](int metric) {
            return [&pairs, &vector_heap, metric](std::span<const EvalValue> a) -> EvalValue {
                if (a.size() < 2)
                    return make_void();
                if (is_int(a[0]) && is_int(a[1])) {
                    double val = 0.0;
                    if (aura_vec_pair_metric_handles(as_int(a[0]), as_int(a[1]), metric, &val) != 0)
                        return make_void();
                    return make_float(val);
                }
                std::vector<double> va, vb;
                if (!hot_extract_1d_f64(a[0], pairs, vector_heap, va) ||
                    !hot_extract_1d_f64(a[1], pairs, vector_heap, vb) || va.size() != vb.size())
                    return make_void();
                return make_float(
                    aura_vec_pair_metric_f64(va.data(), vb.data(), va.size(), metric));
            };
        };
        register_prim(add, ev, "vec:cosine", pair_metric_fn(AURA_METRIC_COSINE),
                      pure_general(2, "(a b) -> float", "Cosine similarity between two vectors."));
        register_prim(
            add, ev, "vec:l2", pair_metric_fn(AURA_METRIC_L2),
            pure_general(2, "(a b) -> float", "Euclidean L2 distance between two vectors."));
        // Issue #5711: native dot / norm / axpy. std/vector-math binds its
        // public names to these and keeps vec:dot-ref / vec:norm-ref /
        // vec:axpy-ref as the pure-Aura reference for differential tests.
        register_prim(
            add, ev, "vec:dot",
            [&ev, &pairs, &vector_heap](std::span<const EvalValue> a) -> EvalValue {
                if (a.size() < 2)
                    return make_void();
                if (is_int(a[0]) && is_int(a[1])) {
                    double val = 0.0;
                    if (aura_vec_pair_metric_handles(as_int(a[0]), as_int(a[1]), AURA_METRIC_DOT,
                                                     &val) != 0)
                        return make_void();
                    return make_float(val);
                }
                std::vector<EvalValue> sa, sb;
                std::span<const EvalValue> xa, xb;
                if (!hot_elems(a[0], pairs, vector_heap, sa, xa) ||
                    !hot_elems(a[1], pairs, vector_heap, sb, xb) || xa.size() != xb.size())
                    return make_void();
                HotNum acc;
                switch (hot_exact_dot(xa, xb, acc)) {
                    case HotNumRc::Ok:
                        return hot_num_value(acc);
                    case HotNumRc::Overflow:
                        return ev.make_fixnum_overflow_error();
                    case HotNumRc::NotNumber:
                        break;
                }
                return make_void();
            },
            pure_general(2, "(a b) -> number",
                         "Dot product of two numeric vectors (exact for ints) or two packed "
                         "handles."));
        register_prim(
            add, ev, "vec:norm",
            [&ev, &pairs, &vector_heap](std::span<const EvalValue> a) -> EvalValue {
                if (a.empty())
                    return make_void();
                if (is_int(a[0])) {
                    double val = 0.0;
                    if (aura_vec_pair_metric_handles(as_int(a[0]), as_int(a[0]), AURA_METRIC_DOT,
                                                     &val) != 0)
                        return make_void();
                    return make_float(std::sqrt(val));
                }
                std::vector<EvalValue> sv;
                std::span<const EvalValue> xv;
                if (!hot_elems(a[0], pairs, vector_heap, sv, xv))
                    return make_void();
                HotNum acc;
                switch (hot_exact_dot(xv, xv, acc)) {
                    case HotNumRc::Ok:
                        return make_float(std::sqrt(hot_num_double(acc)));
                    case HotNumRc::Overflow:
                        return ev.make_fixnum_overflow_error();
                    case HotNumRc::NotNumber:
                        break;
                }
                return make_void();
            },
            pure_general(1, "(v) -> float",
                         "Euclidean norm of a numeric vector or a packed handle."));
        register_prim(
            add, ev, "vec:axpy",
            [&ev, &pairs, &vector_heap](std::span<const EvalValue> a) -> EvalValue {
                HotNum alpha;
                if (a.size() < 3 || hot_num_of(a[0], alpha) != HotNumRc::Ok)
                    return make_void();
                std::vector<EvalValue> sx, sy;
                std::span<const EvalValue> xx, xy;
                if (!hot_elems(a[1], pairs, vector_heap, sx, xx) ||
                    !hot_elems(a[2], pairs, vector_heap, sy, xy) || xx.size() != xy.size())
                    return make_void();
                std::vector<EvalValue> out;
                out.reserve(xx.size());
                for (std::size_t i = 0; i < xx.size(); ++i) {
                    HotNum x, y, p;
                    if (hot_num_of(xx[i], x) != HotNumRc::Ok ||
                        hot_num_of(xy[i], y) != HotNumRc::Ok)
                        return make_void();
                    if (hot_num_mul(alpha, x, p) != HotNumRc::Ok ||
                        hot_num_add(p, y, p) != HotNumRc::Ok)
                        return ev.make_fixnum_overflow_error();
                    out.push_back(hot_num_value(p));
                }
                // The spans above borrow vector_heap; minting may grow it, so
                // nothing reads them past this point.
                const auto idx = ev.mint_vector(std::move(out), /*check_quota=*/true);
                if (idx == Evaluator::kFileHeapMintDenied)
                    return make_void();
                return make_vector(idx);
            },
            pure_general(3, "(alpha x y) -> vector",
                         "New vector alpha*x + y over two numeric vectors (exact for ints)."));
        register_prim(
            add, ev, "vec:release!",
            [](std::span<const EvalValue> a) -> EvalValue {
                if (a.empty() || !is_int(a[0]))
                    return make_bool(false);
                return make_bool(aura_vec_release(as_int(a[0])) != 0);
            },
            impure_general(1, "(handle) -> bool", "Release a packed vector/matrix handle."));
    }
} // namespace
void register_vector_and_hash_primitives(PrimRegistrar add, PairHeap& pairs,
                                         ::aura::compiler::LockedStringHeap& string_heap,
                                         std::vector<EvalValue>& error_values,
                                         std::vector<EvalVector>& vector_heap,
                                         std::atomic<std::uint64_t>* primitive_error_counter,
                                         Evaluator& ev) {
    RegSplitParts::register_vector_core_primitives(add, pairs, string_heap, error_values,
                                                   vector_heap, primitive_error_counter, ev);
    RegSplitParts::register_vector_seq_primitives(add, pairs, string_heap, error_values,
                                                  vector_heap, primitive_error_counter, ev);
    RegSplitParts::register_vector_mutate_primitives(add, pairs, string_heap, error_values,
                                                     vector_heap, primitive_error_counter, ev);
    RegSplitParts::register_hash_basic_primitives(add, pairs, string_heap, error_values,
                                                  vector_heap, primitive_error_counter, ev);
    RegSplitParts::register_hash_mutate_primitives(add, pairs, string_heap, error_values,
                                                   vector_heap, primitive_error_counter, ev);
    register_hot_native_primitives(add, pairs, string_heap, vector_heap, ev);
}
} // namespace aura::compiler::primitives_detail