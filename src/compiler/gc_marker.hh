#include "core/scale_constants.hh"
// gc_marker.hh — Issue #6138: GC marking module interface + hot mark helpers.
//
// The marking engine (FileModeMarkContext, bit-tag dispatch helpers, closure
// registry traversal, work-packet parallel mark) lives here so evaluator_gc.cpp
// and gc_marker.cpp share one zero-overhead implementation. Hot per-value mark
// helpers stay inline (no virtual dispatch, no std::function); non-hot full
// collection / parallel mark definitions live in gc_marker.cpp.
//
// Include in the aura.compiler.evaluator module purview AFTER the GMF
// includes and `import std;` (the header uses GcMarkArray / PairHeap /
// Evaluator::FileModeReclaimView / types::EvalValue from scope).
#ifndef AURA_COMPILER_GC_MARKER_HH
#define AURA_COMPILER_GC_MARKER_HH

extern "C" {
void aura_pair_roots_scan_all(void (*cb)(std::int64_t, void*), void* ud);
std::uint64_t aura_pair_jit_base();
void aura_collect_pending_body_closures(const void* evaluator,
                                        std::vector<std::uint64_t>& out) noexcept;
}

[[nodiscard]] bool should_prune_closure_stamps_gc() noexcept;

namespace aura::compiler {

using types::EvalValue;
// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_error_idx;
using types::as_float;
using types::as_float_idx;
using types::as_hash_idx;
using types::as_int;
using types::as_opaque_idx;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_opaque;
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
using types::opaque_generation_of;
using types::opaque_slot_index;

// Issue #5535/#6013: mark-observability counters shared with evaluator_gc.cpp.
extern std::atomic<std::uint64_t> g_aura_gc_closure_mark_visits;
extern std::atomic<std::uint64_t> g_aura_gc_channel_backlog_bytes;

// Issue #5740: runtime config helpers (defined in evaluator_gc.cpp).
[[nodiscard]] bool gc_tlab_enabled() noexcept;
[[nodiscard]] bool gc_concurrent_mark_enabled() noexcept;
[[nodiscard]] std::size_t gc_satb_max_entries() noexcept;

inline void scan_jit_and_raii_roots(void (*cb)(std::int64_t, void*), void* ud) {
    aura_pair_roots_scan_all(cb, ud);
    gc_roots::GlobalRootSlotRegistry::instance().scan_all(cb, ud);
}

// Issue #5292: slots the mark scanned that no live value names. The free
// list keeps the high-water, and the seen_* vectors are sized to it.
inline std::size_t reclaim_dead_slots(const std::size_t high_water, const std::size_t live) noexcept
    post(r : r <= high_water) {
    return high_water > live ? high_water - live : 0;
}

// Issue #4474/#4525: burst-doubling gate for the reclaim window trigger.
[[nodiscard]] std::uint64_t mints_for_burst_double(std::uint64_t mints_since_mark,
                                                   std::size_t dead_pairs,
                                                   std::size_t dead_high_water) noexcept;

// Issue #5740: parallel WorkPacket pair-chain pre-mark for large heaps.
// Issue #5739 follow-up: deadline_us (0 = unbounded) lets the incremental
// slice stop the parallel pre-mark when the pause budget is spent; the
// unprocessed packets go back on the work list for the serial loop.
std::uint64_t parallel_mark_pair_packets(std::vector<EvalValue>& work, const PairHeap& pairs,
                                         const CellHeap& cells, const std::vector<EvalVector>& vecs,
                                         GcMarkArray& seen_pair, GcMarkArray& seen_ev_cell,
                                         GcMarkArray& seen_vec, GcMarkArray& seen_string,
                                         GcMarkArray& seen_float, GcMarkArray* seen_jit_string,
                                         std::uint64_t jit_base, std::size_t& out_marked_count,
                                         std::uint64_t deadline_us = 0,
                                         std::atomic<bool>* out_budget_hit = nullptr)
    pre(out_budget_hit == nullptr || deadline_us != 0);

// ── Channel ids reached through queues (Issue #4854) ───────────────────────
// Issue #4854: channel ids are tagged (channel_id.hh). A fixnum equal to a
// live id is a real reference; collect those during the mark so the sweep
// retains the channel. Ints reachable only through pairs/vectors/hashes are
// seen too because the mark pushes every child value onto `work`.
inline void note_channel_id(EvalValue v, std::unordered_set<std::int64_t>& live) {
    if (!is_int(v))
        return;
    const auto id = as_int(v);
    std::size_t slot = 0;
    if (channel_id::decode(id, slot))
        live.insert(id);
}

// Issue #4854: a channel id delivered through a channel is still a
// reference. `kImmediate` carries the raw EvalValue word; a deep-copied
// list/vector/hash datum encodes each immediate as 'I' + u64 raw. A false
// positive here can only over-retain for one collection.
bool note_message_channel_ids(const ChannelMessage& msg, std::unordered_set<std::int64_t>& live,
                              std::vector<std::int64_t>* found = nullptr);

// Issue #5535: a stable queue is not byte-scanned again. The memo lives
// beside Channel so evaluator.ixx stays untouched. Key is the Channel
// address (ChannelView::key on the cooperative path, &ch on the direct
// path). Lock order is the channel mutex, THEN this mutex — both here and
// at aura_channel_note_queue_mutated. Never the other way around.
struct ChannelQueueMemo {
    std::uint64_t mutation_gen = 0;
    std::uint64_t scanned_gen = 0;
    bool ever_scanned = false;
    std::vector<std::int64_t> nested_ids;
};
extern std::mutex g_channel_queue_memo_mu;
extern std::unordered_map<const void*, ChannelQueueMemo> g_channel_queue_memo;

// Issue #4854: release channel slots whose tagged id was not reached by the
// mark and which no C++ operation currently holds. The `snapshot` (slot ->
// Channel*) is taken before the mark: a slot closed and recycled during the
// mark names a different object and is kept. Queue contents are closed over
// first so a channel reachable only from another channel's backlog survives.
// Returns the number of slots released; the objects are destroyed after the
// channel registry lock drops.
template <class ChannelVec, class FreeVec, class Mutex>
std::size_t sweep_unreachable_channels(ChannelVec& channels, FreeVec& free_slots, Mutex& mu,
                                       const std::vector<const void*>& snapshot,
                                       std::unordered_set<std::int64_t> live) {
    std::vector<typename ChannelVec::value_type> dying;
    {
        std::scoped_lock<std::mutex> lk(mu);
        const std::size_t n = std::min(snapshot.size(), channels.size());
        // A channel whose queue generation was already consumed this sweep
        // is not walked again. A nested id discovered later still enqueues
        // that slot, because it was not in `scanned` yet.
        std::unordered_set<const void*> scanned;
        bool changed = true;
        while (changed) {
            changed = false;
            for (std::size_t i = 0; i < n; ++i) {
                if (!channels[i] || channels[i].get() != snapshot[i])
                    continue;
                if (!live.contains(channel_id::encode(i)))
                    continue;
                const void* key = channels[i].get();
                if (!scanned.insert(key).second)
                    continue;
                auto& ch = *channels[i];
                std::scoped_lock<std::mutex> qlk(ch.mtx);
                bool replayed = false;
                {
                    std::scoped_lock<std::mutex> ml(g_channel_queue_memo_mu);
                    const auto it = g_channel_queue_memo.find(key);
                    if (it != g_channel_queue_memo.end() && it->second.ever_scanned &&
                        it->second.scanned_gen == it->second.mutation_gen) {
                        for (const auto id : it->second.nested_ids) {
                            if (live.insert(id).second)
                                changed = true;
                        }
                        replayed = true;
                    }
                }
                if (replayed)
                    continue;
                std::vector<std::int64_t> found;
                for (const auto& msg : ch.queue)
                    changed |= note_message_channel_ids(msg, live, &found);
                {
                    // ch.mtx is still held, so a send cannot bump the
                    // generation between the walk and this store.
                    std::scoped_lock<std::mutex> ml(g_channel_queue_memo_mu);
                    auto& memo = g_channel_queue_memo[key];
                    memo.nested_ids = std::move(found);
                    memo.scanned_gen = memo.mutation_gen;
                    memo.ever_scanned = true;
                }
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            auto& slot = channels[i];
            if (!slot || slot.get() != snapshot[i])
                continue; // closed or recycled after the snapshot
            if (live.contains(channel_id::encode(i)))
                continue;
            {
                std::scoped_lock<std::mutex> qlk(slot->mtx);
                if (!slot->queue.empty() || slot->waiting_receivers != 0)
                    continue; // still in use, not settled
            }
            if (slot.use_count() > 1)
                continue; // an in-flight primitive still holds the channel
            {
                // Drop the memo before the shared_ptr moves into `dying`.
                // A recycled address must not see the previous generation.
                const std::scoped_lock qlk(slot->mtx, g_channel_queue_memo_mu);
                g_channel_queue_memo.erase(slot.get());
            }
            free_slots.push_back(i);
            dying.push_back(std::move(slot));
        }
    }
    return dying.size(); // Channel dtors run here, outside the registry lock
}

// ── Marking engine (Issue #5433 / #5737 / #6134) ───────────────────────────
// Issue #5433: the mark is called once per live value. Its state used to
// travel as 20 separate arguments, which the compiler spilled and rebuilt
// at every call (about 20% of reclaim self time in the live runner). One
// context reference keeps the hot loop to a single argument.
struct FileModeMarkContext {
    std::vector<EvalValue>& work;
    GcMarkArray& seen_pair;
    // Issue #5518 phase 2: pair ids >= pairs_.size() live in the shared
    // g_pair_slots table (JIT cons). Marked in their own bitmap so the sweep
    // can tell a reachable JIT pair from a dropped one.
    GcMarkArray& seen_jit_pair;
    GcMarkArray& seen_vec;
    GcMarkArray& seen_hash;
    GcMarkArray& seen_ev_cell;
    GcMarkArray& seen_err;
    std::unordered_set<std::uint64_t>& seen_ir;
    std::unordered_set<std::uint64_t>& live_tw;
    const Evaluator::FileModeReclaimView& view;
    const PairHeap& pairs;
    const std::vector<EvalVector>& vector_heap;
    const CellHeap& cells;
    const std::vector<EvalValue>& error_values;
    GcMarkArray& seen_opaque;
    std::span<const std::uint32_t> opaque_gen;
    GcMarkArray& seen_string;
    GcMarkArray& seen_float;
    std::unordered_set<std::int64_t>& live_channel_ids;
    // Issue #5535: ids that became live during this mark.
    std::vector<std::uint64_t>* pending_closures = nullptr;
    // Issue #5737 / #5740: cached raw pointers & out-of-band layout arrays for
    // single-step bit-tag dispatch, inline cdr tail-chasing, and O(1) NoPointers skip.
    FastMarkView seen_pair_v{};
    FastMarkView seen_string_v{};
    FastMarkView seen_float_v{};
    // Issue #6013: JIT string pool mark bitmap (JIT roots and JIT pair slots
    // use the separate g_string_pool index space).
    GcMarkArray* seen_jit_string = nullptr;
    FastMarkView seen_jit_string_v{};
    FastMarkView seen_vec_v{};
    const std::uint8_t* vector_layout_ptr = nullptr;
    std::size_t vector_layout_n = 0;
    std::uint64_t jit_base = 0;
    std::uint64_t nopointers_vecs_skipped = 0;
    std::uint64_t nopointers_hashes_skipped = 0;
    std::uint64_t immkey_hashes_scanned = 0;
    std::uint64_t pair_chain_fast_marked = 0;
    // Issue #5744: 1 on full cycles, 2 on sticky minor cycles (so minor sweep
    // distinguishes newly surviving young objects from pre-existing old=1 ones
    // without touching old cache lines).
    Mark mark_val = Mark::Old;
    // Issue #5736: AURA_GC_VERIFY shared -> private edge detection. Null
    // unless the verify bit is armed, so the default mark loop is unchanged.
    std::atomic<std::uint64_t>* verify_counter = nullptr;
    const PairHeap* pair_owner = nullptr;
    const std::vector<std::uint64_t>* vec_owner = nullptr;
    const CellHeap* cell_owner = nullptr;
    const std::vector<std::uint64_t>* string_owner = nullptr;

    void init_fast_ptrs(const std::vector<std::uint8_t>& vec_layout) noexcept;
};

// Issue #5736 (AURA_GC_VERIFY): report a heap reference that points into an L1
// (arena/fiber-private) slot from a shared object. That edge is exactly a write
// path that skipped escape promotion; the arena will free the slot on exit and
// leave the shared object pointing at a dead id. Verify mode only.
static inline void gc_verify_owned_child(const EvalValue v, FileModeMarkContext& ctx,
                                         const char* parent_kind) noexcept {
    if (ctx.verify_counter == nullptr)
        return;
    const std::int64_t raw = v.val;
    if ((raw & 1) == 0)
        return;
    const auto u = static_cast<std::uint64_t>(raw);
    const char* child_kind = nullptr;
    bool owned = false;
    if ((raw & 3) == 3) {
        if ((raw & ::aura::scale::kMaskFF) !=
            static_cast<std::int64_t>(aura::compiler::types::kStringLow8))
            return;
        const auto idx = static_cast<std::size_t>(u >> 8);
        owned = ctx.string_owner != nullptr && idx < ctx.string_owner->size() &&
                (*ctx.string_owner)[idx] != 0;
        child_kind = "string";
    } else {
        const auto rtype = (u >> 2) & 0xFULL;
        const auto idx = static_cast<std::size_t>(u >> 6);
        if (rtype == aura::compiler::types::RefPair) {
            owned = ctx.pair_owner != nullptr && ctx.pair_owner->owner_at(idx) != 0;
            child_kind = "pair";
        } else if (rtype == aura::compiler::types::RefVector) {
            owned = ctx.vec_owner != nullptr && idx < ctx.vec_owner->size() &&
                    (*ctx.vec_owner)[idx] != 0;
            child_kind = "vector";
        } else if (rtype == aura::compiler::types::RefCell) {
            owned = ctx.cell_owner != nullptr && ctx.cell_owner->owner_at(idx) != 0;
            child_kind = "cell";
        }
    }
    if (!owned)
        return;
    const auto prev = ctx.verify_counter->fetch_add(1, std::memory_order_relaxed);
    if (prev == 0)
        std::fprintf(stderr,
                     "AURA_GC_VERIFY: missed escape promotion: shared %s -> private %s slot "
                     "(the owning L1 frame will free it on exit)\n",
                     parent_kind, child_kind);
}

// Issue #5433 / #5737: single-step ABI-3 bit dispatch for child values.
// NoPointers leaves (strings, bytes, f64vectors, boxed floats, numeric/immediate
// vectors, fixnums, bools, symbols, void, primitives) are marked in place or
// skipped in O(1) without touching the gray worklist.
static inline void file_reclaim_mark_child(const EvalValue v, FileModeMarkContext& ctx) {
    const std::int64_t raw = v.val;
    if ((raw & 1) == 0) {
        if ((raw >> 1) >= aura::compiler::channel_id::kBase) [[unlikely]]
            note_channel_id(v, ctx.live_channel_ids);
        return;
    }
    if ((raw & 3) == 3) {
        const auto low8 = raw & ::aura::scale::kMaskFF;
        if (low8 == aura::compiler::types::kStringLow8) {
            const auto idx = static_cast<std::size_t>(static_cast<std::uint64_t>(raw) >> 8);
            if (ctx.seen_string_v.in_bounds(idx) && !ctx.seen_string_v.is_live(idx))
                ctx.seen_string_v.shade(idx, ctx.mark_val);
            // Issue #6013: JIT-mode evaluator containers can hold JIT-pool
            // string indexes; conservatively retain the same index in both pools.
            if (ctx.seen_jit_string_v.in_bounds(idx) && !ctx.seen_jit_string_v.is_live(idx))
                ctx.seen_jit_string_v.shade(idx, ctx.mark_val);
            return;
        }
        if (low8 == aura::compiler::types::kFloatLow8) {
            const auto idx = static_cast<std::size_t>(static_cast<std::uint64_t>(raw) >> 8);
            if (ctx.seen_float_v.in_bounds(idx) && !ctx.seen_float_v.is_live(idx))
                ctx.seen_float_v.shade(idx, ctx.mark_val);
            return;
        }
        return;
    }
    const auto u = static_cast<std::uint64_t>(raw);
    const auto rtype = (u >> 2) & 0xFULL;
    if (rtype == aura::compiler::types::RefVector) {
        const auto id = static_cast<std::size_t>(u >> 6);
        if (ctx.seen_vec_v.in_bounds(id)) {
            if (ctx.seen_vec_v.is_live(id))
                return;
            if (id < ctx.vector_layout_n &&
                ctx.vector_layout_ptr[id] == static_cast<std::uint8_t>(GcObjLayout::NoPointers)) {
                ctx.seen_vec_v.shade(id, ctx.mark_val);
                ++ctx.nopointers_vecs_skipped;
                return;
            }
            ctx.work.push_back(v);
        }
        return;
    }
    if (rtype == aura::compiler::types::RefPrimitive || rtype == aura::compiler::types::RefModule)
        return;
    ctx.work.push_back(v);
}

// Issue #6013: mark a value in the JIT value space. JIT frame root slots and
// JIT pair slots hold g_string_pool string indices; evaluator heaps hold the
// evaluator string_heap index space. JIT pair ids recurse in JIT space while
// any other heap object switches back to the normal evaluator-space mark.
static void file_reclaim_mark_jit_child(const EvalValue v, FileModeMarkContext& ctx) {
    const std::int64_t raw = v.val;
    if ((raw & 3) == 3) {
        if ((raw & ::aura::scale::kMaskFF) == aura::compiler::types::kStringLow8) {
            if (ctx.seen_jit_string_v.data() != nullptr) {
                const auto idx = static_cast<std::size_t>(static_cast<std::uint64_t>(raw) >> 8);
                if (ctx.seen_jit_string_v.in_bounds(idx) && !ctx.seen_jit_string_v.is_live(idx))
                    ctx.seen_jit_string_v.shade(idx, ctx.mark_val);
                if (ctx.seen_string_v.in_bounds(idx) && !ctx.seen_string_v.is_live(idx))
                    ctx.seen_string_v.shade(idx, ctx.mark_val);
            }
            return;
        }
        file_reclaim_mark_child(v, ctx);
        return;
    }
    if ((raw & 1) == 1) {
        const auto u = static_cast<std::uint64_t>(raw);
        if (((u >> 2) & 0xFULL) == aura::compiler::types::RefPair &&
            static_cast<std::size_t>(u >> 6) >= ctx.jit_base) {
            std::vector<EvalValue> jit_work;
            jit_work.push_back(v);
            while (!jit_work.empty()) {
                const EvalValue cur = jit_work.back();
                jit_work.pop_back();
                const auto cur_raw = cur.val;
                if ((cur_raw & 3) == 3) {
                    if ((cur_raw & ::aura::scale::kMaskFF) == aura::compiler::types::kStringLow8) {
                        if (ctx.seen_jit_string_v.data() != nullptr) {
                            const auto idx =
                                static_cast<std::size_t>(static_cast<std::uint64_t>(cur_raw) >> 8);
                            if (ctx.seen_jit_string_v.in_bounds(idx) &&
                                !ctx.seen_jit_string_v.is_live(idx))
                                ctx.seen_jit_string_v.shade(idx, ctx.mark_val);
                            if (ctx.seen_string_v.in_bounds(idx) && !ctx.seen_string_v.is_live(idx))
                                ctx.seen_string_v.shade(idx, ctx.mark_val);
                        }
                    } else {
                        file_reclaim_mark_child(cur, ctx);
                    }
                    continue;
                }
                if ((cur_raw & 1) == 1) {
                    const auto cur_u = static_cast<std::uint64_t>(cur_raw);
                    if (((cur_u >> 2) & 0xFULL) == aura::compiler::types::RefPair &&
                        static_cast<std::size_t>(cur_u >> 6) >= ctx.jit_base) {
                        const std::size_t jid = static_cast<std::size_t>(cur_u >> 6);
                        const std::size_t jx = jid - static_cast<std::size_t>(ctx.jit_base);
                        if (jx < ctx.seen_jit_pair.size() && ctx.seen_jit_pair.is_dead(jx)) {
                            ctx.seen_jit_pair.mark_old(jx, GcMarkStage::Marking);
                            PairSlot* slot = g_pair_slots[jid];
                            if (slot != nullptr) {
                                jit_work.push_back(EvalValue{slot->cdr});
                                jit_work.push_back(EvalValue{slot->car});
                            }
                        }
                        continue;
                    }
                }
                file_reclaim_mark_child(cur, ctx);
            }
            return;
        }
    }
    file_reclaim_mark_child(v, ctx);
}

// Issue #4459 / #5737: precise type-guided mark of one EvalValue.
// Uses direct ABI-3 bit dispatch, inline cdr tail-chasing for Pairs (256-cell
// register loop with zero worklist pushes), O(1) NoPointers skip for numeric
// vectors and immediate hashes, and value-only / key-only hash array scanning.
// Issue #6129: WriteHeapMarks=false is the liveness verifier's reference
// mark; it must not mutate the slab mark bits the production mark owns.
template <bool WriteHeapMarks = true>
static void file_reclaim_mark_value(const EvalValue v, FileModeMarkContext& ctx) {
    const std::int64_t raw = v.val;
    if ((raw & 1) == 0) {
        if ((raw >> 1) >= aura::compiler::channel_id::kBase) [[unlikely]]
            note_channel_id(v, ctx.live_channel_ids);
        return;
    }
    if ((raw & 3) == 3) {
        const auto low8 = raw & ::aura::scale::kMaskFF;
        if (low8 == aura::compiler::types::kStringLow8) {
            const auto idx = static_cast<std::size_t>(static_cast<std::uint64_t>(raw) >> 8);
            if (ctx.seen_string_v.in_bounds(idx) && !ctx.seen_string_v.is_live(idx))
                ctx.seen_string_v.shade(idx, ctx.mark_val);
            // Issue #6013: JIT-mode evaluator containers can hold JIT-pool
            // string indexes; conservatively retain the same index in both pools.
            if (ctx.seen_jit_string_v.in_bounds(idx) && !ctx.seen_jit_string_v.is_live(idx))
                ctx.seen_jit_string_v.shade(idx, ctx.mark_val);
            return;
        }
        if (low8 == aura::compiler::types::kFloatLow8) {
            const auto idx = static_cast<std::size_t>(static_cast<std::uint64_t>(raw) >> 8);
            if (ctx.seen_float_v.in_bounds(idx) && !ctx.seen_float_v.is_live(idx))
                ctx.seen_float_v.shade(idx, ctx.mark_val);
            return;
        }
        return;
    }

    const auto u = static_cast<std::uint64_t>(raw);
    const auto rtype = (u >> 2) & 0xFULL;

    if (rtype == aura::compiler::types::RefPair) {
        std::size_t id = static_cast<std::size_t>(u >> 6);
        const std::uint64_t jit_base = ctx.jit_base;
        if (id < jit_base) {
            std::size_t chain = 0;
            for (;;) {
                if (!ctx.seen_pair_v.in_bounds(id) || ctx.seen_pair_v.is_live(id)) {
                    ctx.pair_chain_fast_marked += chain;
                    return;
                }
                ctx.seen_pair_v.shade(id, ctx.mark_val);
                if constexpr (WriteHeapMarks)
                    ctx.pairs.set_slot_mark(id, ctx.mark_val);
                const Pair p = ctx.pairs.load_slot(PairSlotId::from_size(id));
                if (ctx.verify_counter != nullptr) {
                    const bool parent_owned =
                        ctx.pair_owner != nullptr && ctx.pair_owner->owner_at(id) != 0;
                    if (!parent_owned) {
                        gc_verify_owned_child(p.car, ctx, "pair");
                        gc_verify_owned_child(p.cdr, ctx, "pair");
                    }
                }
                file_reclaim_mark_child(p.car, ctx);
                const std::int64_t cdr_raw = p.cdr.val;
                // (cdr_raw & 0x3F) == 1 iff low2==01 (Ref) && RefType==0 (RefPair).
                if ((cdr_raw & ::aura::scale::kMask3F) ==
                    static_cast<std::int64_t>(aura::compiler::types::kRefLowTag)) {
                    const std::size_t next_id =
                        static_cast<std::size_t>(static_cast<std::uint64_t>(cdr_raw) >> 6);
                    if (next_id < jit_base && ctx.seen_pair_v.in_bounds(next_id) &&
                        !ctx.seen_pair_v.is_live(next_id)) {
                        if (++chain >= ::aura::scale::kTwoHundredFiftySix) {
                            ctx.work.push_back(p.cdr);
                            ctx.pair_chain_fast_marked += chain;
                            return;
                        }
                        id = next_id;
                        continue;
                    }
                }
                file_reclaim_mark_child(p.cdr, ctx);
                ctx.pair_chain_fast_marked += chain;
                return;
            }
        }
        const std::size_t jx = static_cast<std::size_t>(id - jit_base);
        if (jx < ctx.seen_jit_pair.size() && ctx.seen_jit_pair.is_dead(jx)) {
            PairSlot* slot = g_pair_slots[id];
            if (slot) {
                ctx.seen_jit_pair.mark_old(jx, GcMarkStage::Marking);
                file_reclaim_mark_jit_child(types::EvalValue{slot->car}, ctx);
                file_reclaim_mark_jit_child(types::EvalValue{slot->cdr}, ctx);
            }
        }
        return;
    }

    if (rtype == aura::compiler::types::RefVector) {
        const auto id = static_cast<std::size_t>(u >> 6);
        if (ctx.seen_vec_v.in_bounds(id) && !ctx.seen_vec_v.is_live(id)) {
            ctx.seen_vec_v.shade(id, ctx.mark_val);
            if (id < ctx.vector_layout_n &&
                ctx.vector_layout_ptr[id] == static_cast<std::uint8_t>(GcObjLayout::NoPointers)) {
                ++ctx.nopointers_vecs_skipped;
                return;
            }
            if (ctx.verify_counter != nullptr) {
                const bool parent_owned = id < ctx.vec_owner->size() && (*ctx.vec_owner)[id] != 0;
                if (!parent_owned) {
                    for (const auto& el : ctx.vector_heap[id])
                        gc_verify_owned_child(el, ctx, "vector");
                }
            }
            for (const auto& el : ctx.vector_heap[id])
                file_reclaim_mark_child(el, ctx);
        }
        return;
    }

    if (rtype == aura::compiler::types::RefHash) {
        const auto id = static_cast<std::size_t>(u >> 6);
        // Issue #6008 / #6065: the HashTableStore slot owns the paginated
        // table pointer and its atomic layout flags; no vector resize can
        // invalidate the lookup.
        const std::scoped_lock registry_lock(aura_hash_registry_mutex());
        if (id >= ctx.seen_hash.size() || ctx.seen_hash.is_live(id))
            return;
        ctx.seen_hash.shade(id, ctx.mark_val, GcMarkStage::Marking);
        const std::uint8_t hflags = g_hash_tables.get_layout_flags(id);
        if (hflags == kHashLayoutAllNoPtr) {
            ++ctx.nopointers_hashes_skipped;
            return;
        }
        auto* ht = id < g_hash_tables.size() ? g_hash_tables[id] : nullptr;
        if (!ht)
            return;
        const auto* meta = ht->metadata();
        const std::uint64_t cap = ht->capacity;
        if ((hflags & kHashLayoutKeysNoPtr) != 0) {
            ++ctx.immkey_hashes_scanned;
            const auto* vals = ht->values();
            for (std::uint64_t i = 0; i < cap; ++i) {
                if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                    continue;
                file_reclaim_mark_child(EvalValue{vals[i]}, ctx);
            }
            return;
        }
        if ((hflags & kHashLayoutValsNoPtr) != 0) {
            const auto* keys = ht->keys();
            for (std::uint64_t i = 0; i < cap; ++i) {
                if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                    continue;
                file_reclaim_mark_child(EvalValue{keys[i]}, ctx);
            }
            return;
        }
        const auto* keys = ht->keys();
        const auto* vals = ht->values();
        for (std::uint64_t i = 0; i < cap; ++i) {
            if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                continue;
            file_reclaim_mark_child(EvalValue{keys[i]}, ctx);
            file_reclaim_mark_child(EvalValue{vals[i]}, ctx);
        }
        return;
    }

    if (rtype == aura::compiler::types::RefCell) {
        const auto id = static_cast<std::size_t>(u >> 6);
        if (ctx.view.live_ir_cells && id < ctx.view.live_ir_cells->size() &&
            !(*ctx.view.live_ir_cells)[id]) {
            (*ctx.view.live_ir_cells)[id] = 1;
            if (id < ctx.view.ir_cells.size())
                file_reclaim_mark_child(ctx.view.ir_cells[id], ctx);
        }
        if (id < ctx.seen_ev_cell.size() && ctx.seen_ev_cell.is_dead(id)) {
            ctx.seen_ev_cell.shade(id, ctx.mark_val, GcMarkStage::Marking);
            if constexpr (WriteHeapMarks)
                ctx.cells.set_slot_mark(id, ctx.mark_val);
            if (ctx.verify_counter != nullptr) {
                const bool parent_owned =
                    ctx.cell_owner != nullptr && ctx.cell_owner->owner_at(id) != 0;
                if (!parent_owned)
                    gc_verify_owned_child(ctx.cells[id], ctx, "cell");
            }
            file_reclaim_mark_child(ctx.cells[id], ctx);
        }
        return;
    }

    if (rtype == aura::compiler::types::RefClosure) {
        const auto id = static_cast<std::size_t>(u >> 6);
        if (ctx.view.ir_closure_env) {
            if (const auto* env = ctx.view.ir_closure_env(ctx.view.ir_ctx, id)) {
                if (ctx.seen_ir.insert(id).second) {
                    if (ctx.pending_closures)
                        ctx.pending_closures->push_back(id);
                    if (ctx.view.live_ir)
                        ctx.view.live_ir->push_back(id);
                    for (const auto& el : *env)
                        file_reclaim_mark_child(el, ctx);
                }
                return;
            }
        }
        if (ctx.live_tw.insert(id).second && ctx.pending_closures)
            ctx.pending_closures->push_back(id);
        return;
    }

    if (rtype == aura::compiler::types::RefError) {
        const auto id = static_cast<std::size_t>(u >> 6);
        if (id < ctx.seen_err.size() && ctx.seen_err.is_dead(id)) {
            ctx.seen_err.mark_old(id, GcMarkStage::Marking);
            file_reclaim_mark_child(ctx.error_values[id], ctx);
        }
        return;
    }

    if (rtype == aura::compiler::types::RefOpaque) {
        const auto packed = static_cast<std::uint64_t>(u >> 6);
        const auto slot = opaque_slot_index(packed);
        const auto gen = opaque_generation_of(packed);
        if (slot < ctx.seen_opaque.size() &&
            (slot >= ctx.opaque_gen.size() ? gen == 0 : ctx.opaque_gen[slot] == gen))
            ctx.seen_opaque.mark_old(slot, GcMarkStage::Marking);
    }
}

// Issue #6134: compile-time HeapKind high-water provider for GcMarkRegistry.
struct GcHeapBoundsProvider {
    std::size_t n_pairs = 0;
    std::size_t n_jit_pairs = 0;
    std::size_t n_vecs = 0;
    std::size_t n_cells = 0;
    std::size_t n_errs = 0;
    std::size_t n_strings = 0;
    std::size_t n_floats = 0;
    std::size_t n_jit_strings = 0;
    std::size_t n_hashes = 0;
    std::size_t n_opaque = 0;

    template <HeapKind K> [[nodiscard]] std::size_t heap_high_water() const noexcept {
        if constexpr (K == HeapKind::Pair)
            return n_pairs;
        else if constexpr (K == HeapKind::JitPair)
            return n_jit_pairs;
        else if constexpr (K == HeapKind::Vector)
            return n_vecs;
        else if constexpr (K == HeapKind::Cell)
            return n_cells;
        else if constexpr (K == HeapKind::Error)
            return n_errs;
        else if constexpr (K == HeapKind::String)
            return n_strings;
        else if constexpr (K == HeapKind::Float)
            return n_floats;
        else if constexpr (K == HeapKind::JitString)
            return n_jit_strings;
        else if constexpr (K == HeapKind::Hash)
            return n_hashes;
        else if constexpr (K == HeapKind::Opaque)
            return n_opaque;
    }
};

// Issue #5099: pending body closures are exact ids. The pin watermark also
// covers every closure allocated before the newest pending body, which kept
// finished fibers' capture frames allocated until the last join.
struct PendingClosurePins {
    std::unordered_set<std::uint64_t> ids;
    std::uint64_t freeze = 0;
    explicit PendingClosurePins(const Evaluator& ev);
    [[nodiscard]] bool operator()(std::uint64_t id) const;
};

// Issue #5535: one pass over the registry only when a freeze floor pins
// every id below it. Exact pending-body ids are seeded with no scan.
// `shard_index` is supplied by the member function: the shard count and
// the hash are private, and this template is not a member.
template <class ShardArr>
void seed_pinned_closures(ShardArr& shards, const PendingClosurePins& pins,
                          std::vector<std::uint64_t>& pending) {
    if (pins.freeze > 0) {
        std::vector<std::shared_lock<std::shared_mutex>> cl_lock;
        cl_lock.reserve(shards.size());
        for (std::size_t i = 0; i < shards.size(); ++i)
            cl_lock.emplace_back(shards[i].mu);
        for (const auto& cl_sh : shards) {
            for (const auto& kv : cl_sh.map) {
                g_aura_gc_closure_mark_visits.fetch_add(1, std::memory_order_relaxed);
                if (kv.first < pins.freeze)
                    pending.push_back(kv.first);
            }
        }
    }
    pending.insert(pending.end(), pins.ids.begin(), pins.ids.end());
}

// Find each newly-live closure and expand its captured env once.
// Shared locks, shard index order. Does not bump closures_apply_epoch_.
template <class ShardArr, class IndexFn>
void expand_pending_closures(ShardArr& shards, std::vector<std::uint64_t>& pending,
                             std::unordered_set<std::uint64_t>& expanded,
                             const PendingClosurePins& pins,
                             const std::unordered_set<std::uint64_t>& live_tw,
                             const std::unordered_set<std::uint64_t>& seen_ir,
                             std::vector<EnvId>& more, IndexFn&& shard_index) {
    if (pending.empty())
        return;
    std::vector<std::uint64_t> batch;
    batch.swap(pending);
    std::vector<std::shared_lock<std::shared_mutex>> cl_lock;
    cl_lock.reserve(shards.size());
    for (std::size_t i = 0; i < shards.size(); ++i)
        cl_lock.emplace_back(shards[i].mu);
    for (const auto id : batch) {
        if (!pins(id) && !live_tw.contains(id) && !seen_ir.contains(id))
            continue;
        auto& map = shards[shard_index(id)].map;
        const auto it = map.find(id);
        g_aura_gc_closure_mark_visits.fetch_add(1, std::memory_order_relaxed);
        if (it == map.end() || !expanded.insert(id).second)
            continue;
        if (it->second.env_id != NULL_ENV_ID)
            more.push_back(it->second.env_id);
    }
}

} // namespace aura::compiler

#endif // AURA_COMPILER_GC_MARKER_HH
