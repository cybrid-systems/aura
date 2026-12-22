// evaluator_gc.cpp — P1-i: GC root flush, sweep, and pair compaction
// aura.compiler.evaluator module partition.

module;

#include "runtime_shared.h"
#include "hash_meta.h"        // Issue #4612: kTombstoneSlot (deleted hash slot)
#include "channel_id.hh"      // Issue #4854: tagged channel ids
#include <cstdlib>            // Issue #6129: liveness verify fail-closed exit
#include <cstring>            // Issue #4854: queue datum id scan
#include "prim_heap_quota.hh" // Issue #4459: mint_pair / mint_vector grow-path quota
#include <array>
#include <ctime> // Issue #5732/#5754: CPU time for the GC pacer
#include <limits>
#include "observability_metrics.h"
#include "messaging_bridge.h"
#include "serve/gc_coordinator.h"
#include "serve/fiber.h" // Issue #3438: scoped linear drain (g_current_fiber)
#include "core/gc_hooks.h"
#include "core/gc_pause_trace.hh"          // Issue #5713: runtime STW & >1 ms grow pause trace
#include "core/gc_slo_pacer.hh"            // Issue #6091: SLO-driven adaptive GC pacer
#include "core/heap_budget.hh"             // Issue #6091: RSS/heap-budget watermark
#include "core/gc_watchdog.hh"             // Issue #6139: GC progress watchdog
#include "core/request_arena.hh"           // Issue #5714: request-level bump arena
#include "core/startup_arena.hh"           // Issue #6107: startup persistent bump arena
#include "compiler/gc_work_packet.hh"      // Issue #5740: work-packet parallel mark
#include "compiler/gc_heap_registry.hh"    // Issue #6134: HeapKind / GcHeapTraits / Mark
#include "compiler/gc_mark_table.hh"       // Review R1: MarkTable concept / ByteMarkTable
#include "compiler/value_tags.h"           // Issue #4532: is_ffi_closure_id
#include "compiler/worker_tlab_context.hh" // Issue #6112: unified worker TLAB context
#include "compiler/hotness.hh"             // Issue #6025: lazy decay tick
#include "core/provenance_tracker.hh"      // Issue #2026 / #2197: validate_linear_provenance
#include "coercion_provenance_policy.hh"   // Issue #2197: note_provenance_miss force-audit
#include "lock_order_audit.h"              // Issue #2354: Closures rank
#include "fiber_result_roots.hh"           // Issue #4710: fiber:join result roots
#include "fiber_overlay_roots.hh"          // Issue #4849: pending COW overlay roots
#include "metrics_intern_roots.hh"         // #5065: interned engine:metrics key strings
#include "codec_inflight_roots.hh"         // #5294: channel codec values under construction
#include "compiler/gc_roots.hh"            // #6135: RootProvider registry & RAII roots
#include "typed_mutation_audit.h"          // Issue #2984: compact vs proof linear_root_count

module aura.compiler.evaluator;

import std;
import aura.compiler.value;
import aura.core.envframe_lifetime;
import aura.core.lifetime_pin;

// Issue #5518 phase 2: native-frame slot roots (root mode) and the opt-in
// reclamation arming flag. Declared at module purview (the global module
// fragment only takes preprocessor inclusion).
namespace {
// Issue #6018: throttle the closure-stamp backstop (O(live closures)) to at
// most one scan per second; eager stamp drops cover normal closure sweeps.
[[nodiscard]] bool should_prune_closure_stamps_6018_gc() noexcept {
    static std::atomic<std::int64_t> last_us{0};
    const auto now = static_cast<std::int64_t>(aura::gc_trace::now_steady_us());
    auto prev = last_us.load(std::memory_order_relaxed);
    if (prev != 0 && now - prev < 1'000'000)
        return false;
    return last_us.compare_exchange_strong(prev, now, std::memory_order_relaxed);
}
} // namespace
extern "C" void aura_pair_roots_scan_all(void (*cb)(std::int64_t, void*), void* ud);

namespace {
inline void scan_jit_and_raii_roots_6135(void (*cb)(std::int64_t, void*), void* ud) {
    aura_pair_roots_scan_all(cb, ud);
    ::aura::compiler::gc_roots::GlobalRootSlotRegistry::instance().scan_all(cb, ud);
}
} // namespace
extern "C" std::uint32_t aura_pair_roots_overflowed();
extern "C" std::uint64_t aura_pair_roots_total_depth();
extern "C" std::uint32_t aura_pair_gc_armed();
extern "C" std::uint32_t aura_pair_roots_depth();
extern "C" std::uint64_t aura_pair_jit_base();
extern "C" int aura_fiber_bodies_running_other() noexcept;
extern "C" bool aura_gc_pending_reclaim() noexcept;
extern "C" int aura_tw_blocked_wait_collect_active() noexcept;
extern "C" int aura_tw_blocked_wait_keep_pairs_active() noexcept;
extern "C" std::uint64_t aura_pair_jit_high_water();
// Issue #5561: host-frame snapshot. begin returns false when this thread is
// already collecting or another collector holds the pause.
extern "C" bool aura_host_gc_begin(void);
extern "C" void aura_host_gc_end(void);
extern "C" void aura_host_gc_for_each_snapshot(void (*cb)(std::int64_t, void*), void* ud);
extern "C" void aura_host_gc_visit_slots(void (*cb)(std::int64_t*, void*), void* ud);

namespace aura::compiler {

namespace {
    // Issue #5754: pacer work budget must charge collector CPU, not wall
    // time: under runner contention a 40us slice can wait milliseconds for a
    // time quantum, and wall-time accounting stretched the 5% GC duty
    // cooldown (x19) enough to leave fiber garbage unreclaimed.
    [[nodiscard]] std::uint64_t gc_thread_cpu_us() noexcept {
        timespec ts{};
        (void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return static_cast<std::uint64_t>(ts.tv_sec) * 1000000ull +
               static_cast<std::uint64_t>(ts.tv_nsec) / 1000ull;
    }

    // Issue #6081 follow-up: open-addressed Env* set over the reuse buffer.
    // Sizing the table from stack_envs.size() alone overflowed when one root
    // chain held more distinct envs than the projection allowed; a full table
    // made the linear probe spin forever while the STW epoch was held.
    class EnvPtrSet {
        std::vector<const Env*>& table_;
        std::size_t size_ = 0;

        static std::size_t hash_ptr(const Env* p) noexcept {
            return (reinterpret_cast<std::uintptr_t>(p) >> 4) * 11400714819323198485ull;
        }
        bool insert_no_grow(const Env* p) noexcept {
            const std::size_t mask = table_.size() - 1;
            for (std::size_t idx = hash_ptr(p) & mask;; idx = (idx + 1) & mask) {
                const Env* slot = table_[idx];
                if (slot == nullptr) {
                    table_[idx] = p;
                    ++size_;
                    return true;
                }
                if (slot == p)
                    return false;
            }
        }

    public:
        EnvPtrSet(std::vector<const Env*>& table, std::size_t min_cap)
            : table_(table) {
            std::size_t cap = 64;
            while (cap < min_cap)
                cap <<= 1;
            table_.assign(cap, nullptr);
        }
        bool insert(const Env* p) {
            if ((size_ + 1) * 2 > table_.size()) {
                std::vector<const Env*> old;
                old.swap(table_);
                table_.assign(old.size() * 2, nullptr);
                size_ = 0;
                for (const Env* e : old) {
                    if (e != nullptr)
                        (void)insert_no_grow(e);
                }
            }
            return insert_no_grow(p);
        }
    };
} // namespace

// Issue #4768: the closure-id cursor as it stood at the SWEEP'S STAND-DOWN
// CHECK, published by each sweep's caller on the sweeping thread. The
// stand-down check is the point at which the sweep certifies quiescence;
// every closure minted by another body AFTER that point carries an id
// at/above this snapshot and must survive the sweep even though the mark
// cannot see it. The two callers live in other partitions (the IR sweep's
// check in ir_executor_impl.cpp, the tree-walker's in evaluator_eval_flat.cpp),
// so the value travels through this thread-local instead of a new Evaluator
// member (a new member would recompile the module surface for a sweep-local
// value). Same thread publishes and consumes.
namespace {
    thread_local std::uint64_t t_gc_sweep_closure_hi = 0;
}

extern "C" void aura_gc_sweep_publish_closure_hi(std::uint64_t v) noexcept {
    t_gc_sweep_closure_hi = v;
}

extern "C" std::uint64_t aura_gc_sweep_published_closure_hi() noexcept {
    return t_gc_sweep_closure_hi;
}

// Issue #5535: closure-registry entries examined while expanding captured
// envs, and channel-backlog bytes actually walked (not a remembered replay).
// Relaxed counters, read by the reclaim test. Not on the alloc hot path.
namespace {
    std::atomic<std::uint64_t> g_aura_gc_closure_mark_visits{0};
    std::atomic<std::uint64_t> g_aura_gc_channel_backlog_bytes{0};
    std::atomic<std::int64_t> g_active_fiber_private_frames{0};
} // namespace

extern "C" std::int64_t aura_active_fiber_private_frames_probe() noexcept {
    return g_active_fiber_private_frames.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_gc_closure_mark_visits() noexcept {
    return g_aura_gc_closure_mark_visits.load(std::memory_order_relaxed);
}
extern "C" void aura_gc_closure_mark_visits_reset() noexcept {
    g_aura_gc_closure_mark_visits.store(0, std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_gc_channel_backlog_bytes() noexcept {
    return g_aura_gc_channel_backlog_bytes.load(std::memory_order_relaxed);
}
extern "C" void aura_gc_channel_backlog_bytes_reset() noexcept {
    g_aura_gc_channel_backlog_bytes.store(0, std::memory_order_relaxed);
}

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
using types::EvalValue;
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

// Issue #5662: a mark/sweep frees unreachable pair slots onto the reuse
// freelist but leaves pairs_ at its allocation high-water size. Direct
// pairs_.push_back call sites (def-use index and friends) bypass the
// freelist, so a trial loop that keeps minting those temporaries grows the
// arena even though every sweep proves the tail dead. Trim only the dead
// tail: ids below it keep their meaning, so no live EvalValue in a tree-
// walker Env, the top env, a workspace snapshot, or the def-use index needs
// rewriting.
//
// Issue #5915/#5931: never remap pair ids from here. The removed
// compact_pairs() path remapped ids in pairs_/EnvFrames/cells/vector_heap/
// host slots, but a tree-walker frame's `results`/`vecs`/`spans` roots (the
// current call's evaluated argument temporaries) were not rewritten, and
// neither was the collector's `held` copy. An incremental sweep that
// outlived its mark sees pairs_.size() > marked_pairs because the mutator
// minted newborn slots between slices; compacting then moved a live
// argument's id and the next list primitive raised `reverse: corrupted pair`
// (reproduced deterministically with AURA_GC_SLICE_US=200 on evolve-moo).
// Newborn slots above the mark are live and immovable; only the proven-dead
// tail is dropped. They die in a later cycle, after which the same tail trim
// removes the prefix they kept alive, so the high-water falls without moving
// an id.
void Evaluator::trim_pair_tail_after_reclaim(std::span<const Mark> seen_pair,
                                             std::size_t marked_pairs, std::size_t known_keep) {
    const std::size_t marked = std::min(marked_pairs, pairs_.size());
    std::size_t keep = pairs_.size();
    if (known_keep != static_cast<std::size_t>(-1)) {
        keep = std::min(known_keep, pairs_.size());
    } else {
        while (keep > 0) {
            const std::size_t i = keep - 1;
            // Allocations after the mark are live newborn slots. Below the mark
            // a slot is dead only when the mark did not see it and no request
            // arena owns it; the caller skips this trim when a freed slot was
            // reused in the cycle, so an unseen slot here cannot be a live reuse.
            const bool dead = i < marked && (i >= seen_pair.size() || is_dead(seen_pair[i])) &&
                              pairs_.owner_at(i) == 0;
            if (!dead)
                break;
            --keep;
        }
    }
    if (keep == pairs_.size())
        return;
    pairs_.resize(keep);
    if (pair_slot_tenants_.size() > keep)
        pair_slot_tenants_.resize(keep);
    // Release fully-unused tail blocks before clearing bitmap/owner bits so
    // destroyed slabs are never touched.
    (void)pairs_.release_unused_tail_blocks();
    pairs_.clear_freelist_from(keep);
    pair_workspace_reachable_.clear_from(keep);
    pairs_.clear_owners_from(keep);
    std::erase_if(pair_reuse_freelist_, [keep](std::size_t id) { return id >= keep; });
    (void)pair_workspace_reachable_.release_unused_tail_blocks(keep);
    if (pair_slot_tenants_.capacity() > std::max<std::size_t>(keep * 4, 65536))
        pair_slot_tenants_.shrink_to_fit();
    if (pair_reuse_freelist_.capacity() > std::max<std::size_t>(keep * 4, 65536))
        pair_reuse_freelist_.shrink_to_fit();
}

void Evaluator::trim_vector_tail_after_reclaim(std::span<const Mark> seen_vec,
                                               std::size_t marked_vecs) {
    if (vector_heap_.size() != marked_vecs)
        return;
    std::size_t keep = marked_vecs;
    while (keep > 0 && (keep > seen_vec.size() || is_dead(seen_vec[keep - 1])) &&
           (keep - 1 >= vector_arena_owner_.size() || vector_arena_owner_[keep - 1] == 0)) {
        --keep;
    }
    if (keep == vector_heap_.size())
        return;
    vector_heap_.resize(keep);
    if (vector_layout_.size() > keep)
        vector_layout_.resize(keep);
    if (vector_slot_tenants_.size() > keep)
        vector_slot_tenants_.resize(keep);
    if (vector_on_freelist_.size() > keep)
        vector_on_freelist_.resize(keep);
    if (vector_workspace_reachable_.size() > keep)
        vector_workspace_reachable_.resize(keep);
    if (vector_arena_owner_.size() > keep)
        vector_arena_owner_.resize(keep);
    std::erase_if(vector_reuse_freelist_, [keep](std::size_t id) { return id >= keep; });
    if (vector_heap_.capacity() >= 4096 && keep * 4 <= vector_heap_.capacity()) {
        vector_heap_.shrink_to_fit();
        vector_layout_.shrink_to_fit();
        vector_on_freelist_.shrink_to_fit();
        vector_workspace_reachable_.shrink_to_fit();
        vector_arena_owner_.shrink_to_fit();
        vector_reuse_freelist_.shrink_to_fit();
    }
}
// ── GC root registration (Issue #113) ──────────────────────────
//
// `flush_gc_roots` walks every vector heap this Evaluator owns and
// populates the GCRootSet with the indices of all live objects. The
// GC collector calls this during its root collection phase (after
// the safepoint has stopped all fibers on this worker, so no
// concurrent mutator can run). We additionally hold `heap_mutex()`
// so a non-fiber thread in serve-async mode can't race a concurrent
// `string_heap_.push_back` (or similar) with the walk.
//
// `gc_root_count` is the cheap version: just returns the number of
// entries that WOULD be marked, without allocating the GCRootSet.
// Useful for pre-GC metrics and unit tests that want to verify the
// root set is populated without paying for the GCRootSet heap allocs.
// Issue #1864: gc_root_count is public outside safepoint — it takes
// shared_lock(closures_shards_[closures_shard_index(id)].mu) when walking
// closures_shards_[closures_shard_index(id)].map.
//
// Issue #2473: flush_gc_roots / compact_sweep also take closures_mtx_
// when iterating / erasing closures_shards_[closures_shard_index(id)].map. heap_mutex_ alone does
// NOT serialize with register_active_closure / erase_active_closure (those only take
// closures_mtx_). Dual-lock order with env: closures → env_frames (#1664). heap_mutex_ is
// orthogonal (vector heaps).

void Evaluator::flush_gc_roots(void* root_set_out) {
    // The opaque pointer is aura::serve::GCRootSet* (set by the
    // serve_async.cpp callback). Cast is safe because the GC
    // collector passes a real GCRootSet that the messaging bridge
    // constructed in its own TU.
    auto& out = *static_cast<aura::serve::GCRootSet*>(root_set_out);

    std::scoped_lock<std::mutex> lock(heap_mutex());

    // 1. string_heap_ — every slot is a root. The pool can be
    //    compacted in the sweep phase; until then, treat them all
    //    as live. Pairs can reference strings (car/cdr), so
    //    undermarking here would dangle pair fields.
    out.string_roots.reserve(out.string_roots.size() + string_heap_.size());
    for (std::size_t i = 0; i < string_heap_.size(); ++i) {
        out.string_roots.push_back(static_cast<int64_t>(i));
    }

    // 2. pairs_ — every slot is a root (cons cells are the spine
    //    of every list / tree in the heap). Stale entries from
    //    previous gc-temp cycles are the caller's responsibility
    //    to remove before GC; we mark everything.
    out.pair_roots.reserve(out.pair_roots.size() + pairs_.size());
    for (std::size_t i = 0; i < pairs_.size(); ++i) {
        out.pair_roots.push_back(static_cast<int64_t>(i));
    }

    // 3. closures_ — only roots with id < gc_safe_closure_id() are
    //    pinned (module-level / while-loop bodies). Anything above
    //    that watermark was created inside a temp-arena intend and
    //    is safe to collect. We walk the map and emit the safe set.
    //    Issue #4704: the watermark is an ATOMIC (the serve-async
    //    worker releases the pending-body pin while this reclaim reads
    //    it on the spawning thread), so the read is an atomic load.
    //
    // Issue #2473: shared_lock(closures_shards_[closures_shard_index(id)].mu) alongside heap_mutex_
    // so concurrent register_active_closure / erase cannot rehash the
    // map under our iterator. shared_lock allows concurrent
    // gc_root_count readers (#1864). Bumps gc_flush_closures_locked_total.
    {
        aura::compiler::lock_order::AuditScope lo_closures(
            aura::compiler::lock_order::Level::Closures);
        // Issue #3867: bulk closures walk — lock ALL shards in ascending
        // index order (canonical, deadlock-free; the shards are one
        // logical lock in the order graph), then walk each shard's map.
        std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_locks;
        for (std::size_t i = 0; i < kClosuresShardCount; ++i)
            cl_locks[i] = std::shared_lock<std::shared_mutex>(closures_shards_[i].mu);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->gc_flush_closures_locked_total.fetch_add(1, std::memory_order_relaxed);
        for (const auto& shard : closures_shards_) {
            out.closure_roots.reserve(out.closure_roots.size() + shard.map.size());
            for (const auto& [id, c] : shard.map) {
                if (static_cast<std::uint64_t>(id) < gc_safe_closure_id()) {
                    out.closure_roots.push_back(static_cast<int64_t>(id));
                }
            }
        }
    }

    // 4. fiber results — s_fiber_results_ is a TU-local static in
    //    evaluator_primitives_messaging.cpp (managed by fiber:join). Each live entry
    //    is a root because the value is shared between the spawned
    //    fiber and the joiner. The static map is internally
    //    synchronized by s_fiber_results_mtx_, but at the safepoint
    //    no fiber is touching it, so we walk it directly.
    //
    //    We can't see s_fiber_results_ from this method (TU-local),
    //    so we skip the fiber_result_roots field here. The
    //    message-bridge flush hook in serve_async.cpp adds those
    //    entries separately (or the GC tolerates an empty set
    //    since the value is in closures_/string_heap_ which we
    //    already marked).

    // 5. Issue #682: compiler-managed IRClosure / EnvId roots
    //    from bridge cache + persistent IR interpreters.
    if (compiler_gc_roots_fn_ && compiler_service_) {
        compiler_gc_roots_fn_(compiler_service_, root_set_out);
    }
}

std::size_t Evaluator::gc_root_count() const {
    // Issue #1864: shared_lock closures_mtx_ while iterating
    // closures_shards_[closures_shard_index(id)].map. This is a public metrics / test API (not
    // safepoint-only); concurrent register_active_closure / free can realloc or erase the map and
    // UAF an unlocked iterator. Returns an approximate upper bound —
    // string_heap_/pairs_ size() remain unlocked (heap_mutex_ covers
    // those in flush_gc_roots / compact_sweep at safepoint).
    // Issue #2473: flush_gc_roots / compact_sweep now also lock
    // closures_mtx_ (shared / unique) for the same map — so this
    // reader serializes with GC map walks, not only with register/free.
    // Issue #2354: Closures rank after Workspace/DepGraph when audit on.
    std::size_t n = string_heap_.size() + pairs_.size();
    aura::compiler::lock_order::AuditScope lo_closures(aura::compiler::lock_order::Level::Closures);
    // Issue #3867: bulk walk — ALL shards, ascending index order.
    std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_locks;
    for (std::size_t i = 0; i < kClosuresShardCount; ++i)
        cl_locks[i] = std::shared_lock<std::shared_mutex>(closures_shards_[i].mu);
    for (const auto& shard : closures_shards_) {
        for (const auto& [id, _] : shard.map) {
            if (static_cast<std::uint64_t>(id) < gc_safe_closure_id()) {
                ++n;
            }
        }
    }
    return n;
}

bool Evaluator::validate_linear_ownership_state(
    std::uint8_t linear_state, std::uint64_t frame_version, std::uint64_t current_version,
    std::uint64_t bridge_epoch, std::uint64_t current_bridge_epoch,
    std::atomic<std::uint64_t>* bridge_epoch_drift_counter) noexcept {
    // Issue #1515 / #2026 / #2103 / #2207: route through
    // provenance_tracker::validate_linear_provenance so GC / steal /
    // boundary / IR / dual-path apply share one consistency policy.
    // Production Strict (#2207): incomplete trail hard-fails (no silent
    // half-state). Soft is explicit opt-in only.
    using aura::core::provenance::linear_enforce_require_complete;
    using aura::core::provenance::validate_linear_provenance;
    const auto r = validate_linear_provenance(
        linear_state, /*node_id=*/0, /*provenance_id=*/0, /*mutation_id=*/0, frame_version,
        current_version, bridge_epoch, current_bridge_epoch, linear_enforce_require_complete());
    if (!r.ok) {
        if (bridge_epoch_drift_counter && r.reason &&
            std::string_view(r.reason).find("bridge") != std::string_view::npos)
            bridge_epoch_drift_counter->fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Preserve legacy: bridge_epoch==0 skip is already handled inside
    // validate_linear_provenance (only mismatches when both non-zero).
    return true;
}

static void record_linear_gc_probe(Evaluator& ev, bool violation,
                                   std::atomic<std::uint64_t>* site_counter) {
    if (site_counter)
        site_counter->fetch_add(1, std::memory_order_relaxed);
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    if (!m)
        return;
    m->linear_post_mutate_enforcements_total.fetch_add(1, std::memory_order_relaxed);
    if (violation) {
        // Issue #1867: safety-critical violation counters use release so
        // audit / stats readers that acquire-load cannot miss a just-
        // recorded violation under concurrent probe vs dashboard.
        // Success-path tallies stay relaxed (non-safety).
        m->linear_violations_caught_total.fetch_add(1, std::memory_order_release);
        m->linear_deopt_on_mismatch_total.fetch_add(1, std::memory_order_release);
        m->linear_gc_safepoint_violations.fetch_add(1, std::memory_order_release);
        m->linear_typed_mutate_safe_fallbacks.fetch_add(1, std::memory_order_release);
        m->linear_postmutate_escape_violations_prevented_total.fetch_add(1,
                                                                         std::memory_order_release);
        // Issue #1515 / #763: GC-compiler correlation counter.
        m->linear_ownership_gc_violations_prevented_total.fetch_add(1, std::memory_order_release);
    } else {
        m->linear_check_pass_count_.fetch_add(1, std::memory_order_relaxed);
        m->linear_postmutate_guard_boundary_linear_safe_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        m->linear_postmutate_env_version_sync_total.fetch_add(1, std::memory_order_relaxed);
    }
}

// Issue #1364 / #1515: called at GC safepoint. Linear ownership probe
// coordinates EnvFrame.version_ + IRClosure.bridge_epoch against the
// live defuse/bridge snapshots so moved or epoch-stale captures cannot
// stay as GC roots.
// Mutation × safepoint contract (docs/development/safepoint-mutation.md):
//   - STW window advertised via gc_hooks::in_gc_safepoint() / ScopedSafepoint
//   - Concurrent mutate is benign: workspace_mtx_ serializes AST writes
//   - Telemetry: mutation_in_safepoint_total on MutationBoundaryGuard entry
void Evaluator::probe_linear_ownership_at_gc_safepoint() noexcept {
    const auto current_ver = defuse_version_snapshot();
    const auto current_bridge = current_bridge_epoch();
    bool violation = false;
    // Issue #1664: canonical dual-lock order is closures → env_frames
    // (matches scan_live_closures_for_linear_captures / apply_closure).
    // Pre-#1664 took env then closures — latent deadlock if either side
    // upgrades to unique while the other holds the reverse order.
    {
        std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::shared_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> env_lock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            env_lock[ef_i] =
                std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
        auto* m_probe = static_cast<CompilerMetrics*>(compiler_metrics_);
        auto* drift_ctr = m_probe ? &m_probe->linear_validate_bridge_epoch_drift_total : nullptr;
        using aura::core::provenance::g_provenance_enforcement;
        using aura::core::provenance::validate_linear_provenance;
        g_provenance_enforcement().linear_provenance_gc_checks_total.fetch_add(
            1, std::memory_order_relaxed);
        for (const auto& cl_sh : closures_shards_)
            for (const auto& [id, cl] : cl_sh.map) {
                (void)id;
                if (cl.bridge_epoch == 0)
                    continue;
                if (cl.env_id == NULL_ENV_ID || cl.env_id >= env_frames_.size())
                    continue;
                const auto& fr = env_frames_[cl.env_id];
                // Issue #2026: explicit linear × provenance validation at GC.
                // Scan binding ownership states; require complete forensic trail
                // on tracked linear roots (steal/GC closed-loop).
                bool frame_has_linear = false;
                bool frame_has_moved = false;
                for (const auto s : fr.bindings_linear_ownership_state_) {
                    if (s == linear_rt::Moved)
                        frame_has_moved = true;
                    if (s != linear_rt::Untracked)
                        frame_has_linear = true;
                }
                if (frame_has_moved) {
                    const auto pr = validate_linear_provenance(
                        linear_rt::Moved, static_cast<std::uint32_t>(cl.env_id), 0, 0, fr.version_,
                        current_ver, cl.bridge_epoch, current_bridge, /*require_complete=*/true);
                    if (!pr.ok) {
                        violation = true;
                        break;
                    }
                }
                if (frame_has_linear) {
                    // Per-slot trail only (last_hygiene is not this binding).
                    const auto pr = validate_linear_provenance(
                        linear_rt::Owned, static_cast<std::uint32_t>(cl.env_id),
                        /*provenance_id=*/0,
                        /*mutation_id=*/0, fr.version_, current_ver, cl.bridge_epoch,
                        current_bridge,
                        /*require_complete=*/false);
                    if (!pr.ok || !validate_linear_ownership_state(1, fr.version_, current_ver,
                                                                   cl.bridge_epoch, current_bridge,
                                                                   drift_ctr)) {
                        violation = true;
                        break;
                    }
                } else if (!validate_linear_ownership_state(1, fr.version_, current_ver,
                                                            cl.bridge_epoch, current_bridge,
                                                            drift_ctr)) {
                    // Non-linear bridged closure still dual-checks epoch (legacy).
                    violation = true;
                    break;
                }
            }
        record_linear_gc_probe(*this, violation, nullptr);
    }

    // Issue #3262: force auto-restamp on pinned StableNodeRefs at
    // GC safepoint AFTER dual shared_locks release (#1473 / #1497).
    // restamp_pinned mutates StableNodeRef / cow pin table; must not
    // run under closures_mtx_ / env_frames_mtx_ shared (lock-upgrade).
    (void)auto_restamp_pinned_stable_refs_at(StableRefRefreshSite::GcSafepoint);
}

void Evaluator::resync_linear_jit_gc_roots_after_invalidate() noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    if (m)
        m->linear_jit_gc_root_resync_total.fetch_add(1, std::memory_order_relaxed);
    std::vector<std::int64_t> closure_roots;
    std::vector<std::int64_t> env_roots;
    collect_compiler_managed_gc_roots(closure_roots, env_roots, current_bridge_epoch());
    // Issue #1638: dual-path consistency gate at GC root collection
    // (paired site at line ~346 below is the second collection point).
    // Walk the collected env_roots through
    // ensure_env_frame_dual_path_consistent so dashboards observe
    // drift at GC time (paired with the lookup/walk sites that
    // observe drift at apply time). Steady-state target 0; non-zero
    // indicates drift between compaction and the current defuse epoch.
    for (const auto eid : env_roots) {
        (void)ensure_env_frame_dual_path_consistent(static_cast<EnvId>(eid),
                                                    "collect_gc_roots_env");
    }
    // Issue #1515: every resync is a root re-registration event for the
    // linear-ownership × GC coordination surface (#763 counters).
    if (m) {
        const auto n = closure_roots.size() + env_roots.size();
        m->linear_ownership_gc_root_registrations_total.fetch_add(n == 0 ? 1 : n,
                                                                  std::memory_order_relaxed);
        m->linear_ownership_gc_env_version_resync_total.fetch_add(1, std::memory_order_relaxed);
    }
}

// Issue #1515: unified safepoint entry — re-register linear roots under
// the live bridge_epoch, then probe EnvFrame/version ownership. Called
// from request_gc_safepoint (immediate path) and invalidate revalidate.
// Issue #1543: callers run_linear_gc_root_audit with the correct path
// tag after this returns (GcSafepoint vs Invalidate vs Manual).
void Evaluator::sync_linear_roots_and_bridge_epoch() noexcept {
    resync_linear_jit_gc_roots_after_invalidate();
    probe_linear_ownership_at_gc_safepoint();
}

// Issue #1543: path names for audit log / query surface.
std::string_view Evaluator::linear_gc_root_audit_path_name(std::uint8_t path) noexcept {
    switch (path) {
        case kLinearGcRootAuditTypedMutate:
            return "typed_mutate";
        case kLinearGcRootAuditInvalidate:
            return "invalidate_function";
        case kLinearGcRootAuditCompact:
            return "compact_env_frames";
        case kLinearGcRootAuditJitHotSwap:
            return "jit_hot_swap";
        case kLinearGcRootAuditFiberSteal:
            return "fiber_steal";
        case kLinearGcRootAuditGcSafepoint:
            return "gc_safepoint";
        case kLinearGcRootAuditManual:
            return "manual";
        default:
            return "unknown";
    }
}

// Issue #1543: GC root registration consistency audit.
// Invariants (docs/design/linear-gc-roots.md):
//   1. registrations / stale_hits / violations / resync are monotonic
//      (never decrease across audits)
//   2. env_version_resync <= registrations (each resync bumps reg ≥1)
//   3. live_roots is finite (collect_compiler_managed size)
// Bumps linear_gc_root_audit_checks_total and appends ring log entry.
bool Evaluator::run_linear_gc_root_audit(std::uint8_t path) noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    if (m)
        m->linear_gc_root_audit_checks_total.fetch_add(1, std::memory_order_relaxed);

    const std::uint64_t reg =
        m ? m->linear_ownership_gc_root_registrations_total.load(std::memory_order_relaxed) : 0;
    const std::uint64_t stale =
        m ? m->linear_ownership_gc_root_stale_hits_total.load(std::memory_order_relaxed) : 0;
    // Issue #3262: acquire-load pairs #1867 release-stores on
    // linear_ownership_gc_violations_prevented_total so audit cannot
    // miss a just-recorded violation. Stale/resync stay relaxed (those
    // writers are relaxed).
    const std::uint64_t viol =
        m ? m->linear_ownership_gc_violations_prevented_total.load(std::memory_order_acquire) : 0;
    const std::uint64_t resync =
        m ? m->linear_ownership_gc_env_version_resync_total.load(std::memory_order_relaxed) : 0;

    // Live root set under current bridge epoch (read-only collect).
    // Issue #6023: when no linear ownership state was ever written, the
    // root-set walk and dual-path checks cannot observe a linear capture;
    // keep the audit ring/counters without scanning closures/env frames.
    std::vector<std::int64_t> cl_roots;
    std::vector<std::int64_t> env_roots;
    if (linear_rt::state_ever_written())
        collect_compiler_managed_gc_roots(cl_roots, env_roots, current_bridge_epoch());
    // Issue #1638: dual-path consistency gate at the second GC root
    // collection site (paired with the first above). See the long-form
    // comment there for the rationale.
    for (const auto eid : env_roots) {
        (void)ensure_env_frame_dual_path_consistent(static_cast<EnvId>(eid),
                                                    "collect_gc_roots_env_2");
    }
    const std::uint64_t live = cl_roots.size() + env_roots.size();

    bool ok = true;
    // Serialize prev_* + ring publish across fibers sharing one Evaluator
    // (TSan: chaos soak concurrent run_linear_gc_root_audit).
    std::scoped_lock<std::mutex> audit_lock(linear_gc_root_audit_mu_);
    // Monotonicity vs previous audit snapshot.
    if (reg < linear_gc_root_audit_prev_reg_ || stale < linear_gc_root_audit_prev_stale_ ||
        viol < linear_gc_root_audit_prev_viol_ || resync < linear_gc_root_audit_prev_resync_) {
        ok = false;
    }
    // Balance: resync events never outpace registrations (each resync
    // path bumps registrations by at least 1 — see resync_linear_jit...).
    if (resync > reg)
        ok = false;

    linear_gc_root_audit_prev_reg_ = reg;
    linear_gc_root_audit_prev_stale_ = stale;
    linear_gc_root_audit_prev_viol_ = viol;
    linear_gc_root_audit_prev_resync_ = resync;

    const auto seq = linear_gc_root_audit_seq_.fetch_add(1, std::memory_order_relaxed);
    auto& slot = linear_gc_root_audit_ring_[seq % kLinearGcRootAuditRingSize];
    slot.seq = seq;
    slot.path = path;
    slot.ok = ok ? 1 : 0;
    slot.registrations = reg;
    slot.stale_hits = stale;
    slot.violations_prevented = viol;
    slot.env_version_resync = resync;
    slot.live_roots = live;
    linear_gc_root_audit_total_.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

void Evaluator::record_linear_violation_audit(std::uint8_t path, std::uint8_t reason,
                                              std::uint32_t env_id,
                                              std::uint64_t closure_id) noexcept {
    const auto seq = linear_violation_audit_seq_.fetch_add(1, std::memory_order_relaxed);
    {
        // Issue #4580: leaf lock — publish the slot under the same mutex
        // entry_at snapshots with. Two writers land on the same slot when
        // the ring wraps, and a concurrent reader must never see fields
        // from different events (torn slot).
        std::scoped_lock<std::mutex> slot_lock(linear_violation_audit_mu_);
        auto& slot = linear_violation_audit_ring_[seq % kLinearViolationAuditRingSize];
        slot.seq = seq;
        slot.path = path;
        slot.reason = reason;
        slot.epoch = current_bridge_epoch();
        slot.defuse_version = defuse_version_snapshot();
        slot.env_id = env_id;
        slot.closure_id = closure_id;
    }
    linear_violation_audit_total_.fetch_add(1, std::memory_order_relaxed);
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->linear_violation_audit_total.fetch_add(1, std::memory_order_relaxed);
}

void Evaluator::force_drop_or_mark_invalid(ClosureId id) noexcept {
    std::unique_lock<std::shared_mutex> cl_lock(closures_shards_[closures_shard_index(id)].mu);
    bump_closures_apply_epoch(); // Issue #3832
    auto it = closures_shards_[closures_shard_index(id)].map.find(id);
    if (it == closures_shards_[closures_shard_index(id)].map.end())
        return;
    if (it->second.bridge_epoch == 0)
        return;
    it->second.bridge_epoch = 0;
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->linear_force_drop_total.fetch_add(1, std::memory_order_relaxed);
        m->linear_live_closures_marked_invalid_total.fetch_add(1, std::memory_order_relaxed);
        m->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
    record_linear_violation_audit(kLinearGcRootAuditManual, kLinearViolReasonForceDrop,
                                  static_cast<std::uint32_t>(it->second.env_id),
                                  static_cast<std::uint64_t>(id));
}

// Issue #1568: single entry for mutation / compact / JIT / fiber / Guard
// consistency — scan + enforce_all + epoch fence + GC root audit.
Evaluator::LinearBoundaryEnforceResult
Evaluator::enforce_linear_boundary_consistency(std::uint8_t path, bool mark_all_linear) noexcept {
    LinearBoundaryEnforceResult out;
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    if (m)
        m->linear_boundary_consistency_total.fetch_add(1, std::memory_order_relaxed);

    // Issue #5274: with no linear ownership column anywhere in the arena,
    // every pass below is provably a no-op for a non-bulk boundary:
    //   * step 1 skips a closure whose frame column is empty and, with
    //     only_if_moved=true, has no other mark source (the NULL/OOB
    //     force-drop arm is gated on !only_if_moved, i.e. the bulk paths);
    //   * step 2's frame sweep finds nothing to enforce;
    //   * the step 3 epoch fence and the step 5 provenance walk only read
    //     that same column.
    // The probe is one lock-free pass of pointer compares over the arena.
    // It matters because the arena and the closure registry cannot be
    // reclaimed while a foreign tree-walker body is parked, so these
    // otherwise-empty walks grew with the process's allocation history and
    // dominated the outermost mutate hold (the 240s game repro). Bulk
    // callers (mark_all_linear: invalidate / compact / steal) keep the
    // exact path unchanged.
    if (!mark_all_linear && !linear_rt::state_ever_written()) {
        // Issue #6023: no linear capture state exists anywhere; skip the
        // all-shard EnvFrame probe and closure scan entirely (audit ring
        // still advances through the lightweight path above).
        (void)run_linear_gc_root_audit(path);
        return out;
    }
    if (!mark_all_linear) {
        bool any_linear = false;
        {
            // Issue #6001: the env-frame probe is leaf-only. The canonical
            // order is closures_shards_ -> env_frame_shards_ (see
            // scan_live_closures_for_linear_captures); run_linear_gc_root_audit
            // below takes the closures shards in
            // collect_compiler_managed_gc_roots, so every env shard probe lock
            // must be released before that call.
            std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> probe_lock;
            for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
                probe_lock[ef_i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
            for (std::size_t i = 0; i < env_frames_.size(); ++i) {
                const EnvFrame& fr = env_frames_[i];
                if (fr.version_ == INVALID_VERSION)
                    continue;
                if (!fr.bindings_linear_ownership_state_.empty()) {
                    any_linear = true;
                    break;
                }
            }
        }
        if (!any_linear) {
            // Still run the monotonicity/balance audit so its ring and the
            // #1543 counters keep advancing; nothing to mark or enforce.
            // Issue #6001: probe_lock is out of scope here (closures -> env
            // canonical order).
            (void)run_linear_gc_root_audit(path);
            return out;
        }
    }

    // 1) Scan live closures; force Drop (bridge_epoch=0) on linear / Moved.
    const auto scan = scan_live_closures_for_linear_captures(
        /*mark_invalid=*/true, /*only_if_moved=*/!mark_all_linear);
    out.closures_scanned = scan.examined;
    out.marked_invalid = scan.marked_invalid;
    out.moved_violations = scan.with_moved_capture;
    if (scan.with_moved_capture > 0 || scan.marked_invalid > 0)
        out.all_safe = false;
    // Provenance audit for Moved captures marked this scan.
    if (scan.with_moved_capture > 0) {
        record_linear_violation_audit(path, kLinearViolReasonMoved, 0, 0);
    }

    // 2) EnvFrame SoA sweep — use-after-move intercept.
    const auto sweep = linear_post_mutate_enforce_all();
    out.frames_checked = sweep.frames_checked;
    if (!sweep.all_safe) {
        out.all_safe = false;
        if (m)
            m->linear_ownership_violation_prevented.fetch_add(1, std::memory_order_relaxed);
        record_linear_violation_audit(path, kLinearViolReasonMoved, 0, 0);
    }

    // 3) Epoch fence: non-zero but stale bridge_epoch → force Drop.
    //    Dual-check EnvFrame.version_ under defuse snapshot.
    {
        const auto cur_bridge = current_bridge_epoch();
        const auto cur_ver = defuse_version_snapshot();
        // Lock order: closures unique → env shared (same as scan_live).
        std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        bump_closures_apply_epoch(); // Issue #3832
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> env_lock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            env_lock[ef_i] =
                std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
        for (auto& cl_sh : closures_shards_)
            for (auto& [id, cl] : cl_sh.map) {
                if (cl.bridge_epoch == 0)
                    continue;
                bool drop = false;
                std::uint8_t reason = kLinearViolReasonEpochStale;
                // Issue #4914: this is the LINEAR fence. A closure whose
                // frame holds no linear state is not a linear hazard on
                // either axis; a stale bridge on it is refreshed by the
                // bridge restamp paths. Force-dropping it here failed the
                // whole boundary (gate linear-boundary) after any bridge
                // bump — `ast:restore` / `set-code` after a rebind under
                // `aura soft` — and the residual checkpoint then wedged the
                // workspace in densify-throttle. Same rule the frame-version
                // branch below already used.
                bool has_linear = false;
                if (cl.env_id != NULL_ENV_ID && cl.env_id < env_frames_.size()) {
                    for (const auto s : env_frames_[cl.env_id].bindings_linear_ownership_state_) {
                        if (s != linear_rt::Untracked) {
                            has_linear = true;
                            break;
                        }
                    }
                }
                if (!has_linear)
                    continue;
                if (cl.bridge_epoch != cur_bridge) {
                    drop = true;
                } else {
                    const auto& fr = env_frames_[cl.env_id];
                    // Stale frame version under concurrent mutate/compact.
                    if (fr.version_ != INVALID_VERSION && fr.version_ < cur_ver)
                        drop = true;
                }
                if (!drop)
                    continue;
                cl.bridge_epoch = 0;
                ++out.epoch_fence_hits;
                ++out.marked_invalid;
                out.all_safe = false;
                if (m) {
                    m->linear_epoch_fence_enforce_total.fetch_add(1, std::memory_order_relaxed);
                    m->linear_force_drop_total.fetch_add(1, std::memory_order_relaxed);
                    m->linear_ownership_violation_prevented.fetch_add(1, std::memory_order_relaxed);
                    m->linear_live_closures_marked_invalid_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
                // Issue #4580: slot publish under the ring mutex — entry_at
                // snapshots under it, so the ring is no longer "independent"
                // for readers (plain stores raced the query-side reader).
                const auto seq =
                    linear_violation_audit_seq_.fetch_add(1, std::memory_order_relaxed);
                {
                    std::scoped_lock<std::mutex> slot_lock(linear_violation_audit_mu_);
                    auto& slot = linear_violation_audit_ring_[seq % kLinearViolationAuditRingSize];
                    slot.seq = seq;
                    slot.path = path;
                    slot.reason = reason;
                    slot.epoch = cur_bridge;
                    slot.defuse_version = cur_ver;
                    slot.env_id = static_cast<std::uint32_t>(cl.env_id);
                    slot.closure_id = static_cast<std::uint64_t>(id);
                }
                linear_violation_audit_total_.fetch_add(1, std::memory_order_relaxed);
                if (m)
                    m->linear_violation_audit_total.fetch_add(1, std::memory_order_relaxed);
            }
    }

    // 4) GC root registration consistency audit (monotonicity + balance).
    (void)run_linear_gc_root_audit(path);

    // 5) Issue #2026 / #2103: linear × provenance consistency after enforce
    // (shared with IR / steal / GC). Soft mode keeps require_complete=false;
    // Strict mode hard-fails incomplete trails (linear_enforce_require_complete).
    {
        using aura::core::provenance::linear_enforce_require_complete;
        using aura::core::provenance::validate_linear_provenance;
        const auto current_ver = defuse_version_snapshot();
        const auto current_bridge = current_bridge_epoch();
        // last_hygiene is the last MacroIntroduced stamp (process-wide),
        // not this EnvFrame slot. Feeding it as provenance_id made a
        // leftover expand stamp silent-complete every Owned root
        // (#2197 Strict incomplete must hard-fail; matches
        // validate_linear_ownership_state which already passes 0,0).
        std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::shared_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> env_lock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            env_lock[ef_i] =
                std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
        for (const auto& cl_sh : closures_shards_)
            for (const auto& [id, cl] : cl_sh.map) {
                (void)id;
                if (cl.env_id == NULL_ENV_ID || cl.env_id >= env_frames_.size())
                    continue;
                const auto& fr = env_frames_[cl.env_id];
                for (const auto s : fr.bindings_linear_ownership_state_) {
                    if (s == linear_rt::Untracked)
                        continue;
                    const auto pr = validate_linear_provenance(
                        s, static_cast<std::uint32_t>(cl.env_id), /*provenance_id=*/0,
                        /*mutation_id=*/0, fr.version_, current_ver, cl.bridge_epoch,
                        current_bridge, linear_enforce_require_complete());
                    if (!pr.ok && pr.force_deopt) {
                        out.all_safe = false;
                        if (m) {
                            m->linear_deopt_on_mismatch_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                            m->linear_ownership_violation_prevented.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                        break;
                    }
                }
                if (!out.all_safe)
                    break;
            }
    }

    // 6) Mirror issue metrics aliases used by query surface.
    if (m) {
        // linear_post_mutate_enforcements already bumped per-frame in enforce;
        // also bump the aggregate total once for boundary entry visibility.
        m->linear_post_mutate_enforcements_total.fetch_add(1, std::memory_order_relaxed);
    }
    return out;
}

// Issue #1951: post-Guard-failure linear recovery consolidation.
// Bundles the 4-step closed-loop pattern at evaluator.ixx:12800-12820
// (linear_post_mutate_enforce_all + enforce_linear_boundary_consistency
//  + walk_active_closures + guard_failure_linear_enforce_total bump)
// into one helper call. Concrete measurable reduction: 4 calls → 1 call,
// ~14 lines of repeated pattern → 1 helper invocation. Future cycles
// can extend the helper with more recovery steps without touching the
// call site (which lives in the hot ~MutationBoundaryGuard dtor path).
Evaluator::LinearPostFailureResult
Evaluator::enforce_linear_post_failure(std::uint8_t path) noexcept {
    LinearPostFailureResult out;

    // Step 1: scan + enforce post-mutation linear pipeline (no-op return).
    (void)linear_post_mutate_enforce_all();

    // Step 2: enforce linear boundary consistency (mark all linear
    // captures invalid — same path as invalidate/compact/steal).
    auto boundary = enforce_linear_boundary_consistency(path, /*mark_all_linear=*/true);
    out.frames_checked = boundary.frames_checked;
    out.closures_scanned = boundary.closures_scanned;
    out.marked_invalid = boundary.marked_invalid;
    out.epoch_fence_hits = boundary.epoch_fence_hits;
    out.moved_violations = boundary.moved_violations;
    out.all_safe = boundary.all_safe;

    // Step 3: walk live closures (metrics-only probe; deopt driven by
    // is_bridge_stale on next apply_closure / closure_needs_safe_fallback).
    walk_active_closures([](ClosureId, Closure&) {
        // no-op; ensures registry is hot for the next apply.
    });

    // Step 4: bump the guard-failure linear-enforce metric.
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->guard_failure_linear_enforce_total.fetch_add(1, std::memory_order_relaxed);

    // Issue #3438 / #4031: post-abort / mutate-fail drains SCOPED on-fiber —
    // the outermost Guard's enter keep (published / lazy-armed) preserves
    // sibling fibers' live linear roots. Off-fiber (standalone/test
    // callers): owner-scoped nullptr only — never process-wide clear
    // (Issue #4031; Soft empty = one lock + empty check). Nested Guard
    // fail does not reach this helper. post-densify verify never unpins.
    if (auto* f3438 = aura::serve::g_current_fiber)
        (void)aura::serve::unpin_linear_roots_scoped_for_fiber(f3438);
    else
        (void)aura::core::lifetime::unpin_linear_roots_owned_by(nullptr);

    return out;
}

// Issue #2003: EnvFrame explicit lifetime protocol — RAII guard ctor
// site. run_envframe_lifetime_guard is the host.scan_skip_freed callback
// body; it runs scan_live_closures_for_linear_captures (which skips
// already-tombstoned / erased slots per #1665) + bumps the per-site
// envframe_lifetime_guard_runs_total counter. The trampoline cast
// ctx back to Evaluator* (always set by the wire-up sites) and forwards.
void Evaluator::run_envframe_lifetime_guard(
    aura::core::envframe_lifetime::EnvFrameLifetimeSite site) noexcept {
    // Issue #2003 / #2164: mandatory skip-freed scan on Guard exit.
    // Issue #2295: same scan is the ownership-exit companion for
    // BoundaryExit / FiberSteal / CompactSweep sites (transfer_to /
    // drop on resume path covers live EnvFrameRef; Guard exit covers
    // any residual dual-path linear captures).
    scan_live_closures_for_linear_captures(/*mark_invalid=*/true);
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        m->envframe_lifetime_guard_runs_total.fetch_add(1, std::memory_order_relaxed);
    }
    (void)site;
}

void Evaluator::envframe_lifetime_trampoline(
    void* ctx, aura::core::envframe_lifetime::EnvFrameLifetimeSite site) noexcept {
    auto* ev = static_cast<Evaluator*>(ctx);
    if (ev)
        ev->run_envframe_lifetime_guard(site);
}

// Helper: build an EnvFrameLifetimeHost bound to this Evaluator. The
// returned host is passed to EnvFrameLifetimeGuard's ctor; the guard's
// dtor invokes host.scan_skip_freed(ctx, site) which dispatches via
// envframe_lifetime_trampoline to run_envframe_lifetime_guard.
static aura::core::envframe_lifetime::EnvFrameLifetimeHost
make_envframe_lifetime_host(Evaluator& ev) {
    // Issue #2164: shared host builder wires hold_generation stamp.
    return aura::core::envframe_lifetime::make_envframe_lifetime_host_with(
        static_cast<void*>(&ev), &Evaluator::envframe_lifetime_trampoline);
}

// Issue #2197: post-steal / GC-window linear×type provenance revalidate (R6).
// Shared by fiber-steal probe and finalize_linear_gc_invalidation_window_.
// Soft: revalidate always runs; incomplete trail is metric-only (no silent
// skip of the walk). Strict / production_defaults: require_complete=true →
// hard fail + force-audit arm (no silent continue).
bool Evaluator::revalidate_linear_type_provenance_after_migration(std::uint8_t path,
                                                                  bool mark_all_linear) noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    if (m)
        m->post_steal_linear_revalidate_total.fetch_add(1, std::memory_order_relaxed);

    using aura::core::provenance::g_linear_soft_incomplete_continue_total;
    using aura::core::provenance::g_provenance_enforcement;
    using aura::core::provenance::linear_enforce_require_complete;
    using aura::core::provenance::validate_linear_provenance;

    const auto soft_incomplete_before =
        g_linear_soft_incomplete_continue_total.load(std::memory_order_relaxed);

    // enforce: scan + epoch fence + EnvFrame sweep + mode-aware step-5
    // provenance walk (linear_enforce_require_complete).
    const auto r = enforce_linear_boundary_consistency(path, mark_all_linear);

    g_provenance_enforcement().linear_provenance_steal_checks_total.fetch_add(
        1, std::memory_order_relaxed);

    // Extra Soft incomplete sample accounting (enforce step-5 already
    // bumped soft continue counters inside validate_linear_provenance).
    const auto soft_incomplete_after =
        g_linear_soft_incomplete_continue_total.load(std::memory_order_relaxed);
    if (m && soft_incomplete_after > soft_incomplete_before) {
        m->post_steal_linear_soft_incomplete_total.fetch_add(
            soft_incomplete_after - soft_incomplete_before, std::memory_order_relaxed);
    }

    const bool strict = linear_enforce_require_complete();
    bool hard_fail = false;
    if (!r.all_safe && strict) {
        hard_fail = true;
    } else if (!r.all_safe) {
        // Soft mismatch (e.g. Moved live) still correlates steal metrics;
        // incomplete trails without force_deopt stay metric-only.
        hard_fail = false;
    }

    // Second walk only when Strict: confirm require_complete=true hard-fail
    // path (AC1) even if enforce step-5 path was short-circuited.
    if (strict && !hard_fail) {
        const auto current_ver = defuse_version_snapshot();
        const auto current_bridge = current_bridge_epoch();
        std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::shared_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> env_lock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            env_lock[ef_i] =
                std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
        for (const auto& cl_sh : closures_shards_)
            for (const auto& [id, cl] : cl_sh.map) {
                (void)id;
                if (cl.env_id == NULL_ENV_ID || cl.env_id >= env_frames_.size())
                    continue;
                const auto& fr = env_frames_[cl.env_id];
                for (const auto s : fr.bindings_linear_ownership_state_) {
                    if (s == linear_rt::Untracked)
                        continue;
                    const auto pr = validate_linear_provenance(
                        s, static_cast<std::uint32_t>(cl.env_id), /*provenance_id=*/0,
                        /*mutation_id=*/0, fr.version_, current_ver, cl.bridge_epoch,
                        current_bridge,
                        /*require_complete=*/true);
                    if (!pr.ok && pr.force_deopt) {
                        hard_fail = true;
                        break;
                    }
                }
                if (hard_fail)
                    break;
            }
    }

    if (hard_fail) {
        if (m) {
            m->post_steal_linear_hard_fail_total.fetch_add(1, std::memory_order_relaxed);
            m->post_steal_linear_force_audit_armed.store(1, std::memory_order_relaxed);
            m->linear_deopt_on_mismatch_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Arm Full audit on next MutationBoundary exit (Agent self-repair).
        note_provenance_miss_for_boundary();
        return false;
    }
    if (m)
        m->post_steal_linear_force_audit_armed.store(0, std::memory_order_relaxed);
    return r.all_safe;
}

void Evaluator::probe_linear_ownership_on_fiber_steal() noexcept {
    // Issue #2003: EnvFrame explicit lifetime protocol — guard runs
    // scan_skip_freed_closures + bumps site-tagged counter on dtor
    // (scope exit). Instantiated at function entry so its dtor runs
    // after the enforce + restamp below complete.
    aura::core::envframe_lifetime::EnvFrameLifetimeGuard envframe_guard{
        make_envframe_lifetime_host(*this),
        aura::core::envframe_lifetime::EnvFrameLifetimeSite::FiberSteal};
    // Issue #1557 / #1568 / #2197: full boundary consistency + mode-aware
    // linear×type provenance revalidate (Strict hard-fail, Soft metric-only).
    // Issue #1664: scan_live_closures (via enforce) uses closures → env
    // lock order; do not re-acquire env then closures here.
    // mark_all_linear=true retains pre-#2197 steal aggressiveness for Moved
    // capture scan; revalidate helper also supports mark_all=false.
    const bool ok = revalidate_linear_type_provenance_after_migration(kLinearGcRootAuditFiberSteal,
                                                                      /*mark_all_linear=*/true);
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    std::atomic<std::uint64_t>* site = m ? &m->linear_steal_enforced : nullptr;
    const bool any_violation = !ok;
    record_linear_gc_probe(*this, any_violation, site);
    if (any_violation) {
        bump_runtime_observability_steal_ownership_violation_correlated();
        if (m) {
            m->multifiber_mutate_races_detected_total.fetch_add(1, std::memory_order_relaxed);
            m->multifiber_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #1473 / #1497 / #3019: unified restamp at fiber-steal time.
    (void)unified_restamp_after_boundary(UnifiedRestampSite::StealComplete);
    // Note: GC root audit already ran inside enforce_linear_boundary_consistency.
}

void Evaluator::collect_compiler_managed_gc_roots(std::vector<std::int64_t>& closure_roots_out,
                                                  std::vector<std::int64_t>& env_roots_out,
                                                  std::uint64_t snapshot_bridge_epoch) const {
    // Issue #1734: caller passes a safepoint snapshot of bridge_epoch.
    // A concurrent bump (commit_panic_checkpoint / compact_env_frames)
    // can advance the live epoch before we enumerate. Detect drift and
    // filter roots against the live epoch (safer for ongoing ops).
    const auto live_epoch = current_bridge_epoch();
    if (live_epoch != snapshot_bridge_epoch) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->gc_roots_bridge_epoch_drift_total.fetch_add(1, std::memory_order_relaxed);
    }
    const auto eff_epoch = live_epoch;

    std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> lock;
    for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
        lock[cl_i] = std::shared_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
    for (const auto& cl_sh : closures_shards_)
        for (const auto& [id, cl] : cl_sh.map) {
            if (cl.bridge_epoch != 0 && cl.bridge_epoch != eff_epoch) {
                bump_compiler_root_dangling_prevented();
                // Issue #1515: stale bridge_epoch root skipped during GC walk.
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->linear_ownership_gc_root_stale_hits_total.fetch_add(
                        1, std::memory_order_relaxed);
                continue;
            }
            closure_roots_out.push_back(static_cast<std::int64_t>(id));
            if (cl.env_id != NULL_ENV_ID && is_valid_env_id(cl.env_id))
                env_roots_out.push_back(static_cast<std::int64_t>(cl.env_id));
        }
}

// ── GC sweep / compaction (Issue #113 Phase 3) ──────────────
//
// `compact_sweep` is called by the GC collector's `collect()`
// after the mark phase has set the live bits in `marks`. We hold
// `heap_mutex()` because the sweep runs at the safepoint but a
// non-fiber thread in serve-async mode could still touch the heaps.
//
// For `closures_` we actually erase unmarked entries — this is the
// main memory-reclamation path (closure bodies hold arena-allocated
// state). Issue #2473: take unique_lock(closures_shards_[closures_shard_index(id)].mu) for the
// iterate/erase section so concurrent register_active_closure /
// gc_root_count cannot rehash under our erase iterator. Dual-lock
// with env (if ever taken here): closures → env_frames (#1664).
// For the vector heaps, compaction remaps indices (#2001).

// Forward decl: helper is `static`, defined at file scope below
// compact_sweep (per Issue #2003 — runs scan_skip_freed on dtor).
static int run_envframe_lifetime_guard_compact_sweep_helper(Evaluator& ev);

Evaluator::CompactSweepResult Evaluator::compact_sweep(void* sweep_buffers) {
    if (in_startup_phase()) {
        constexpr std::uint64_t kStartupAllocDeferCap = 1ull << 16;
        constexpr std::uint64_t kStartupByteDeferCap = 8ull << 20;
        if (file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) <
                kStartupAllocDeferCap &&
            tw_closure_allocs_.load(std::memory_order_relaxed) < kStartupAllocDeferCap &&
            file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) < kStartupByteDeferCap)
            return {};
        end_startup_phase();
    }
    if (startup_phase_touched_.load(std::memory_order_acquire) &&
        !startup_phase_promoted_.load(std::memory_order_acquire))
        promote_startup_phase_();
    inc_gc_abort();
    // Issue #3679: EnvFrame Guard/scan moved below (post-compact, before restamp).
    // Issue #1732: typed CompactSweepResult (by value) — no void* cast
    // at call sites. Layout is 4×size_t, matching messaging_bridge.h
    // GCSweepResultMsg for optional bridge conversion.
    static_assert(sizeof(CompactSweepResult) == 4 * sizeof(std::size_t),
                  "CompactSweepResult must be 4×size_t (#1732 / #963)");
    CompactSweepResult result{};
    const std::uint64_t trace_compact_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_compact_wall_start_ms = aura::gc_trace::now_wall_ms();

    // The opaque pointer is aura::serve::GCSweepBuffers* (set by
    // the serve_async.cpp callback or directly by the GC collector
    // test). Cast is safe because both the message-bridge caller
    // and the direct test pass a real GCSweepBuffers / PassThru.
    auto* marks = static_cast<aura::serve::GCSweepBuffers*>(sweep_buffers);
    if (!marks) {
        // Issue #1866: null marks is a misconfiguration (collector
        // omitted sweep buffers), not "no dead objects". Still return
        // a zeroed CompactSweepResult (#1732 by-value; never nullptr)
        // so callers can treat empty as skip — but bump a metric so
        // the silent-failure mode is observable.
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->gc_compact_sweep_null_marks_total.fetch_add(1, std::memory_order_relaxed);
        return result; // zeroed — no work
    }

    // Issue #2005: defer destructive compact while any (ffi:pin-buffer)
    // Issue #2088: single unified defer predicate (panic + ffi-pin +
    // future render-pin). Per-reason metric bumps below preserve the
    // observability lineage of #2005 (ffi_defer_because_pin_total) and
    // #1581 (gc_blocked_by_panic_total). Both can be true concurrently
    // (e.g. ffi pin held across a PanicCheckpoint recovery window) — we
    // bump both metrics and return the zeroed result.
    if (aura::gc_hooks::should_defer_destructive_gc() || has_panic_checkpoint()) {
        const bool ffi_active = aura::gc_hooks::ffi_pin_defer_active();
        const bool panic_active =
            aura::gc_hooks::gc_deferred_for_pending_panic() || has_panic_checkpoint();
        const bool render_active = aura::gc_hooks::render_pin_defer_active();
        if (ffi_active) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
                m->ffi_defer_because_pin_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (panic_active) {
            aura::gc_hooks::note_gc_sweep_skipped_pending_panic();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
                m->gc_blocked_by_panic_total.fetch_add(1, std::memory_order_relaxed);
            bump_gc_blocked_by_pending_panic();
        }
        // Issue #2160: frame-level RenderPin (present / hotpath) is a first-class
        // sweep skip reason — same surface as panic/ffi for Agents.
        if (render_active)
            aura::gc_hooks::note_gc_sweep_skipped_render();
        return result; // all zeros — reclaim skipped
    }

    std::unique_lock<std::mutex> lock(heap_mutex());

    // Issue #2000: invalidate pinned FFI buffers during sweep. Pins may
    // reference swept closure / heap state — conservatively mark them
    // dead. FFI consumers observe validate() returning false and re-pin
    // on next use (no UAF). Per-CompilerMetrics counter bump via direct
    // wire-up (lifetime_pin module can't import evaluator; same bridge
    // pattern as #1908 file-level atomic fallbacks).
    {
        const auto n_invalidated = aura::core::lifetime::invalidate_all_pins_for_arena(0);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
            if (n_invalidated > 0)
                m->lifetime_pin_invalidations_total.fetch_add(
                    static_cast<std::uint64_t>(n_invalidated), std::memory_order_relaxed);
        }
    }

    // 1. closures_ — erase unmarked entries.
    //    This is the main leak-reduction path: each closure holds
    //    an arena-allocated flat, pool, and env that can be
    //    significant memory.
    //
    // Issue #2473: unique_lock(closures_shards_[closures_shard_index(id)].mu) for the full iterate
    // / erase section. heap_mutex_ alone does not protect the map — register_active_closure / erase
    // take only closures_mtx_ and can rehash under an unlocked erase iterator (UAF). Blocks all
    // shared readers (gc_root_count / flush) for the erase window.
    // Lock order vs env: closures first (#1664); we do not take
    // env_frames_mtx_ here. Bumps gc_sweep_closures_locked_total.
    // Issue #4891: owner stamps of the closures swept below are dropped when
    // this goes out of scope — after the shard locks (never nested).
    SweptClosureStamps swept_stamps(*this);
    {
        aura::compiler::lock_order::AuditScope lo_closures(
            aura::compiler::lock_order::Level::Closures);
        std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        bump_closures_apply_epoch(); // Issue #3832
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->gc_sweep_closures_locked_total.fetch_add(1, std::memory_order_relaxed);
        if (marks->closure_marks) {
            std::size_t before = 0;
            for (auto& cl_sh : closures_shards_)
                before += cl_sh.map.size();
            for (auto& cl_sh : closures_shards_)
                for (auto it = cl_sh.map.begin(); it != cl_sh.map.end();) {
                    int64_t id = static_cast<int64_t>(it->first);
                    // Issue #5509: the mark bitmap may be sized from a stale
                    // live count. An id at or past its end was never
                    // representable, so treat it as live instead of sweeping
                    // a closure nobody could have marked.
                    if (id >= 0 && static_cast<std::size_t>(id) >= marks->closure_marks->size()) {
                        ++it;
                        continue;
                    }
                    if (!marks->closure_marks->test(id)) {
                        // Issue #1888: tombstone before erase so ClosureView
                        // lifetime revalidation fails on moved-from / freed sources.
                        invalidate_closure_lifetime(it->second);
                        swept_stamps.note(it->first);
                        it = cl_sh.map.erase(it);
                    } else {
                        ++it;
                    }
                }
            std::size_t cl_after = 0;
            for (auto& cl_sh : closures_shards_)
                cl_after += cl_sh.map.size();
            result.closures_freed = before - cl_after;
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
                m->closure_view_dangling_prevented_total.store(
                    g_closure_view_dangling_prevented_total.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
        }
    }

    // 2. string_heap_ — Issue #5915/#5931: slot compaction moved ids and
    //    was only safe on the all-live root face; the dead mover is gone.
    //    A partial mask (or a heap that outgrew the bitmap) keeps every id
    //    in place. Pinned FFI buffers were invalidated by the lifetime_pin
    //    block above either way.
    if (marks->string_marks) {
        const std::size_t n_old = string_heap_.size();
        result.strings_freed = 0;
        const bool all_live =
            marks->string_marks->size() >= n_old && marks->string_marks->count_dead() == 0;
        if (!all_live) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
                m->gc_compact_sweep_partial_marks_skips_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        }
    }

    // 3. pairs_ — Issue #5915: same fail-closed rule as strings. Moving a
    //    live pair id without rewriting every root (tree-walker results/
    //    vecs/spans, the collector's held copy, ...) leaves a stale value.
    //    Only the all-live root face may compact; everything else stays
    //    identity.
    if (marks->pair_marks) {
        const std::size_t n_old = pairs_.size();
        // Issue #5535/#5931: the pair mover is gone. A partial or short mask
        // still cannot prove every live root was rewritten, so keep every id
        // in place (identity). The same applies to a heap that outgrew the
        // mark bitmap: the uncovered tail is newborn and live.
        const bool all_live =
            marks->pair_marks->size() >= n_old && marks->pair_marks->count_dead() == 0;
        if (!all_live) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
                m->gc_compact_sweep_partial_marks_skips_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        }
        result.pairs_freed = 0;
    }

    // 4. fiber_results — owned by s_fiber_results_ (TU-local). The
    //    GC sweep handles those separately when the
    //    message-bridge registers a fiber_result sweep callback.
    //    We report 0 here so the totals add up correctly.
    result.fiber_results_freed = 0;

    // Issue #2004: opportunistic live_compact(Soft) after a successful
    // compact_sweep. Soft-gates under render hotpath / MutationBoundary;
    // bumps generation + invalidates LifetimePins on layout change. Wired
    // here (the C++ TU with the evaluator module imported) so per-
    // CompilerMetrics atomics can be bumped directly, same pattern as
    // #1908 macro_provenance wire-up sites.
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        m->arena_live_compact_soft_count.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #3742: snapshot primary arena gen before Soft live_compact so
    // a mark-only freelist / gen bump that fails to set invalidates_pins
    // still restamps (lc.new_gen != gen_at_entry). Soft-gated skip reports
    // the current gen unchanged → no extra restamp.
    std::uint64_t gen_at_entry = 0;
    if (arena_group_) {
        std::uint64_t aid = 0;
        (void)arena_group_->primary_arena_id_and_gen(aid, gen_at_entry);
    }
    const aura::ast::LiveCompactResult lc =
        arena_group_ ? arena_group_->live_compact(aura::ast::LiveCompactMode::Soft)
                     : aura::ast::LiveCompactResult{};
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        m->arena_live_compact_reclaimed_bytes_total.fetch_add(lc.bytes_reclaimed,
                                                              std::memory_order_relaxed);
        m->arena_live_compact_freelist_hits_total.fetch_add(lc.slots_recycled,
                                                            std::memory_order_relaxed);
        if (lc.invalidates_pins) {
            m->arena_live_compact_gen_restamps_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #2265 Phase 3: remap honors under Moving densify.
        m->arena_live_compact_remapped_pins_total.fetch_add(lc.remapped_pins,
                                                            std::memory_order_relaxed);
        // Issue #3677: the Moving pin-contract counter stays Moving-only —
        // Soft pin_contract_held is vacuous default-true (the verify walk
        // runs for moved_live_objects only), so it must not feed this
        // counter from the Soft sweep path.
        // Issue #2267: RootRemapPass per-arena counters (mirrors ArenaStats).
        m->root_remap_stable_ref_total.fetch_add(
            static_cast<std::uint64_t>(lc.root_remap_stable_ref_total), std::memory_order_relaxed);
        m->root_remap_stable_ref_fail_total.fetch_add(
            static_cast<std::uint64_t>(lc.root_remap_stable_ref_fail_total),
            std::memory_order_relaxed);
        m->root_remap_closure_capture_total.fetch_add(
            static_cast<std::uint64_t>(lc.root_remap_closure_capture_total),
            std::memory_order_relaxed);
        m->root_remap_closure_capture_fail_total.fetch_add(
            static_cast<std::uint64_t>(lc.root_remap_closure_capture_fail_total),
            std::memory_order_relaxed);
    }

    // Issue #2984: note_arena_compact_linear_root_consistency (count).
    // Issue #3227: rebind / reject face + densify/steal invalidate_gen
    // so Move/Drop cannot elide against remapped roots.
    // Issue #3448: last==0 green face still drops (not quiet).
    // Issue #3578: (void) is the observability contract — counters + the
    // next owned depth>0 gate / Agent poll consume the result; not an
    // immediate commit-barrier. Quiet means unknown, not invalid/green.
    (void)typed_audit::rebind_linear_proof_after_root_migration();

    // Issue #3677 / #4019: a Soft compact that bumped the arena gen / invalidated
    // LifetimePins must restamp the IR/JIT triad immediately — compact_sweep
    // runs at a GC safepoint with no guaranteed following mutate/steal, so
    // pins would sit fail-closed (red) until the next boundary restamp.
    // Same site vocabulary as the Phase-5 Moving densify restamp. Soft does
    // NOT publish a Moving window (had_moving_densify keeps the last Moving
    // publish — Phase-5 and production auto-arm Moving are the window
    // writers, #3739). Soft gen / remapped_pins / live_compact counters are
    // Soft-face only: Agents must NOT read them as Moving green — consult
    // query:arena-moving-densify-health key moving-window-green /
    // would-allow-mutate (#4019 Soft≠Moving green). Unlock first: the
    // restamp triad does not take heap_mutex and must not run under it.
    // Issue #3679: EnvFrame Guard + mandatory scan_skip_freed + densify
    // ownership-exit scan now run AFTER pair compact + live_compact(Soft) —
    // the Guard dtor sees post-compact remap tables (the position its
    // comment always claimed). Outside heap_mutex: same lockless discipline
    // as the pre-#3679 entry call, and consistent with #3677's rule that
    // the restamp triad must not run under heap_mutex. The defer /
    // null-marks early-returns above mean a deferred or empty sweep never
    // scans a half-graph (#2005/#2088 defer face kept intact).
    lock.unlock();
    (void)run_envframe_lifetime_guard_compact_sweep_helper(*this);
    // Issue #3679: remapped_pins > 0 also restamps — a GC cycle with no
    // steal would otherwise leave pinned StableNodeRef / LifetimePin at
    // the pre-Soft-compact gen until the next mutate boundary restamps.
    // Issue #3742: also restamp when Soft live_compact advanced new_gen
    // (mark-only freelist / gen bump with invalidates_pins false).
    if (lc.invalidates_pins || lc.remapped_pins > 0 ||
        (lc.new_gen != 0 && lc.new_gen != gen_at_entry)) {
        (void)unified_restamp_after_boundary(UnifiedRestampSite::Densify);
    }

    aura::gc_trace::record_stw_phase(
        "compact", "compact_sweep", trace_compact_start_us, aura::gc_trace::now_steady_us(),
        trace_compact_wall_start_ms, aura::gc_trace::now_wall_ms(), 0,
        static_cast<std::uint64_t>(result.strings_freed + result.pairs_freed +
                                   result.closures_freed + result.fiber_results_freed));
    return result;
}

// Issue #2003: EnvFrame explicit lifetime protocol — compact_sweep itself
// runs the guard. The guard's dtor invokes host.scan_skip_freed (which
// dispatches to run_envframe_lifetime_guard(CompactSweep)). Issue #3679:
// scope-bound at the END of compact_sweep — after pair compact + Soft
// live_compact, before the optional unified restamp — so the scan runs
// after remap tables are fully populated + the Soft gen bump / bridge
// epoch commit. The pre-#3679 call site ran at compact_sweep entry,
// walking pre-compact EnvFrame/Closure slots against this comment.
static int run_envframe_lifetime_guard_compact_sweep_helper(Evaluator& ev) {
    using namespace aura::core::envframe_lifetime;
    EnvFrameLifetimeGuard guard{make_envframe_lifetime_host(ev),
                                EnvFrameLifetimeSite::CompactSweep};
    (void)guard.site();
    // Issue #2340: post-densify ownership-exit scan. Runs inside the
    // Guard scope so the site attribution (CompactSweep) and
    // mandatory scan_skip_freed callback (Guard dtor) both attribute
    // the scan to densify, not only BoundaryExit / FiberSteal
    // (#2340 AC2). The site counter (densify_ownership_scan_total)
    // bumps per call so observability can verify the scan is running
    // at the densify success site (#2340 AC4).
    //
    // AC3 happy path: Soft / no densify never reaches
    // compact_sweep — only explicit sweep sites do — so the counter
    // stays at 0 in those paths.
    ev.scan_live_env_frame_refs_after_densify();
    return 0;
}

// Issue #4854: channel ids are tagged (channel_id.hh). A fixnum equal to a
// live id is a real reference; collect those during the mark so the sweep
// retains the channel. Ints reachable only through pairs/vectors/hashes are
// seen too because the mark pushes every child value onto `work`.
static void note_channel_id_4854(EvalValue v, std::unordered_set<std::int64_t>& live) {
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
static bool note_message_channel_ids_4854(const ChannelMessage& msg,
                                          std::unordered_set<std::int64_t>& live,
                                          std::vector<std::int64_t>* found = nullptr) {
    bool changed = false;
    auto note_raw = [&](std::int64_t raw) {
        const EvalValue v{raw};
        if (!is_int(v))
            return;
        const auto id = as_int(v);
        std::size_t slot = 0;
        if (!channel_id::decode(id, slot))
            return;
        // Remember the id even when this collection already had it: the next
        // collection may reach the channel only through this queue.
        if (found)
            found->push_back(id);
        if (live.insert(id).second)
            changed = true;
    };
    if (msg.kind == ChannelMessage::Kind::kImmediate) {
        note_raw(msg.raw);
    } else if (msg.kind != ChannelMessage::Kind::kString) {
        const auto& s = msg.text;
        g_aura_gc_channel_backlog_bytes.fetch_add(s.size(), std::memory_order_relaxed);
        for (std::size_t p = 0; p + 8 < s.size(); ++p) {
            if (s[p] != 'I')
                continue;
            std::int64_t raw = 0;
            std::memcpy(&raw, s.data() + p + 1, sizeof(raw));
            note_raw(raw);
        }
    }
    return changed;
}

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
std::mutex g_channel_queue_memo_mu;
std::unordered_map<const void*, ChannelQueueMemo> g_channel_queue_memo;

extern "C" void aura_channel_note_queue_mutated(const void* channel) {
    if (!channel)
        return;
    std::scoped_lock lk(g_channel_queue_memo_mu);
    g_channel_queue_memo[channel].mutation_gen += 1;
}

// The channel deleter calls this while holding ch.mtx. Sweep also erases
// before the slot is recycled; this covers close and evaluator teardown,
// where the object dies without that sweep.
extern "C" void aura_channel_queue_memo_erase(const void* channel) {
    if (!channel)
        return;
    std::scoped_lock lk(g_channel_queue_memo_mu);
    g_channel_queue_memo.erase(channel);
}

// Issue #4854: release channel slots whose tagged id was not reached by the
// mark and which no C++ operation currently holds. The `snapshot` (slot ->
// Channel*) is taken before the mark: a slot closed and recycled during the
// mark names a different object and is kept. Queue contents are closed over
// first so a channel reachable only from another channel's backlog survives.
// Returns the number of slots released; the objects are destroyed after the
// channel registry lock drops.
template <class ChannelVec, class FreeVec, class Mutex>
static std::size_t sweep_unreachable_channels_4854(ChannelVec& channels, FreeVec& free_slots,
                                                   Mutex& mu,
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
                    changed |= note_message_channel_ids_4854(msg, live, &found);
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
                std::scoped_lock<std::mutex> qlk(slot->mtx);
                std::scoped_lock<std::mutex> ml(g_channel_queue_memo_mu);
                g_channel_queue_memo.erase(slot.get());
            }
            free_slots.push_back(i);
            dying.push_back(std::move(slot));
        }
    }
    return dying.size(); // Channel dtors run here, outside the registry lock
}

namespace {
    [[nodiscard]] bool gc_concurrent_mark_enabled_5740() noexcept;
    // Issue #5739 follow-up: deadline_us (0 = unbounded) lets the incremental
    // slice stop the parallel pre-mark when the pause budget is spent; the
    // unprocessed packets go back on the work list for the serial loop.
    std::uint64_t parallel_mark_pair_packets_5740(
        std::vector<EvalValue>& work, const PairHeap& pairs, const CellHeap& cells,
        const std::vector<EvalVector>& vecs, GcMarkArray& seen_pair, GcMarkArray& seen_ev_cell,
        GcMarkArray& seen_vec, GcMarkArray& seen_string, GcMarkArray& seen_float,
        GcMarkArray* seen_jit_string, std::uint64_t jit_base, std::size_t& out_marked_count,
        std::uint64_t deadline_us = 0, std::atomic<bool>* out_budget_hit = nullptr);
} // namespace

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

    void init_fast_ptrs(const std::vector<std::uint8_t>& vec_layout) noexcept {
        seen_pair_v = seen_pair.fast_view(pairs.size());
        seen_string_v = seen_string.fast_view();
        seen_float_v = seen_float.fast_view();
        if (seen_jit_string != nullptr)
            seen_jit_string_v = seen_jit_string->fast_view();
        seen_vec_v = seen_vec.fast_view(vector_heap.size());
        vector_layout_ptr = vec_layout.data();
        vector_layout_n = vec_layout.size();
        jit_base = aura_pair_jit_base();
    }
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
        if ((raw & 0xFF) != static_cast<std::int64_t>(aura::compiler::types::kStringLow8))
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
            note_channel_id_4854(v, ctx.live_channel_ids);
        return;
    }
    if ((raw & 3) == 3) {
        const auto low8 = raw & 0xFF;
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
        if ((raw & 0xFF) == aura::compiler::types::kStringLow8) {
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
                    if ((cur_raw & 0xFF) == aura::compiler::types::kStringLow8) {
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
            note_channel_id_4854(v, ctx.live_channel_ids);
        return;
    }
    if ((raw & 3) == 3) {
        const auto low8 = raw & 0xFF;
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
                if ((cdr_raw & 0x3F) ==
                    static_cast<std::int64_t>(aura::compiler::types::kRefLowTag)) {
                    const std::size_t next_id =
                        static_cast<std::size_t>(static_cast<std::uint64_t>(cdr_raw) >> 6);
                    if (next_id < jit_base && ctx.seen_pair_v.in_bounds(next_id) &&
                        !ctx.seen_pair_v.is_live(next_id)) {
                        if (++chain >= 256) {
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

namespace {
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
        explicit PendingClosurePins(const Evaluator& ev) {
            // Issue #4704: acquire the effective watermark on the sweep thread
            // so a worker's pending-body release happens-before this mark.
            (void)ev.gc_safe_closure_id();
            freeze = ev.gc_freeze_floor();
            std::vector<std::uint64_t> raw;
            aura_collect_pending_body_closures(&ev, raw);
            ids.insert(raw.begin(), raw.end());
        }
        [[nodiscard]] bool operator()(std::uint64_t id) const {
            return id < freeze || ids.contains(id);
        }
    };

    // Issue #5535: one pass over the registry only when a freeze floor pins
    // every id below it. Exact pending-body ids are seeded with no scan.
    // `shard_index` is supplied by the member function: the shard count and
    // the hash are private, and this template is not a member.
    template <class ShardArr>
    void seed_pinned_closures_5535(ShardArr& shards, const PendingClosurePins& pins,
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
    void expand_pending_closures_5535(ShardArr& shards, std::vector<std::uint64_t>& pending,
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
} // namespace

// Issue #5292: slots the mark scanned that no live value names. The free
// list keeps the high-water, and the seen_* vectors are sized to it.
std::size_t reclaim_dead_slots(std::size_t high_water, std::size_t live) noexcept {
    return high_water > live ? high_water - live : 0;
}

// #4473: trim_pair_tail drops the pair freelist, so the next window
// allocates fresh slots up to the trigger. #4525's double then makes
// pairs_.size() track that trigger (a 20000-list loop ended at 13696
// while the same cons loop ended at 1920). mint_pair already reuses a
// pair nursery, so report no burst mints and skip the double. The scaled
// window still sees dead_high_water (#5292). A cell burst keeps its mints.
static std::uint64_t mints_for_burst_double(std::uint64_t mints_since_mark, std::size_t dead_pairs,
                                            std::size_t dead_high_water) noexcept {
    if (dead_pairs > 0 && dead_pairs * 2 >= dead_high_water)
        return 0;
    return mints_since_mark;
}

bool Evaluator::reclaim_file_mode_unreachable(FileModeReclaimView& view) {
    if (in_startup_phase()) {
        constexpr std::uint64_t kStartupAllocDeferCap = 1ull << 16;
        constexpr std::uint64_t kStartupByteDeferCap = 8ull << 20;
        if (file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) <
                kStartupAllocDeferCap &&
            tw_closure_allocs_.load(std::memory_order_relaxed) < kStartupAllocDeferCap &&
            file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) < kStartupByteDeferCap)
            return false;
        end_startup_phase();
    }
    if (startup_phase_touched_.load(std::memory_order_acquire) &&
        !startup_phase_promoted_.load(std::memory_order_acquire))
        promote_startup_phase_();
    // Same destructive-GC predicate as compact_sweep. Do not also skip on
    // mutation_boundary_depth: a boundary held across cs.eval would disable
    // file-mode reclaim for the whole program.
    if (aura::gc_hooks::should_defer_destructive_gc())
        (void)aura::gc_hooks::reconcile_stale_gc_defer_bits();
    if (file_reclaim_active_ || aura::gc_hooks::should_defer_destructive_gc() ||
        has_panic_checkpoint() || codec_inflight_roots::collection_blocked())
        return false;
    inc_gc_abort();
    struct Active {
        bool& flag;
        explicit Active(bool& f)
            : flag(f) {
            flag = true;
        }
        Active(const Active&) = delete;
        Active& operator=(const Active&) = delete;
        Active(Active&&) = delete;
        Active& operator=(Active&&) = delete;
        ~Active() { flag = false; }
    } active(file_reclaim_active_);
    // Issue #5561: quiesce host frames and snapshot their slots before any
    // alloc lock. A nested or foreign pause stands the sweep down and does
    // not clear the outer flag.
    if (!aura_host_gc_begin())
        return false;
    struct HostGcEnd {
        ~HostGcEnd() { aura_host_gc_end(); }
    } host_gc_end;
    (void)host_gc_end;
    const std::uint64_t trace_fm_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_fm_wall_start_ms = aura::gc_trace::now_wall_ms();

    // Issue #4854: snapshot the channel slots the mark may settle. A slot
    // closed and recycled after this point has a different Channel* and is
    // kept; a channel created in a new slot is outside the snapshot bound.
    std::unordered_set<std::int64_t> live_channel_ids;
    std::vector<const void*> channels_at_mark;
    {
        std::scoped_lock lk(channels_mtx_);
        channels_at_mark.reserve(channels_.size());
        for (const auto& c : channels_)
            channels_at_mark.push_back(c.get());
    }

    // Issue #4768: keep every closure minted after the caller's stand-down
    // check (newborn). See aura_gc_sweep_publish_closure_hi.
    const std::uint64_t closure_hi_at_mark = aura_gc_sweep_published_closure_hi() != 0
                                                 ? aura_gc_sweep_published_closure_hi()
                                                 : closure_id_watermark();
    const PendingClosurePins pending_pins(*this);

    if (view.live_ir)
        view.live_ir->clear();
    if (view.live_ir_cells)
        view.live_ir_cells->assign(view.ir_cells.size(), 0);

    std::vector<EvalValue> roots;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        roots.reserve(cells_.size() + 4096);
        for (std::size_t i = 0; i < cells_.size(); ++i) {
            if (!cells_.slot_on_freelist(i))
                roots.push_back(cells_.load_slot(CellSlotId::from_size(i)));
        }
    }
    // Issue #6101: 去重扫描所有活跃 ExportTable，确保视图引用的模块导出值 100% GC 可达。
    std::unordered_set<const ExportTable*> visited_export_tables;
    auto push_export_table = [&](const std::shared_ptr<const ExportTable>& tbl) {
        if (!tbl || tbl->detached.load(std::memory_order_acquire))
            return;
        if (!visited_export_tables.insert(tbl.get()).second)
            return;
        for (const auto& entry : tbl->entries)
            roots.push_back(entry.value);
        for (const auto& tv : tbl->transitive_views) {
            if (tv.table && !tv.table->detached.load(std::memory_order_acquire) &&
                visited_export_tables.insert(tv.table.get()).second) {
                for (const auto& te : tv.table->entries)
                    roots.push_back(te.value);
            }
        }
    };
    auto push_export_views = [&](const std::vector<ExportTableView>& views) {
        for (const auto& v : views)
            push_export_table(v.table);
    };
    auto push_env = [&](const Env& e) {
        // Issue #4717: e may be the shared top env, appended by another body.
        auto bind_guard = e.lock_bindings_shared();
        // Issue #5433: bindings_ and bindings_symid_ mirror each other;
        // mark one array when the lengths agree, both only on a desync.
        const auto named = e.bindings();
        const auto sym = e.bindings_symid();
        if (named.size() == sym.size()) {
            for (const auto& b : sym)
                roots.push_back(b.second);
        } else {
            for (const auto& b : named)
                roots.push_back(b.second);
            for (const auto& b : sym)
                roots.push_back(b.second);
        }
        push_export_views(e.export_views());
    };
    for (const auto& [env_ptr, tbl] : module_export_tables_) {
        (void)env_ptr;
        push_export_table(tbl);
    }
    push_env(top_env());
    if (require_inject_env_)
        push_env(*require_inject_env_);
    for (Env* m : modules_) {
        if (m)
            push_env(*m);
    }
    // Issue #5057 AC3: FILE mode marks capture frames exactly like the
    // tree-walker sweep instead of rooting every frame. #4790 item 3 rooted
    // all frames because this path had no EnvId root set, which made a dead
    // capture frame survive until compact/truncate: the arena's budget was
    // cumulative allocation, not live frames. The root set here is:
    //   * frame 0 and the top / module / require-inject parent chains,
    //   * every live tree-walker Env on this thread (tw_frames: current,
    //     tail, pinned) plus its cap-snapshot source frames - the same
    //     hand-off #4481 / #4617 use for VALUES, now carrying EnvIds,
    //   * the env ids of the closures the mark reaches (absorbed below).
    // Foreign fiber bodies stand this sweep down before it starts, so the
    // frame snapshot cannot be raced by another allocator.
    std::size_t n_frames = 0;
    {
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        n_frames = env_frames_.size();
    }
    std::vector<std::uint8_t> live_frame(n_frames, 0);
    std::vector<std::uint8_t> frame_scanned(n_frames, 0);
    std::vector<EnvId> pending_frames;
    auto note_frame = [&](EnvId id) {
        if (id != NULL_ENV_ID)
            pending_frames.push_back(id);
    };
    std::unordered_set<const Env*> visited_envs;
    auto note_env_chain = [&](const Env* root) {
        const Env* cur = root;
        int hops = 0;
        while (cur && hops < 64) {
            if (!visited_envs.insert(cur).second)
                break;
            ++hops;
            // Issue #5784: parameters live on the stack Env (a top-level
            // lambda's capture frame is empty). Noting only parent_id left
            // that string unmarked; the sweep then swapped it to length 0
            // while string-ref was still walking it.
            push_env(*cur);
            note_frame(cur->parent_id());
            if (const auto& snap = cur->cap_snapshot()) {
                int sh = 0;
                for (auto sp = snap; sp && sh < 32; sp = sp->parent, ++sh) {
                    // A snapshot outlives its source frame: the frame may be
                    // past n_frames, or reused and cleared, while the copy
                    // still holds the string.
                    if (sp->bindings_.size() == sp->bindings_symid_.size()) {
                        for (const auto& b : sp->bindings_symid_)
                            roots.push_back(b.second);
                    } else {
                        for (const auto& b : sp->bindings_)
                            roots.push_back(b.second);
                        for (const auto& b : sp->bindings_symid_)
                            roots.push_back(b.second);
                    }
                    note_frame(sp->source_frame);
                    note_frame(sp->parent_id);
                }
            }
            cur = cur->parent();
        }
    };
    if (n_frames > 0)
        note_frame(static_cast<EnvId>(0));
    note_env_chain(&top_);
    if (require_inject_env_)
        note_env_chain(require_inject_env_);
    for (Env* m : modules_)
        if (m)
            note_env_chain(m);
    for (const Env* e : view.live_envs)
        if (e)
            note_env_chain(e);

    // Issue #4790 / #5784:
    // the capture-snapshot cache is NOT an additional root here.
    // note_env_chain already pushed the bindings of live stack
    // envs and the values of the snapshots those envs hold. Rooting the
    // whole cache resurrected every dead capture frame (#4787). A snapshot
    // is not always an exact copy of a frame this sweep will scan: the
    // source can be a newborn (id >= n_frames) or a reused slot whose
    // bindings were cleared after the copy.
    // Issue #4608: the intern caches hold string indices (symbol
    // names, quote literals, keywords). They are roots: a cached
    // index must never be released under the cache.
    {
        std::scoped_lock lock(alloc_storage_lock_);
        if (!error_values_.empty())
            roots.push_back(error_values_[0]);
        for (const auto& entry : short_str_cache_)
            roots.push_back(entry.second);
        for_each_string_intern_live([&roots](const EvalValue& v) { roots.push_back(v); });
        for_each_keyword_intern_live([&roots](const EvalValue& v) { roots.push_back(v); });
        // The float-literal intern holds boxed float-pool indices; root them
        // here too (the file-mode mark releases float slots the same way).
        for_each_float_intern_live([&roots](const EvalValue& v) { roots.push_back(v); });
        if (last_eval_current_result_)
            roots.push_back(*last_eval_current_result_);
    }
    // Issue #4632: a workspace that is not current keeps its define
    // closures only in the switch snapshot. The shared cells hold the
    // other workspace. Without this root the reclaim erases them and
    // the next switch reinstalls a dead closure id.
    for (const auto& snap : switch_define_snaps_) {
        for (const auto& e : snap.entries)
            roots.push_back(e.value);
    }
    // Issue #5294: read the hash mint serial BEFORE the codec roots are
    // collected. A table minted after this point has no root yet (the codec
    // is still building it), so the release must not judge it.
    std::uint64_t hash_mint_limit = 0;
    // Issue #4710: fiber:join result roots (finished-but-unjoined
    // fibers), the mirror of the tree-walker reclaim's hook. The
    // messaging partition installs the provider once its primitives are
    // registered; a program with no fibers pays one empty vector.
    {
        std::vector<std::int64_t> fiber_results;
        if (fiber_result_roots::collect(fiber_results) > 0) {
            roots.reserve(roots.size() + fiber_results.size());
            for (const auto raw : fiber_results)
                roots.push_back(EvalValue(raw));
        }
        // Issue #4849: uncommitted overlay writes live only in the COW
        // registry until commit. Without this root a pending list is
        // reclaimed and reused while the overlay still owns it, and the
        // commit publishes (()) or another object's data.
        std::vector<std::int64_t> overlay_pending;
        if (fiber_overlay_roots::collect(overlay_pending) > 0) {
            roots.reserve(roots.size() + overlay_pending.size());
            for (const auto raw : overlay_pending)
                roots.push_back(EvalValue(raw));
        }
        std::vector<std::int64_t> metrics_keys;
        if (metrics_intern_roots::collect(metrics_keys) > 0) {
            roots.reserve(roots.size() + metrics_keys.size());
            for (const auto raw : metrics_keys)
                roots.push_back(EvalValue(raw));
        }
    }

    // Issue #5294: collect the codec roots and sample the pair/string heaps
    // under one hold of the codec registry. A decode mints under that same
    // mutex (CreationGuard) before it publishes the slot. Releasing the mutex
    // between the collect and the size read let the inner cons land inside
    // the wipe limit without being a root: the outer list arrived as (1 ())
    // and the key string was swapped to empty (hash-ref missed, hash-length
    // stayed 1). A slot below the sample is already in the roots; a slot
    // minted after the sample is past it and is left alone. The serial limit
    // is read BEFORE the roots: a table minted after it is skipped by the
    // release. free_slot_snapshot locks the alloc mutex itself — do not hold
    // alloc_storage_lock_ across that call.
    std::size_t n_pairs = 0;
    std::size_t n_vecs = 0;
    std::size_t n_strings = 0;
    std::vector<std::uint8_t> free_at_mark;
    // Float-pool mark snapshot: high-water bounds the release to slots that
    // existed at the mark; the free-slot snapshot and mint limit tell the
    // release which slots were already reusable / re-minted / newborn.
    std::size_t n_floats = 0;
    std::vector<std::uint8_t> float_free_at_mark;
    std::uint64_t float_mint_limit = 0;
    std::size_t n_jit_strings = 0;
    std::vector<std::uint8_t> jit_string_free_at_mark;
    std::uint64_t jit_string_mint_limit = 0;
    {
        codec_inflight_roots::RegistryLock codec_registry;
        hash_mint_limit = hash_mint_serial_next_.load(std::memory_order_acquire);
        std::vector<std::int64_t> codec_values;
        if (codec_inflight_roots::collect(codec_values) > 0) {
            roots.reserve(roots.size() + codec_values.size());
            for (const auto raw : codec_values)
                roots.push_back(EvalValue(raw));
        }
        // Issue #4608: the size snapshot bounds the release to the slots that
        // existed when the mark started (a slot minted after is newborn and
        // stays live); the free-slot snapshot tells the release which slots
        // were already reusable (or re-minted since the mark).
        n_strings = string_heap_.size();
        string_mint_limit_at_mark_ = string_heap_.mint_serial_limit();
        free_at_mark = string_heap_.free_slot_snapshot();
        n_floats = static_cast<std::size_t>(aura_float_pool_high_water());
        aura_float_pool_free_snapshot(float_free_at_mark);
        float_mint_limit = aura_float_pool_mint_limit();
        n_jit_strings = static_cast<std::size_t>(aura_jit_pool_size());
        aura_jit_string_pool_free_snapshot(jit_string_free_at_mark);
        jit_string_mint_limit = aura_jit_string_pool_mint_limit();
        {
            std::scoped_lock lock(alloc_storage_lock_);
            drain_all_pair_tlabs_locked();
            n_pairs = pairs_.size();
            n_vecs = vector_heap_.size();
        }
    }
    // Issue #5924: sample the free flags with the slot bound; a cause minted
    // after the snapshot is newborn and never freed below.
    std::size_t n_errs_file_mode = 0;
    const auto err_free_at_mark_file_mode = primitive_error_free_snapshot(n_errs_file_mode);
    std::unordered_set<std::uint64_t> seen_ir;
    std::unordered_set<std::uint64_t> live_tw;

    std::vector<EvalValue> work;
    work.reserve(roots.size() + view.extra_roots.size());
    for (const auto& r : roots)
        work.push_back(r);
    for (const auto& r : view.extra_roots)
        work.push_back(r);
    // Issue #4597: snapshot the opaque heap before the walk. Slots minted
    // after this are newborn and must not be finalized. The walk does not mint.
    std::vector<std::uint32_t> opaque_gen;
    std::vector<std::uint8_t> opaque_free_at_mark;
    std::size_t n_opaque_file_mode = 0;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto gens = ffi_runtime_.opaque_generations();
        opaque_gen.assign(gens.begin(), gens.end());
        const auto frees = ffi_runtime_.opaque_free_flags();
        opaque_free_at_mark.assign(frees.begin(), frees.end());
        n_opaque_file_mode = opaque_heap_.size();
    }
    // Issue #4613: the hash-table slot snapshot (the table pointer per
    // slot) taken under the mark's own hash lock. The release compares
    // the slot's table against it, so a table re-minted (or grown)
    // between the mark and the release is left alone.
    // Issue #5057 AC3: fixed point over values, frame bindings and closure
    // env ids - the same loop reclaim_tw_unreachable runs. A frame marked
    // here keeps its bindings; a closure the mark reaches contributes its
    // env_id, whose frame and parent chain become live.
    std::vector<FlatHashTable*> hash_at_mark;
    std::unordered_set<std::uint64_t> expanded;
    std::size_t n_hashes_file_mode = 0;
    {
        std::scoped_lock hash_lock(hash_tables_mtx_);
        n_hashes_file_mode = g_hash_tables.size();
        hash_at_mark.assign(g_hash_tables.begin(), g_hash_tables.end());
    }
    // Issue #6134: unified GcMarkRegistry sized via AllHeapKinds.
    GcMarkRegistry marks;
    marks.reset_all_exact(GcHeapBoundsProvider{
        .n_pairs = n_pairs,
        .n_jit_pairs = static_cast<std::size_t>(aura_pair_jit_high_water() - aura_pair_jit_base()),
        .n_vecs = n_vecs,
        .n_cells = cells_.size(),
        .n_errs = n_errs_file_mode,
        .n_strings = n_strings,
        .n_floats = n_floats,
        .n_jit_strings = n_jit_strings,
        .n_hashes = n_hashes_file_mode,
        .n_opaque = n_opaque_file_mode,
    });
    auto& seen_pair = marks.marks<HeapKind::Pair>();
    auto& seen_jit_pair = marks.marks<HeapKind::JitPair>();
    auto& seen_vec = marks.marks<HeapKind::Vector>();
    auto& seen_hash = marks.marks<HeapKind::Hash>();
    auto& seen_ev_cell = marks.marks<HeapKind::Cell>();
    auto& seen_err = marks.marks<HeapKind::Error>();
    auto& seen_string = marks.marks<HeapKind::String>();
    auto& seen_float = marks.marks<HeapKind::Float>();
    auto& seen_jit_string = marks.marks<HeapKind::JitString>();
    auto& seen_opaque = marks.marks<HeapKind::Opaque>();
    auto absorb = [&](std::vector<EnvId>& ids) {
        if (ids.empty())
            return;
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        // Issue #5784: a frame minted after the snapshot is past n_frames.
        // Sweep keeps that range (newborn). Scanning it marks an old string
        // stored only in the new frame; skipping it freed the slot.
        if (live_frame.size() < env_frames_.size()) {
            const std::size_t grown = env_frames_.size();
            live_frame.resize(grown, 0);
            frame_scanned.resize(grown, 0);
        }
        std::vector<EnvId> queue;
        queue.swap(ids);
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            const EnvId id = queue[qi];
            if (id == NULL_ENV_ID || static_cast<std::size_t>(id) >= live_frame.size())
                continue;
            if (frame_scanned[id])
                continue;
            frame_scanned[id] = 1;
            live_frame[id] = 1;
            const EnvFrame& fr = env_frames_[id];
            // Issue #5433: aligned mirrors need one walk, not two.
            if (fr.bindings_.size() == fr.bindings_symid_.size()) {
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            } else {
                for (const auto& b : fr.bindings_)
                    work.push_back(b.second);
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            }
            const EnvId parent = fr.parent_id;
            if (parent != NULL_ENV_ID && static_cast<std::size_t>(parent) < live_frame.size() &&
                !frame_scanned[parent])
                queue.push_back(parent);
        }
    };
    absorb(pending_frames);
    FileModeMarkContext mark_ctx{work,        seen_pair,     seen_jit_pair,   seen_vec,
                                 seen_hash,   seen_ev_cell,  seen_err,        seen_ir,
                                 live_tw,     view,          pairs_,          vector_heap_,
                                 cells_,      error_values_, seen_opaque,     opaque_gen,
                                 seen_string, seen_float,    live_channel_ids};
    mark_ctx.seen_jit_string = &seen_jit_string;
    mark_ctx.init_fast_ptrs(vector_layout_);
    if (gc_verify_enabled()) {
        mark_ctx.verify_counter = &gc_verify_shared_to_private_;
        mark_ctx.pair_owner = &pairs_;
        mark_ctx.vec_owner = &vector_arena_owner_;
        mark_ctx.cell_owner = &cells_;
        mark_ctx.string_owner = &string_arena_owner_;
    }
    std::vector<std::uint64_t> pending_closures;
    mark_ctx.pending_closures = &pending_closures;
    seed_pinned_closures_5535(closures_shards_, pending_pins, pending_closures);
    // Issue #5518 phase 2: every registered execution context (parked fibers
    // and thread fallbacks) exposes its slot mirrors; fold them into the same
    // mark so a pair only a frame holds survives. Captureless lambda -> the
    // C callback the runtime expects.
    scan_jit_and_raii_roots_6135(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_jit_child(types::EvalValue{raw},
                                        *static_cast<FileModeMarkContext*>(ud));
        },
        &mark_ctx);
    if (aura_pair_roots_overflowed() != 0) [[unlikely]] {
        const std::size_t n_cons = std::min(mark_ctx.seen_pair.size(), mark_ctx.pairs.size());
        for (std::size_t ci = 0; ci < n_cons; ++ci) {
            if (!mark_ctx.pairs.slot_on_freelist(ci))
                file_reclaim_mark_child(types::EvalValue{static_cast<std::int64_t>((ci << 6) | 1u)},
                                        mark_ctx);
        }
    }
    aura_host_gc_for_each_snapshot(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_child(types::EvalValue{raw}, *static_cast<FileModeMarkContext*>(ud));
        },
        &mark_ctx);
    {
        std::size_t traced = 0;
        for (int guard = 0; guard < 1000000; ++guard) {
            {
                std::scoped_lock hash_lock(hash_tables_mtx_);
                while (traced < work.size()) {
                    file_reclaim_mark_value(work[traced++], mark_ctx);
                }
            }
            std::vector<EnvId> more;
            // Issue #5535: expand the closures this pass made live. The
            // registry walk that frees the dead set stays in the sweep below.
            expand_pending_closures_5535(closures_shards_, pending_closures, expanded, pending_pins,
                                         live_tw, seen_ir, more,
                                         [](std::uint64_t id) { return closures_shard_index(id); });
            if (more.empty() && pending_closures.empty())
                break;
            const auto work_mark = work.size();
            absorb(more);
            if (work.size() == work_mark && pending_closures.empty())
                break;
        }
    }
    const std::uint64_t trace_fm_mark_end_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_fm_mark_wall_end_ms = aura::gc_trace::now_wall_ms();
    aura::gc_trace::record_stw_phase("mark", "ir_reclaim", trace_fm_start_us, trace_fm_mark_end_us,
                                     trace_fm_wall_start_ms, trace_fm_mark_wall_end_ms,
                                     static_cast<std::uint64_t>(work.size()), 0);

    // Issue #4891: owner stamps of the closures swept below are dropped when
    // this goes out of scope — after the shard locks (never nested).
    SweptClosureStamps swept_stamps(*this);
    {
        aura::compiler::lock_order::AuditScope lo_closures(
            aura::compiler::lock_order::Level::Closures);
        std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        bump_closures_apply_epoch();
        for (auto& cl_sh : closures_shards_) {
            for (auto it = cl_sh.map.begin(); it != cl_sh.map.end();) {
                const auto id = it->first;
                if (pending_pins(id) || id >= closure_hi_at_mark || live_tw.contains(id) ||
                    seen_ir.contains(id) || it->second.arena_frame_id != 0) {
                    ++it;
                    continue;
                }
                invalidate_closure_lifetime(it->second);
                swept_stamps.note(it->first);
                it = cl_sh.map.erase(it);
            }
        }
    }

    // Issue #5057 AC3: reclaim the frames the mark did not reach. Same
    // snapshot rule as the tree-walker sweep: a frame allocated after the
    // mark (>= n_frames) is another fiber's newborn and is kept.
    std::vector<EnvId> dead_snaps;
    {
        std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> ef_barrier;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            ef_barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
        std::unique_lock<std::shared_mutex> wlock(env_frames_mtx_);
        if (env_frame_on_freelist_.size() < env_frames_.size())
            env_frame_on_freelist_.resize(env_frames_.size(), 0);
        std::vector<EnvId> rebuilt;
        rebuilt.reserve(env_frames_.size());
        std::size_t newly = 0;
        for (std::size_t i = 0; i < env_frames_.size(); ++i) {
            const bool live = i < live_frame.size() && live_frame[i] != 0;
            const bool newborn = i >= n_frames;
            if (live || newborn) {
                env_frame_on_freelist_[i] = 0;
                continue;
            }
            if (!env_frame_on_freelist_[i]) {
                EnvFrame& fr = env_frames_[i];
                if (fr.is_tlab_spare()) {
                    fr.set_tlab_spare(false);
                } else {
                    fr.invalidate_lookup_index();
                    fr.bindings_.clear();
                    fr.bindings_symid_.clear();
                    fr.bindings_linear_ownership_state_.clear();
                    fr.pool_ = nullptr;
                    fr.live_safe_top_ = false; // Issue #5059
                    fr.version_ = INVALID_VERSION;
                    ++newly;
                }
            }
            env_frame_on_freelist_[i] = 1;
            const auto id = static_cast<EnvId>(i);
            rebuilt.push_back(id);
            dead_snaps.push_back(id);
        }
        // Issue #5100: a frame already on the freelist is not reclaimed again.
        // Counting the whole dead set on every pass made the counter grow
        // with (sweeps × live slots) during fiber churn.
        env_frame_reclaimed_total_.fetch_add(newly, std::memory_order_relaxed);
        env_frame_reuse_ = std::move(rebuilt);
        env_frame_tlab_epoch_.fetch_add(1, std::memory_order_release);
    }
    if (!dead_snaps.empty()) {
        for (const EnvId id : dead_snaps) {
            auto& cs = cap_snap_shard(id);
            std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
            cs.cap_snap_cache_.erase(id);
        }
        cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
    }

    // Issue #4608: release the string slots the mark found
    // unreachable. They go on the heap's free list, so the next mint
    // reuses a slot instead of growing the heap — a loop that mints
    // and drops strings keeps a flat heap (and a flat RSS) instead of
    // one slot per minted string.
    const auto live_strings = release_unreachable_string_slots(seen_string, free_at_mark);
    // Issue #4613: release the hash tables the mark found unreachable.
    // The table's block is freed and the slot goes on the hash free
    // list, so the next (hash) mint reuses the slot instead of leaking
    // the block (a 32-slot table is ~560 bytes). A table this
    // evaluator did not mint is left alone.
    std::uint64_t live_hash_bytes = 0;
    const auto live_hash_units =
        release_unreachable_hash_tables(seen_hash, hash_at_mark, hash_mint_limit, &live_hash_bytes);
    // Release the float-pool slots the mark found unreachable. Only slots
    // this Evaluator owns are freed (a second serve session's boxes stay).
    // The dead slots go on the pool free list, so the next aura_alloc_float
    // reuses a slot instead of growing the pool — a general-path float loop
    // keeps a flat pool (and a flat RSS) instead of one slot per op.
    const auto live_floats = aura_float_pool_release_unmarked(
        seen_float, float_free_at_mark,
        AuraPoolSweepWindow{.mint_limit = float_mint_limit, .owner_tenant = capability_tenant_id_});


    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto voidv = types::make_void();
        pair_reuse_freelist_.clear();
        const auto pair_n = std::min(n_pairs, pairs_.size());
        // Issue #4474: reachable counts drive the dynamic reclaim triggers.
        std::size_t live_pairs = 0;
        for (std::size_t i = 0; i < pair_n; ++i) {
            if (seen_pair.is_live(i) || pairs_.owner_at(i) != 0) {
                seen_pair.force_old_in_sweep(i, GcMarkStage::Sweeping);
                pairs_.clear_slot_freelist(i);
                ++live_pairs;
                continue;
            }
            if (!pairs_.slot_on_freelist(i)) {
                (void)pairs_.store_slot(PairSlotId::from_size(i), Pair{voidv, voidv});
                if (i < g_pair_slots.size() && g_pair_slots[i]) {
                    static const bool trace_void_5518 =
                        std::getenv("AURA_PAIR_GC_TRACE") != nullptr;
                    if (trace_void_5518)
                        std::fprintf(stderr, "[5518] pairs-void id=%zu\n", i);
                    g_pair_slots[i]->car = voidv.val;
                    g_pair_slots[i]->cdr = voidv.val;
                }
            }
            pairs_.set_slot_freelist(i);
            pair_reuse_freelist_.push_back(i);
        }
        trim_pair_tail_after_reclaim(seen_pair.span(), n_pairs);
        // Issue #5518 phase 2: reclaim JIT heap pairs. Armed only in root
        // mode, and only when every active native frame is rooted in THIS
        // thread (global count == this thread's root depth); another
        // thread's frame would have roots this mark cannot see. Unmarked
        // ids above the evaluator index space are dead: clear the cell,
        // hand the slot to the thread free list, recycle the id.
        // Issue #5518: global gate now that every context is registered:
        // every live native frame must have pushed its mirror somewhere.
        if (aura_pair_gc_armed() && aura_jit_frames_active() == aura_pair_roots_total_depth()) {
            const std::uint64_t jit_base = aura_pair_jit_base();
            const std::size_t jit_n = std::min<std::size_t>(
                static_cast<std::size_t>(aura_pair_jit_high_water() - jit_base),
                seen_jit_pair.size());
            for (std::size_t jx = 0; jx < jit_n; ++jx) {
                if (seen_jit_pair.is_live(jx))
                    continue;
                const std::size_t id = static_cast<std::size_t>(jit_base) + jx;
                PairSlot* jit_slot = g_pair_slots[id];
                if (!jit_slot)
                    continue;
                if (g_pair_slots.load_tenant(id) != capability_tenant_id_)
                    continue;
                if (g_pair_slots.release(id, jit_slot)) {
                    static const bool trace5518 = std::getenv("AURA_PAIR_GC_TRACE") != nullptr;
                    if (trace5518)
                        std::fprintf(stderr, "[5518] jit-sweep free id=%zu frames=%llu roots=%u\n",
                                     id, static_cast<unsigned long long>(aura_jit_frames_active()),
                                     aura_pair_roots_depth());
                    aura_pair_slot_free(jit_slot);
                    aura_pair_id_recycle(id);
                }
            }
            (void)aura_jit_string_pool_release_unmarked_range(
                seen_jit_string, jit_string_free_at_mark,
                AuraPoolSweepWindow{
                    .mint_limit = jit_string_mint_limit, .begin_idx = 0, .end_idx = n_jit_strings},
                nullptr);
        }
        if (vector_on_freelist_.size() < n_vecs)
            vector_on_freelist_.resize(n_vecs, 0);
        vector_reuse_freelist_.clear();
        const auto vec_n = std::min(n_vecs, vector_heap_.size());
        std::size_t live_vecs = 0;
        for (std::size_t i = 0; i < vec_n; ++i) {
            if (seen_vec.is_live(i) ||
                (i < vector_arena_owner_.size() && vector_arena_owner_[i] != 0)) {
                vector_on_freelist_[i] = 0;
                ++live_vecs;
                continue;
            }
            if (!vector_on_freelist_[i]) {
                if (vector_slot(VectorSlotId::from_size(i)).capacity() > 64)
                    vector_slot(VectorSlotId::from_size(i)).clear_and_release();
                else
                    vector_slot(VectorSlotId::from_size(i)).clear();
            }
            vector_on_freelist_[i] = 1;
            vector_reuse_freelist_.push_back(i);
        }
        trim_vector_tail_after_reclaim(seen_vec.span(), n_vecs);
        // Issue #4525: capture the burst rate the mark fired on before
        // the reset — note_live_set uses it to detect allocation bursts.
        const auto mints_at_mark = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
        file_heap_allocs_since_reclaim_.store(0, std::memory_order_relaxed);
        // Issue #4474: the mark just walked the heap — scale the next
        // reclaim triggers from the reachable set (live/8, clamped).
        // Issue #4608: the live string slots count too — the string
        // heap is part of the walked heap now.
        // Issue #4613: the live hash tables count too - the hash table
        // walk is part of the mark.
        // Issue #5292: free slots are still scanned. A fiber exit mark
        // sees them with a reset mint counter, so count them here.
        // Issue #5924: free unmarked error causes (slot 0 never).
        (void)sweep_primitive_error_store(seen_err, n_errs_file_mode, err_free_at_mark_file_mode);
        std::size_t live_cells_mark = 0;
        for (const Mark m : seen_ev_cell.span())
            live_cells_mark += is_live(m) ? 1 : 0;
        const std::size_t dead_pairs = reclaim_dead_slots(n_pairs, live_pairs);
        const std::size_t dead_high_water =
            dead_pairs + reclaim_dead_slots(n_vecs, live_vecs) +
            reclaim_dead_slots(n_strings, live_strings) +
            reclaim_dead_slots(n_floats, static_cast<std::size_t>(live_floats)) +
            reclaim_dead_slots(seen_ev_cell.size(), live_cells_mark);
        note_live_set_for_reclaim_trigger(
            live_pairs + live_vecs + live_strings + live_hash_units +
                static_cast<std::size_t>(live_floats),
            mints_for_burst_double(mints_at_mark, dead_pairs, dead_high_water), dead_high_water);
        // Keep the closure-churn flag per-cycle for the next window, matching
        // the tree-walker finalize arms.
        tw_closure_allocs_.store(0, std::memory_order_relaxed);
    }
    // Issue #4597: finalize unreachable handles once, after every lock is
    // dropped. file_reclaim_active_ stays set until this function returns,
    // so a finalizer that re-enters Aura does not re-enter reclaim.
    std::vector<std::pair<void*, void*>> native_fins;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        ffi_runtime_.keep_newborn_opaques(seen_opaque.mut_span(), opaque_gen, opaque_free_at_mark);
        ffi_runtime_.mark_live_view_owners(seen_opaque.mut_span());
        native_fins = ffi_runtime_.take_unreachable_handles(opaque_heap_, seen_opaque.span());
        // Issue #5711: dead views (std/bytes slices) give their slot back.
        (void)ffi_runtime_.recycle_unreachable_views(opaque_heap_, seen_opaque.span());
    }
    for (const auto& fp : native_fins)
        FFIRuntime::run_native_finalizer(fp.first, fp.second);
    // Issue #4854: settle channels whose tagged id no live value names.
    (void)sweep_unreachable_channels_4854(channels_, channels_free_, channels_mtx_,
                                          channels_at_mark, std::move(live_channel_ids));
    const std::uint64_t trace_fm_end_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_fm_wall_end_ms = aura::gc_trace::now_wall_ms();
    aura::gc_trace::record_stw_phase("sweep", "ir_reclaim", trace_fm_mark_end_us, trace_fm_end_us,
                                     trace_fm_mark_wall_end_ms, trace_fm_wall_end_ms);
    aura::gc_trace::record_stw_phase("total", "ir_reclaim", trace_fm_start_us, trace_fm_end_us,
                                     trace_fm_wall_start_ms, trace_fm_wall_end_ms);
    return true;
}

// Issue #4474: scale the next reclaim triggers from the live set the
// mark just walked. The mark is a full-heap pass (seen_* vectors sized
// by the heap), so firing it every 128 allocations costs O(live) per
// alloc on large heaps — the #4474 measurements showed 1.7–2.8x on
// alloc-heavy loops. live/8 keeps one mark per live/8 allocations;
// live set; the 128 floor preserves the #4459 small-heap cadence.
// Issue #4474 third reopen: the old fixed 32768 cap froze the window
// above ~1M live objects, so the mark amortized over at most 32768
// allocations and per-alloc cost grew linearly with the live heap
// again (~3x at 3M live cells). The clamp is now heap-proportional —
// reclaim_trigger_burst_ceiling_for = max(32768, live/4) — which the live/8
// scaling itself never reaches; it only bounds the burst escalation
// below, so garbage between reclaims grows with the heap (bounded at
// ~live/4) while the amortized mark cost per allocation stays ~32.
// Issue #4525 spike + burst rebalance: the #4525 measurements showed
// pure-float loops fire ZERO marks (boxed floats are bump-allocated in
// the runtime float pool, outside the mark heap, so boxed-scalar
// allocation is already decoupled from the window), while let/cons
// burst loops whose objects die young re-fire the mark at the 128
// floor cadence forever — 1562 marks for a 200k-iteration let-cell
// loop (~0.38ms each, +15% wall). When the mark fired on the file-heap
// window and less than half the window's mints survived (live*2 <
// mints), the loop is allocation-burst-shaped: the next window doubles
// so mark frequency decouples from the mint rate. Small-heap bursts
// still clamp at the fixed 32768 (the #4525 guarantee); a large-heap
// burst escalates up to live/4 instead of breaking the amortization.
// Issue #5292: dead_high_water joins the basis before the divide. Burst
// doubling still keys off the reachable set alone — a fiber's exit mark
// has a reset mint counter, so the double does not fire, and the dead
// slots are what lifts the window off the 128 floor.
void Evaluator::note_live_set_for_reclaim_trigger(const std::size_t live_objects,
                                                  const std::uint64_t mints_since_mark,
                                                  const std::size_t dead_high_water) noexcept {
    const auto span =
        static_cast<std::uint64_t>(live_objects) + static_cast<std::uint64_t>(dead_high_water);
    const auto scaled = span / kReclaimTriggerDivisor + kReclaimTriggerFloor;
    auto next = scaled;
    // Closure allocation is the pacing signal for env-frame capture churn.
    // Growing the window there delays the full sweep that returns capture
    // frames and lets small-heap fiber churn reach the ceiling (CI: live
    // frames grew past the bound). Pair/cell-only burst loops still double.
    // Issue #6080: judge closure churn by actual closure pressure rather than
    // vetoing burst doubling on any single closure allocation.
    const auto cl_allocs = tw_closure_allocs_.load(std::memory_order_relaxed);
    const bool closure_churn = cl_allocs >= 256 || (file_heap_allocs_trigger_ > 0 &&
                                                    cl_allocs * 4 >= file_heap_allocs_trigger_);
    if (!closure_churn && mints_since_mark >= file_heap_allocs_trigger_ &&
        static_cast<std::uint64_t>(live_objects) * 2 < mints_since_mark)
        next = std::max(next, static_cast<std::uint64_t>(file_heap_allocs_trigger_) * 2);
    // A full trace scans the retained graph even with a single mutator. In a
    // running incremental cycle the retained set can shrink between marks.
    // Leave headroom above the live/8 allocation window so that ordinary
    // churn does not repeatedly collapse the window back to live/8.
    const bool incremental_churn = inc_gc_active_.load(std::memory_order_relaxed) &&
                                   dead_high_water > 0 && dead_high_water <= live_objects / 3;
    if (live_objects >= 16384 && (incremental_churn || (dead_high_water * 8 < live_objects &&
                                                        aura_fiber_bodies_running_other() > 0))) {
        next = std::max(next, static_cast<std::uint64_t>(live_objects) / 4);
    }
    // Issue #6162: high-survival build-up adaptation. The parameters are the
    // last completed mark's live set, mints and dead high-water. A large live
    // set with low dead-slot share and high allocation survival may expand
    // the next window to live/2; closure churn and any heap/RSS pressure keep
    // the existing (smaller) policy and never delay urgent reclamation.
    const bool high_survival_candidate =
        live_objects >= kHighSurvivalMinLive && !closure_churn &&
        dead_high_water <= live_objects / kHighSurvivalDeadDivisor &&
        (mints_since_mark > 0 || dead_high_water > 0) &&
        (mints_since_mark == 0 || mints_since_mark <= live_objects);
    const bool slo_enabled = aura::gc_slo::slo_pace_enabled();
    aura::heap_budget::Snapshot hb{};
    bool have_hb = false;
    if (high_survival_candidate || slo_enabled) {
        hb = aura::heap_budget::snapshot();
        have_hb = true;
    }
    bool high_survival_expanded = false;
    if (high_survival_candidate && have_hb) {
        const bool mem_pressure = gc_defer_backpressure_.load(std::memory_order_relaxed) ||
                                  hb.pressure || hb.exceeded || hb.allocation_failed ||
                                  hb.level != aura::heap_budget::MemoryPressure::Normal ||
                                  hb.utilization_pct >= kHighSurvivalRssCapPct;
        if (!mem_pressure) {
            const auto target =
                static_cast<std::uint64_t>(live_objects) / kHighSurvivalWindowDivisor;
            next = std::max(next, std::min(target, reclaim_trigger_ceiling_for(live_objects)));
            high_survival_expanded = true;
        }
    }
    if (slo_enabled) {
        const auto psum = aura::gc_trace::snapshot_summary();
        aura::gc_slo::SloPacerInput slo_in;
        slo_in.live_objects = live_objects;
        slo_in.dead_objects = dead_high_water;
        slo_in.mints_since_mark = mints_since_mark;
        slo_in.stw_p50_us = psum.stw_p50_us;
        slo_in.stw_p95_us = psum.stw_p95_us;
        slo_in.stw_ratio_bp = psum.stw_ratio_bps;
        slo_in.base_slice_us = gc_pacer_target_pause_us();
        slo_in.rss_utilization_pct = hb.utilization_pct;
        slo_in.closure_churn = closure_churn;
        slo_in.mem_pressure =
            gc_defer_backpressure_.load(std::memory_order_relaxed) || hb.pressure || hb.exceeded;
        const auto slo_out =
            aura::gc_slo::global_pacer().step_with_clock(slo_in, aura::gc_trace::now_steady_us());
        next =
            std::max<std::uint64_t>(kReclaimTriggerFloor, (next * slo_out.window_mult_pct) / 100);
    }
    const auto ceiling = reclaim_trigger_ceiling_for(live_objects);
    if (!high_survival_expanded)
        next = std::min<std::uint64_t>(next, reclaim_trigger_burst_ceiling_for(live_objects));
    const auto clamped = static_cast<std::uint32_t>(std::min<std::uint64_t>(next, ceiling));
    tw_closure_allocs_trigger_ = clamped;
    file_heap_allocs_trigger_ = clamped;
    // Issue #6060: baseline for the cooldown snooze's cell-pool growth check.
    tw_cell_slots_at_mark_.store(cells_.size(), std::memory_order_relaxed);
    // Issue #5789: the cooldown cap is taken from this trigger, not from a
    // later snooze. Drop the snapshot so the next cooldown re-reads it.
    tw_cooldown_alloc_cap_.store(0, std::memory_order_relaxed);
    tw_cooldown_bytes_cap_.store(0, std::memory_order_relaxed);
    // Issue #4474: window invariants (assertion face of the decl-site post).
    contract_assert(tw_closure_allocs_trigger_.load(std::memory_order_relaxed) >=
                        kReclaimTriggerFloor &&
                    tw_closure_allocs_trigger_.load(std::memory_order_relaxed) <= ceiling);
    contract_assert(file_heap_allocs_trigger_ ==
                    tw_closure_allocs_trigger_.load(std::memory_order_relaxed));
    // Issue #5722: a successful mark cleared the deferred-reclaim debt.
    reset_gc_defer_backpressure();
}

// 2026-12-09: bound the shard-lock acquisition the in-epoch sweeps do.
//
// The collector takes the shards while the parked bodies are stopped. A body
// that parked while holding one (a walker safepoint can be reached from a
// path that holds a shard lock) would block that acquisition forever: the
// collector then never releases the epoch, so every parked body waits
// forever as well. dist saw exactly that shape - the #5761 env-frame
// regression's child sat >200 s (its fiber:join ceiling is 200 s, as is the
// harness' per-run cap) while its private_heap sibling finished in 64 s.
//
// A shard that does not come within the bound is deferred: nothing of it is
// swept this epoch, which only retains its dead entries until the next
// collect (a reused frame id is re-initialized by the allocator; a retained
// closure is re-judged next cycle). The alternative, blocking, trades a
// bounded retention for a process-wide stall.
namespace {
    constexpr auto kTwSweepShardLockBound = std::chrono::milliseconds(20);

    // libstdc++'s shared_mutex is not TimedLockable (no try_lock_for), so the
    // bound is a bounded try_lock loop: short sleeps, never a blocking lock().
    bool tw_sweep_shard_try_lock(std::unique_lock<std::shared_mutex>& lk, const char* what,
                                 std::size_t shard) noexcept {
        const auto deadline = std::chrono::steady_clock::now() + kTwSweepShardLockBound;
        for (;;) {
            try {
                if (lk.try_lock())
                    return true;
            } catch (...) {
                // [SILENCE-PRIM-#5761] shared_mutex::try_lock can only report
                // a system_error here (no owner-deadlock detection on this
                // path); a failed attempt is the same outcome as a missed
                // shard - the caller defers it.
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        // One line per process: a deferral is a real signal (the sweep could
        // not take a shard at the stop) and would otherwise be invisible.
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true, std::memory_order_relaxed))
            std::fprintf(stderr,
                         "[gc] %s sweep: shard %zu stayed locked for >%lld ms at the "
                         "stop; deferred to the next collect\n",
                         what, shard, static_cast<long long>(kTwSweepShardLockBound.count()));
        return false;
    }
} // namespace

// Issue #6087 (G3): dead closures are unreachable at the mark snapshot and
// ClosureId is monotonic (newborn ids >= job.hi are skipped), so we do not
// hold all 16 closure shard locks across tw_stw_release.
void Evaluator::tw_closure_sweep_lock(TwSweepDeferred& /*d*/) {}

// Issue #5761 / #6087 (G3): bounded-batch closure sweep after tw_stw_release.
// 1. Pre-build a compact O(1) live bitmap outside any shard lock so scanning
//    avoids 3 unordered_set hash probes per closure under lock.
// 2. Scan each shard under shared_lock (non-blocking for concurrent
//    apply_closure readers) to collect dead ids; skip shards with 0 dead ids.
// 3. Extract dead nodes in bounded batches of 64 under unique_lock, releasing
//    between batches so mutators interleave without tail-latency spikes.
void Evaluator::tw_closure_sweep_run(TwSweepDeferred& d) {
    auto& job = d.closure_sweep;
    if (!job.armed)
        return;
    job.armed = false;

    constexpr std::uint64_t kMaxBitmapSpan = 1ULL << 22; // 4M ids = 512 KiB
    const bool use_bitmap =
        (job.hi > job.pin_freeze) && ((job.hi - job.pin_freeze) <= kMaxBitmapSpan);
    std::vector<std::uint64_t> live_bits;
    const std::uint64_t base = job.pin_freeze;
    if (use_bitmap) {
        const std::uint64_t span = job.hi - base;
        live_bits.assign(static_cast<std::size_t>((span + 63ULL) >> 6), 0ULL);
        auto mark_bit = [&](std::uint64_t id) noexcept {
            if (id >= base && id < job.hi) {
                const std::uint64_t rel = id - base;
                live_bits[static_cast<std::size_t>(rel >> 6)] |= (1ULL << (rel & 63ULL));
            }
        };
        for (const auto id : job.pinned)
            mark_bit(id);
        for (const auto id : job.live_tw)
            mark_bit(id);
        for (const auto id : job.seen_ir)
            mark_bit(id);
    }

    const auto is_live_id = [&](std::uint64_t id) -> bool {
        if (id < job.pin_freeze || id >= job.hi)
            return true;
        if (use_bitmap) {
            const std::uint64_t rel = id - base;
            return ((live_bits[static_cast<std::size_t>(rel >> 6)] >> (rel & 63ULL)) & 1ULL) != 0;
        }
        return job.pinned.contains(id) || job.live_tw.contains(id) || job.seen_ir.contains(id);
    };

    constexpr std::size_t kClosureExtractBatch = 64;
    std::size_t total_extracted = 0;
    {
        // Issue #4891: owner stamps of the swept closures are dropped when
        // this goes out of scope — after the shard locks (never nested).
        SweptClosureStamps swept_stamps(*this);
        std::vector<ClosureId> dead_ids;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i) {
            dead_ids.clear();
            {
                std::shared_lock<std::shared_mutex> rlock(closures_shards_[cl_i].mu);
                const auto& map = closures_shards_[cl_i].map;
                for (const auto& kv : map) {
                    const auto id = kv.first;
                    if (is_live_id(id) || kv.second.arena_frame_id != 0)
                        continue;
                    dead_ids.push_back(id);
                }
            }
            if (dead_ids.empty())
                continue;
            for (std::size_t off = 0; off < dead_ids.size(); off += kClosureExtractBatch) {
                const std::size_t end = std::min(dead_ids.size(), off + kClosureExtractBatch);
                aura::compiler::lock_order::AuditScope lo_closures(
                    aura::compiler::lock_order::Level::Closures);
                std::unique_lock<std::shared_mutex> wlock(closures_shards_[cl_i].mu);
                auto& map = closures_shards_[cl_i].map;
                for (std::size_t k = off; k < end; ++k) {
                    auto it = map.find(dead_ids[k]);
                    if (it == map.end() || it->second.arena_frame_id != 0)
                        continue;
                    invalidate_closure_lifetime(it->second);
                    swept_stamps.note(dead_ids[k]);
                    d.closures.push_back(map.extract(it));
                    ++total_extracted;
                }
            }
        }
        if (total_extracted > 0) {
            bump_closures_apply_epoch();
            drop_apply_closure_tls();
        }
        job.locks.clear();
        job.held.clear();
    }
    job.pinned.clear();
    job.live_tw.clear();
    job.seen_ir.clear();
}

// Issue #6087 (G3): dead frames are withheld from env_frame_reuse_ until
// cleared by tw_frame_sweep_run, so no mutator can reuse or read them and we
// do not hold all 16 env shard locks across tw_stw_release.
void Evaluator::tw_frame_sweep_lock(TwSweepDeferred& /*d*/) {}

// Issue #5761 / #6087 (G3): clear dead frames in bounded batches per shard
// after tw_stw_release, releasing the shard lock between batches, then publish
// the cleared ids onto env_frame_reuse_ so mutators can allocate them safely.
void Evaluator::tw_frame_sweep_run(TwSweepDeferred& d) {
    auto& job = d.frame_sweep;
    if (!job.armed)
        return;
    job.armed = false;
    std::array<std::vector<EnvId>, kEnvFramesShardCount> by_shard;
    for (const EnvId id : job.dead)
        by_shard[env_frame_shard_index(id)].push_back(id);
    constexpr std::size_t kFrameClearBatch = 64;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i) {
        const auto& shard_dead = by_shard[ef_i];
        if (shard_dead.empty())
            continue;
        for (std::size_t off = 0; off < shard_dead.size(); off += kFrameClearBatch) {
            const std::size_t end = std::min(shard_dead.size(), off + kFrameClearBatch);
            std::unique_lock<std::shared_mutex> lk(env_frame_shards_[ef_i].mu);
            const std::size_t n_frames = env_frames_.size();
            for (std::size_t k = off; k < end; ++k) {
                const EnvId id = shard_dead[k];
                if (id >= n_frames)
                    continue;
                EnvFrame& fr = env_frames_[id];
                fr.invalidate_lookup_index();
                fr.bindings_.clear();
                fr.bindings_symid_.clear();
                fr.bindings_linear_ownership_state_.clear();
                fr.pool_ = nullptr;
                fr.live_safe_top_ = false; // Issue #5059
                fr.version_ = INVALID_VERSION;
            }
        }
    }
    if (!job.dead.empty()) {
        std::scoped_lock<std::mutex> alloc_lock(env_frame_alloc_mtx_);
        env_frame_reuse_.reserve(env_frame_reuse_.size() + job.dead.size());
        for (const EnvId id : job.dead)
            env_frame_reuse_.push_back(id);
    }
    job.locks.clear();
    job.held.clear();
    job.dead.clear();
}

// Issue #5761: unlink the capture snapshots of the freelisted frames after
// the release, a short chunk at a time so the call path's shared reads of
// the cache wait for one chunk at most. An entry built for an id reused in
// the meantime may be dropped too; the next call rebuilds it.
void Evaluator::tw_cap_snap_sweep_run(TwSweepDeferred& d) {
    constexpr std::size_t kChunk = 512;
    const auto& ids = d.snap_ids;
    for (std::size_t at = 0; at < ids.size(); at += kChunk) {
        const std::size_t end = std::min(ids.size(), at + kChunk);
        bool extracted = false;
        for (std::size_t k = at; k < end; ++k) {
            auto& cs = cap_snap_shard(ids[k]);
            std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
            if (auto node = cs.cap_snap_cache_.extract(ids[k]); !node.empty()) {
                d.snaps.push_back(std::move(node));
                extracted = true;
            }
        }
        if (extracted)
            cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
    }
    d.snap_ids.clear();
}

// ── Issue #5715: Incremental Tri-Color Mark + SATB Write Barrier + Bounded-Slice Sweep ──
//
// Persistent state across bounded STW slices for long-lived heaps (e.g., 2M+ live
// objects). Buffers retain capacity across cycles to eliminate per-cycle mmap/page-fault
// latency, and the gray worklist uses a LIFO stack so deep linked lists consume O(1)
// scratch space instead of O(N).
namespace {

    // Review R4 (2026-12-09): the phase graph lives beside the state instead of
    // being implied by the order of the assignments. A cycle starts at Idle and
    // walks RootScan (optional, only when the root snapshot is chunked) -> Marking
    // -> Remark -> Sweeping -> Idle. Idle is legal from every phase because it is
    // also the abort/reset target; a transition that is not on this graph is a
    // collector bug, not something to paper over at run time.
    enum class IncGcPhase : std::uint8_t {
        Idle = 0,
        RootScan = 1,
        Marking = 2,
        Remark = 3,
        Sweeping = 4,
    };

    constexpr bool inc_gc_phase_legal(IncGcPhase from, IncGcPhase to) noexcept {
        // A no-op transition is always legal: inc_gc_abort() publishes Idle
        // from whatever phase is current, including Idle (panic checkpoint
        // with no cycle running). Rejecting it made the abort path itself a
        // contract violation.
        if (from == to)
            return true;
        switch (from) {
            case IncGcPhase::Idle:
                return to == IncGcPhase::RootScan || to == IncGcPhase::Marking;
            case IncGcPhase::RootScan:
                return to == IncGcPhase::Marking || to == IncGcPhase::Idle;
            case IncGcPhase::Marking:
                return to == IncGcPhase::Remark || to == IncGcPhase::Idle;
            case IncGcPhase::Remark:
                return to == IncGcPhase::Sweeping || to == IncGcPhase::Idle;
            case IncGcPhase::Sweeping:
                return to == IncGcPhase::Idle;
        }
        return false;
    }

    std::atomic<std::uint64_t> g_gc_phase_transitions{0};
    std::atomic<std::uint64_t> g_gc_phase_violations{0};

    inline void inc_gc_move_phase(IncGcPhase& slot, IncGcPhase to) noexcept {
        // Observe-first: the counter makes a violation visible even in a build
        // with contract checking compiled out; the assertion is the fail-stop.
        contract_assert(inc_gc_phase_legal(slot, to));
        if (!inc_gc_phase_legal(slot, to)) [[unlikely]] {
            g_gc_phase_violations.fetch_add(1, std::memory_order_relaxed);
            if (slot == to)
                return;
        }
        slot = to;
        g_gc_phase_transitions.fetch_add(1, std::memory_order_relaxed);
    }

    // Review R5 (2026-12-09): the bounded sweep is one forward pass over the
    // heaps. The stage used to be a bare int compared against 0..6 in a
    // 900-line if-chain, where a skipped or repeated stage silently leaks a
    // heap or frees it twice. Naming the stages and checking the edge makes
    // that visible.
    enum class SweepStage : std::uint8_t {
        // Issue #6060: cells are swept before the long pair/string/vector
        // passes. A cycle that spans several slices under runner load must
        // free dead cells early so the cell freelist refills before the
        // mutator's per-safepoint allocations exhaust it and grow the pool.
        Cells = 0,
        Pairs = 1,
        Strings = 2,
        Vectors = 3,
        Hashes = 4,
        Floats = 5,
        Finalize = 6,
    };

    constexpr bool inc_gc_sweep_stage_legal(SweepStage from, SweepStage to) noexcept {
        if (from == to)
            return true; // idempotent re-entry
        if (to == SweepStage::Cells)
            return true; // only a new cycle may restart the pass
        return static_cast<std::uint8_t>(to) >= static_cast<std::uint8_t>(from);
    }

    std::atomic<std::uint64_t> g_gc_sweep_stage_violations{0};

    inline void inc_gc_move_sweep_stage(SweepStage& slot, SweepStage to) noexcept {
        contract_assert(inc_gc_sweep_stage_legal(slot, to));
        if (!inc_gc_sweep_stage_legal(slot, to)) [[unlikely]] {
            g_gc_sweep_stage_violations.fetch_add(1, std::memory_order_relaxed);
            if (slot == to)
                return;
        }
        slot = to;
    }

} // namespace

// Review R4: observability for the phase graph (tests + query surface). The
// counters are process-wide like the other GC accessors.
extern "C" std::uint64_t aura_gc_phase_transitions_total() noexcept {
    return g_gc_phase_transitions.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_gc_phase_violations_total() noexcept {
    return g_gc_phase_violations.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_gc_sweep_stage_violations_total() noexcept {
    return g_gc_sweep_stage_violations.load(std::memory_order_relaxed);
}
extern "C" bool aura_gc_sweep_stage_move_legal(std::uint8_t from, std::uint8_t to) noexcept {
    if (from > static_cast<std::uint8_t>(SweepStage::Finalize) ||
        to > static_cast<std::uint8_t>(SweepStage::Finalize))
        return false;
    return inc_gc_sweep_stage_legal(static_cast<SweepStage>(from), static_cast<SweepStage>(to));
}
extern "C" bool aura_gc_phase_move_legal(std::uint8_t from, std::uint8_t to) noexcept {
    if (from > static_cast<std::uint8_t>(IncGcPhase::Sweeping) ||
        to > static_cast<std::uint8_t>(IncGcPhase::Sweeping))
        return false;
    return inc_gc_phase_legal(static_cast<IncGcPhase>(from), static_cast<IncGcPhase>(to));
}

struct Evaluator::IncGcState {
    // The public shape of the enum is preserved for the ~30 existing
    // IncGcState::Phase::X uses; the graph and helper live at file scope.
    using Phase = IncGcPhase;

    Phase phase = Phase::Idle;
    bool satb_registered = false;
    // Issue #5923: the remark root snapshot is taken once per cycle; a
    // second snapshot after the slice budget is spent livelocks the mark.
    bool remark_roots_done = false;

    // Snapshot bounds at cycle start.
    std::size_t n_pairs = 0;
    std::size_t n_vecs = 0;
    std::size_t n_cells = 0;
    std::size_t n_errs = 0;
    std::size_t n_strings = 0;
    std::size_t n_floats = 0;
    std::size_t n_frames = 0;
    std::size_t n_hashes = 0;
    std::uint64_t closure_hi_at_mark = 0;
    std::uint64_t hash_mint_limit = 0;
    std::uint64_t string_mint_limit = 0;
    std::uint64_t float_mint_limit = 0;
    std::uint32_t mints_at_mark = 0;
    std::uint64_t cycle_gc_us = 0;
    std::uint64_t cycle_id = 0;
    std::uint32_t cycle_slices = 0;
    std::size_t marked_count = 0;
    // Issue #6089 (G5): sizes captured at Idle so Remark skips unchanged
    // append-only root tables instead of re-walking them every cycle.
    std::size_t idle_short_str_cache_n = 0;
    std::size_t idle_switch_snaps_n = 0;

    // Persistent mark registry (Issue #6134: HeapKind + GcHeapTraits + Mark)
    // & free-at-mark buffers (capacity reused across cycles).
    GcMarkRegistry marks;
    std::vector<std::uint8_t> pair_free_at_mark;
    std::vector<std::uint8_t> vec_free_at_mark;
    std::vector<std::uint8_t> cell_free_at_mark;
    // Issue #5924: free flags sampled with n_errs for the full-cycle sweep.
    std::vector<std::uint8_t> err_free_at_mark;
    std::vector<std::uint8_t> free_at_mark;
    std::vector<std::uint8_t> float_free_at_mark;
    // Issue #6013: JIT string pool snapshot for the full cycle.
    std::size_t n_jit_strings = 0;
    std::uint64_t jit_string_mint_limit = 0;
    std::vector<std::uint8_t> jit_string_free_at_mark;
    std::vector<FlatHashTable*> hash_at_mark;
    std::vector<std::uint32_t> opaque_gen;
    std::vector<std::uint8_t> opaque_free_at_mark;
    std::vector<std::uint8_t> live_frame;
    std::vector<std::uint8_t> frame_scanned;
    std::vector<std::uint8_t> env_frame_free_at_mark;
    std::vector<EnvId> dead_snaps;

    std::unordered_set<std::uint64_t> seen_ir;
    std::unordered_set<std::uint64_t> live_tw;
    std::unordered_set<std::uint64_t> expanded;
    std::unordered_set<std::int64_t> live_channel_ids;
    std::vector<const void*> channels_at_mark;

    // LIFO gray worklist & pending closure expansion queue.
    std::vector<EvalValue> work;
    std::vector<std::uint64_t> pending_closures;
    // Flat open-addressed Env* dedup table reused across cycles (#5739: avoids
    // 20k+ std::unordered_set node malloc/free on 10k-fiber root snapshots).
    std::vector<const Env*> visited_env_table;
    std::vector<EnvId> pending_env_ids;

    // Leaf-locked SATB buffer populated by mutators between mark slices.
    std::mutex satb_mtx;
    std::vector<EvalValue> satb_buf;
    std::atomic<bool> satb_overflowed{false};

    // Incremental sweep cursor & running totals.
    SweepStage sweep_stage = SweepStage::Cells;
    std::size_t sweep_cursor = 0;
    // Issue #6060: allocation counters snapshotted when SweepStage::Cells
    // finishes refilling cell_reuse_eval_. If a multi-slice sweep yields in a
    // later stage and the mutator consumes freshly swept cells before finalize,
    // carry those post-cell-sweep allocations forward instead of zeroing them.
    bool cells_swept_this_cycle = false;
    std::uint32_t allocs_at_cells_swept = 0;
    std::uint64_t bytes_at_cells_swept = 0;
    std::size_t live_pairs = 0;
    // Issue #5744: sticky-mark-bit generational collector state.
    bool card_registered = false;
    bool pair_sweep_deferred = false;
    bool sticky_valid = false;
    bool minor_cycle = false;
    std::uint32_t sticky_minor_streak = 0;
    std::uint64_t sticky_prev_hash_mint_limit = 0;
    std::uint64_t sticky_prev_float_mint_limit = 0;
    std::size_t sticky_prev_n_strings = 0;
    bool minor_sweep_strings = false;
    bool minor_sweep_vecs = false;
    bool minor_sweep_cells = false;
    bool minor_sweep_hashes = false;
    bool minor_sweep_floats = false;
    std::vector<std::size_t> minor_pair_blocks;
    std::size_t minor_pair_block_idx = 0;
    std::size_t minor_pair_slot_cursor = 0;
    std::size_t sticky_marked_pairs_full = 0;
    std::size_t sticky_old_pairs = 0;
    std::size_t sticky_old_strings = 0;
    std::size_t sticky_old_vecs = 0;
    std::uint64_t sticky_old_vec_bytes = 0;
    std::size_t sticky_old_cells = 0;
    std::size_t sticky_old_hash_units = 0;
    std::uint64_t sticky_old_hash_bytes = 0;
    std::size_t sticky_old_floats = 0;
    std::size_t sticky_prev_pair_hi = 0;
    std::uint64_t sticky_new_live_pairs = 0;
    std::uint64_t sticky_old_live_pairs = 0;
    // Freelist slots reused during this cycle are "new" even though their id
    // is below the high-water mark; without this the split over-counts old.
    std::vector<std::uint8_t> sticky_reused_pairs;
    std::size_t live_strings = 0;
    std::size_t live_vecs = 0;
    std::uint64_t live_vec_bytes = 0;
    std::size_t live_cells = 0;
    std::size_t live_hash_units = 0;
    std::uint64_t live_hash_bytes = 0;
    std::size_t live_floats = 0;
    std::size_t freed_pairs = 0;
    std::size_t freed_strings = 0;
    std::size_t freed_vecs = 0;
    std::size_t freed_cells = 0;
    std::size_t freed_floats = 0;

    void set_satb_active(bool on) noexcept {
        if (on && !satb_registered) {
            const auto prev = g_aura_gc_satb_active.fetch_add(1, std::memory_order_acq_rel);
            if (prev == 0)
                g_aura_gc_barrier_flags.fetch_or(kAuraGcBarrierSatb, std::memory_order_release);
            satb_registered = true;
        } else if (!on && satb_registered) {
            const auto prev = g_aura_gc_satb_active.fetch_sub(1, std::memory_order_acq_rel);
            // Issue #5736: a measurement force keeps the bit set so the write
            // benchmark can time the flag-set dispatch across cycles.
            if (prev == 1 && !g_aura_gc_barrier_force_satb.load(std::memory_order_relaxed))
                g_aura_gc_barrier_flags.fetch_and(static_cast<std::uint32_t>(~kAuraGcBarrierSatb),
                                                  std::memory_order_release);
            satb_registered = false;
        }
    }

    void set_card_active(bool on) noexcept {
        if (on && !card_registered) {
            const auto prev = g_aura_gc_card_active.fetch_add(1, std::memory_order_acq_rel);
            if (prev == 0)
                g_aura_gc_barrier_flags.fetch_or(kAuraGcBarrierCard, std::memory_order_release);
            card_registered = true;
        } else if (!on && card_registered) {
            const auto prev = g_aura_gc_card_active.fetch_sub(1, std::memory_order_acq_rel);
            if (prev == 1)
                g_aura_gc_barrier_flags.fetch_and(static_cast<std::uint32_t>(~kAuraGcBarrierCard),
                                                  std::memory_order_release);
            card_registered = false;
        }
    }

    ~IncGcState() {
        set_satb_active(false);
        set_card_active(false);
    }
};

// Issue #5722 soak probe: 0=Idle .. 4=Sweeping, matching IncGcPhase.
std::uint8_t Evaluator::inc_gc_phase_probe() const noexcept {
    if (!inc_gc_)
        return 0;
    return static_cast<std::uint8_t>(inc_gc_->phase);
}

// Issue #6129: explicit managed-heap manifest. This is the baseline for the
// #6134 registry convergence: every heap/slot class the collector manages is
// named here, and the test asserts the bitmap-name list matches the
// IncGcState seen_* fields 1:1.
namespace {
    inline constexpr std::array<const char*, 13> kGcLivenessManifest = {
        "pair",       "jit_pair",   "cell",           "vector",    "boxed_float",
        "string",     "jit_string", "error",          "env_frame", "closure",
        "hash_table", "opaque",     "arena_promoted",
    };
} // namespace

std::span<const char* const> Evaluator::gc_liveness_manifest() noexcept {
    return kGcLivenessManifest;
}

std::span<const char* const> Evaluator::gc_liveness_seen_bitmap_names() noexcept {
    return AllHeapKinds::seen_names;
}

// Issue #6129: full-liveness verifier at a completed GC cycle. Runs a
// complete stop-the-world reference mark from the current roots into private
// bitmaps (never touching production mark state or scheduling) and compares
// it heap by heap with what the incremental/sticky cycle actually retained:
//   - reference live but no longer retained -> missed mark
//   - retained slot still carrying young mark 2 -> residual mark
// Any difference prints heap/slot/mark/cycle/card state and exits non-zero.
void Evaluator::gc_liveness_verify_cycle(std::span<const Env* const> stack_envs,
                                         std::span<const types::EvalValue> held, bool was_minor) {
    IncGcState* stp = inc_gc_.get();
    if (stp == nullptr)
        return;
    IncGcState& st = *stp;
    gc_liveness_verified_cycles_.fetch_add(1, std::memory_order_relaxed);
    const char* cycle_kind = was_minor ? "minor" : "full";
    auto report = [&](const char* kind, const char* heap, std::size_t slot, int mark, bool ref_live,
                      bool card_dirty, bool card_overflow) {
        gc_liveness_mismatches_.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr,
                     "AURA_GC_LIVENESS_VERIFY: %s heap=%s slot=%zu mark=%d ref_live=%d "
                     "cycle=%s card_dirty=%d card_overflow=%d\n",
                     kind, heap, slot, mark, ref_live ? 1 : 0, cycle_kind, card_dirty ? 1 : 0,
                     card_overflow ? 1 : 0);
        std::fflush(stderr);
        std::_Exit(1);
    };

    const std::size_t n_pairs = pairs_.size();
    const std::size_t n_vecs = vector_heap_.size();
    const std::size_t n_strings = string_heap_.size();
    const std::size_t n_cells = cells_.size();
    const std::size_t n_floats = static_cast<std::size_t>(aura_float_pool_high_water());
    const std::size_t n_jit_strings = static_cast<std::size_t>(aura_jit_pool_size());
    const std::uint64_t jit_base = aura_pair_jit_base();
    const std::uint64_t jit_high = aura_pair_jit_high_water();
    const std::size_t n_jit_pairs =
        jit_high > jit_base ? static_cast<std::size_t>(jit_high - jit_base) : 0;
    const std::size_t n_errs = error_values_.size();
    std::size_t n_hashes = 0;
    {
        std::scoped_lock hlock(hash_tables_mtx_);
        n_hashes = g_hash_tables.size();
    }
    std::size_t n_frames = env_frames_.size();
    std::size_t n_opaque = 0;
    std::vector<std::uint32_t> ref_opaque_gen;
    std::vector<std::uint8_t> opaque_free_actual;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        n_opaque = opaque_heap_.size();
        const auto gens = ffi_runtime_.opaque_generations();
        ref_opaque_gen.assign(gens.begin(), gens.end());
        const auto frees = ffi_runtime_.opaque_free_flags();
        opaque_free_actual.assign(frees.begin(), frees.end());
    }

    GcMarkRegistry ref_marks;
    ref_marks.reset_all_exact(GcHeapBoundsProvider{
        .n_pairs = n_pairs,
        .n_jit_pairs = n_jit_pairs,
        .n_vecs = n_vecs,
        .n_cells = n_cells,
        .n_errs = n_errs,
        .n_strings = n_strings,
        .n_floats = n_floats,
        .n_jit_strings = n_jit_strings,
        .n_hashes = n_hashes,
        .n_opaque = n_opaque,
    });
    auto& ref_pair = ref_marks.marks<HeapKind::Pair>();
    auto& ref_jit_pair = ref_marks.marks<HeapKind::JitPair>();
    auto& ref_vec = ref_marks.marks<HeapKind::Vector>();
    auto& ref_hash = ref_marks.marks<HeapKind::Hash>();
    auto& ref_cell = ref_marks.marks<HeapKind::Cell>();
    auto& ref_err = ref_marks.marks<HeapKind::Error>();
    auto& ref_string = ref_marks.marks<HeapKind::String>();
    auto& ref_float = ref_marks.marks<HeapKind::Float>();
    auto& ref_jit_string = ref_marks.marks<HeapKind::JitString>();
    auto& ref_opaque = ref_marks.marks<HeapKind::Opaque>();
    std::vector<std::uint8_t> ref_live_frame(n_frames, 0);
    std::vector<std::uint8_t> ref_frame_scanned(n_frames, 0);
    std::unordered_set<std::uint64_t> ref_ir;
    std::unordered_set<std::uint64_t> ref_tw;
    std::unordered_set<std::uint64_t> ref_expanded;
    std::unordered_set<std::int64_t> ref_channels;
    std::vector<types::EvalValue> work;

    auto push_env_bindings = [&](const Env& e) {
        auto bind_guard = e.lock_bindings_shared();
        const auto named = e.bindings();
        const auto sym = e.bindings_symid();
        if (named.size() == sym.size()) {
            for (const auto& b : sym)
                work.push_back(b.second);
        } else {
            for (const auto& b : named)
                work.push_back(b.second);
            for (const auto& b : sym)
                work.push_back(b.second);
        }
    };
    std::vector<EnvId> pending_frames;
    auto note_frame = [&](EnvId id) {
        if (id != NULL_ENV_ID)
            pending_frames.push_back(id);
    };
    auto absorb_ref_frames = [&](std::vector<EnvId>& ids) {
        if (ids.empty())
            return;
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        const std::size_t grown = env_frames_.size();
        if (ref_live_frame.size() < grown) {
            ref_live_frame.resize(grown, 0);
            ref_frame_scanned.resize(grown, 0);
        }
        std::vector<EnvId> queue;
        queue.swap(ids);
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            const EnvId id = queue[qi];
            if (id == NULL_ENV_ID || static_cast<std::size_t>(id) >= ref_live_frame.size())
                continue;
            if (ref_frame_scanned[id])
                continue;
            ref_frame_scanned[id] = 1;
            ref_live_frame[id] = 1;
            const EnvFrame& fr = env_frames_[id];
            if (fr.bindings_.size() == fr.bindings_symid_.size()) {
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            } else {
                for (const auto& b : fr.bindings_)
                    work.push_back(b.second);
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            }
            const EnvId parent = fr.parent_id;
            if (parent != NULL_ENV_ID && static_cast<std::size_t>(parent) < ref_live_frame.size() &&
                !ref_frame_scanned[parent])
                queue.push_back(parent);
        }
    };

    std::unordered_set<const Env*> visited_envs;
    auto visit_env_chain = [&](const Env* root) {
        const Env* cur = root;
        int hops = 0;
        while (cur && hops < 64) {
            if (!visited_envs.insert(cur).second)
                break;
            ++hops;
            push_env_bindings(*cur);
            note_frame(cur->parent_id());
            if (const auto& snap = cur->cap_snapshot()) {
                int sh = 0;
                for (auto sp = snap; sp && sh < 32; sp = sp->parent, ++sh) {
                    if (sp->bindings_.size() == sp->bindings_symid_.size()) {
                        for (const auto& b : sp->bindings_symid_)
                            work.push_back(b.second);
                    } else {
                        for (const auto& b : sp->bindings_)
                            work.push_back(b.second);
                        for (const auto& b : sp->bindings_symid_)
                            work.push_back(b.second);
                    }
                    note_frame(sp->source_frame);
                    note_frame(sp->parent_id);
                }
            }
            cur = cur->parent();
        }
    };
    if (st.n_frames > 0)
        note_frame(static_cast<EnvId>(0));
    note_frame(top_.parent_id());
    for (const Env* root : stack_envs)
        visit_env_chain(root);
    if (visited_envs.insert(&top_env()).second)
        push_env_bindings(top_env());
    if (require_inject_env_ && visited_envs.insert(require_inject_env_).second)
        push_env_bindings(*require_inject_env_);
    for (Env* m : modules_) {
        if (m && visited_envs.insert(m).second)
            push_env_bindings(*m);
    }
    for (const auto& h : held) {
        if (!gc_raw_is_no_pointer_imm(h.val))
            work.push_back(h);
    }
    {
        std::vector<std::int64_t> vals;
        if (fiber_result_roots::collect(vals) > 0)
            for (const auto raw : vals)
                work.push_back(types::EvalValue(raw));
        vals.clear();
        if (fiber_overlay_roots::collect(vals) > 0)
            for (const auto raw : vals)
                work.push_back(types::EvalValue(raw));
        vals.clear();
        if (metrics_intern_roots::collect(vals) > 0)
            for (const auto raw : vals)
                work.push_back(types::EvalValue(raw));
    }
    {
        codec_inflight_roots::RegistryLock codec_registry;
        std::vector<std::int64_t> vals;
        if (codec_inflight_roots::collect(vals) > 0)
            for (const auto raw : vals)
                work.push_back(types::EvalValue(raw));
    }
    {
        std::scoped_lock lock(alloc_storage_lock_);
        if (!error_values_.empty())
            work.push_back(error_values_[0]);
        for (const auto& entry : short_str_cache_)
            work.push_back(entry.second);
        for_each_string_intern_live([&](const types::EvalValue& val) { work.push_back(val); });
        for_each_keyword_intern_live([&](const types::EvalValue& val) { work.push_back(val); });
        for_each_float_intern_live([&](const types::EvalValue& val) { work.push_back(val); });
        if (last_eval_current_result_)
            work.push_back(*last_eval_current_result_);
    }
    for (const auto& snap : switch_define_snaps_) {
        for (const auto& entry : snap.entries)
            work.push_back(entry.value);
    }

    // Request-arena-owned slots are protected by their owner tag, so they
    // are roots for the reference mark exactly as the sweep treats them.
    pairs_.for_each_owned([&](std::size_t idx, std::uint64_t owner) {
        if (owner != 0 && idx < n_pairs)
            work.push_back(types::make_pair(idx));
    });
    for (std::size_t i = 0; i < n_cells; ++i) {
        if (cells_.owner_at(i) != 0)
            work.push_back(types::make_cell(i));
    }
    {
        std::scoped_lock lock(alloc_storage_lock_);
        const std::size_t sn = std::min(n_strings, string_arena_owner_.size());
        for (std::size_t i = 0; i < sn; ++i) {
            if (string_arena_owner_[i] != 0)
                work.push_back(types::make_string(i));
        }
        const std::size_t vn = std::min(n_vecs, vector_arena_owner_.size());
        for (std::size_t i = 0; i < vn; ++i) {
            if (vector_arena_owner_[i] != 0)
                work.push_back(types::make_vector(i));
        }
    }
    {
        std::scoped_lock hlock(hash_tables_mtx_);
        const std::size_t hn = std::min(n_hashes, hash_arena_owner_.size());
        for (std::size_t i = 0; i < hn; ++i) {
            if (hash_arena_owner_[i] != 0)
                work.push_back(types::make_hash(i));
        }
    }

    const PendingClosurePins verify_pins(*this);
    std::vector<std::uint64_t> pending_closures;
    seed_pinned_closures_5535(closures_shards_, verify_pins, pending_closures);
    {
        std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_locks;
        for (std::size_t i = 0; i < kClosuresShardCount; ++i)
            cl_locks[i] = std::shared_lock<std::shared_mutex>(closures_shards_[i].mu);
        for (const auto& shard : closures_shards_) {
            for (const auto& [id, cl] : shard.map) {
                if (cl.arena_frame_id != 0 && ref_tw.insert(id).second)
                    pending_closures.push_back(id);
            }
        }
    }

    FileModeReclaimView empty_view{};
    FileModeMarkContext ref_ctx{
        work,       ref_pair,       ref_jit_pair, ref_vec,   ref_hash,     ref_cell, ref_err,
        ref_ir,     ref_tw,         empty_view,   pairs_,    vector_heap_, cells_,   error_values_,
        ref_opaque, ref_opaque_gen, ref_string,   ref_float, ref_channels};
    ref_ctx.seen_jit_string = &ref_jit_string;
    ref_ctx.init_fast_ptrs(vector_layout_);
    ref_ctx.mark_val = Mark::Old;
    ref_ctx.pending_closures = &pending_closures;
    scan_jit_and_raii_roots_6135(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_jit_child(types::EvalValue{raw},
                                        *static_cast<FileModeMarkContext*>(ud));
        },
        &ref_ctx);
    if (aura_pair_roots_overflowed() != 0) [[unlikely]] {
        const std::size_t n_cons = std::min(ref_ctx.seen_pair.size(), ref_ctx.pairs.size());
        for (std::size_t ci = 0; ci < n_cons; ++ci) {
            if (!ref_ctx.pairs.slot_on_freelist(ci))
                file_reclaim_mark_child(types::EvalValue{static_cast<std::int64_t>((ci << 6) | 1u)},
                                        ref_ctx);
        }
    }
    aura_host_gc_for_each_snapshot(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_child(types::EvalValue{raw}, *static_cast<FileModeMarkContext*>(ud));
        },
        &ref_ctx);
    absorb_ref_frames(pending_frames);
    std::size_t traced = 0;
    for (int guard = 0; guard < 1000000; ++guard) {
        {
            std::scoped_lock hash_lock(hash_tables_mtx_);
            GcHeapTraits<HeapKind::Hash>::grow(ref_hash, g_hash_tables.size());
            while (traced < work.size()) {
                const types::EvalValue cur = work[traced++];
                file_reclaim_mark_value<false>(cur, ref_ctx);
            }
        }
        std::vector<EnvId> more;
        expand_pending_closures_5535(closures_shards_, pending_closures, ref_expanded, verify_pins,
                                     ref_tw, ref_ir, more,
                                     [](std::uint64_t id) { return closures_shard_index(id); });
        if (more.empty() && pending_closures.empty())
            break;
        absorb_ref_frames(more);
        if (work.empty() && pending_closures.empty())
            break;
    }

    auto mark_at_reg = [](const GcMarkArray& bits, std::size_t i) -> Mark {
        return bits.get_or_dead(i);
    };
    auto mark_at = [](const std::vector<std::uint8_t>& bits, std::size_t i) -> std::uint8_t {
        return i < bits.size() ? bits[i] : 0;
    };
    auto bit_at = [](const std::vector<std::uint8_t>& bits, std::size_t i) -> bool {
        return i < bits.size() && bits[i] != 0;
    };
    // A heap the current cycle did not sweep cannot have freed a live object;
    // a reference bit on a slot already free at mark is a conservative
    // cross-pool mark (JIT string/evaluator string share an index space),
    // not a missed collection.
    const bool sweep_cells = !was_minor || st.minor_sweep_cells;
    const bool sweep_vecs = !was_minor || st.minor_sweep_vecs;
    const bool sweep_strings = !was_minor || st.minor_sweep_strings;
    const bool sweep_floats = !was_minor || st.minor_sweep_floats;
    const bool sweep_hashes = !was_minor || st.minor_sweep_hashes;
    const bool sweep_full_only = !was_minor;

    // Pairs.
    for (std::size_t i = 0; i < n_pairs; ++i) {
        const bool ref_live = is_live(ref_pair.get_or_dead(i));
        const Mark mark = mark_at_reg(st.marks.marks<HeapKind::Pair>(), i);
        const bool retained = i < pairs_.size() && !pairs_.slot_on_freelist(i);
        if (ref_live && !retained && !bit_at(st.pair_free_at_mark, i))
            report("missed-mark", "pair", i, mark_to_u8(mark), true, sticky_pair_cards_.is_dirty(i),
                   sticky_pair_cards_.overflowed());
        if (is_young(mark) && retained)
            report("residual-mark", "pair", i, mark_to_u8(mark), ref_live,
                   sticky_pair_cards_.is_dirty(i), sticky_pair_cards_.overflowed());
    }
    // JIT pairs (above the evaluator pair-id base).
    if (sweep_full_only) {
        for (std::size_t jx = 0; jx < n_jit_pairs; ++jx) {
            const bool ref_live = is_live(ref_jit_pair.get_or_dead(jx));
            const std::size_t id = static_cast<std::size_t>(jit_base) + jx;
            const bool retained = g_pair_slots[id] != nullptr;
            if (ref_live && !retained)
                report("missed-mark", "jit_pair", id, 0, true, false, false);
        }
    }
    // Cells.
    for (std::size_t i = 0; i < n_cells; ++i) {
        const bool ref_live = is_live(ref_cell.get_or_dead(i));
        const Mark mark = mark_at_reg(st.marks.marks<HeapKind::Cell>(), i);
        const bool retained = i < cells_.size() && !cells_.slot_on_freelist(i);
        if (sweep_cells && ref_live && !retained && !bit_at(st.cell_free_at_mark, i))
            report("missed-mark", "cell", i, mark_to_u8(mark), true, sticky_cell_cards_.is_dirty(i),
                   sticky_cell_cards_.overflowed());
        if (is_young(mark) && retained)
            report("residual-mark", "cell", i, mark_to_u8(mark), ref_live,
                   sticky_cell_cards_.is_dirty(i), sticky_cell_cards_.overflowed());
    }
    // Vectors.
    {
        std::scoped_lock lock(alloc_storage_lock_);
        for (std::size_t i = 0; i < n_vecs; ++i) {
            const bool ref_live = is_live(ref_vec.get_or_dead(i));
            const Mark mark = mark_at_reg(st.marks.marks<HeapKind::Vector>(), i);
            const bool on_free = i < vector_on_freelist_.size() && vector_on_freelist_[i] != 0;
            const bool retained = i < vector_heap_.size() && !on_free;
            if (sweep_vecs && ref_live && !retained && !bit_at(st.vec_free_at_mark, i))
                report("missed-mark", "vector", i, mark_to_u8(mark), true,
                       sticky_vec_cards_.is_dirty(i), sticky_vec_cards_.overflowed());
            if (is_young(mark) && retained)
                report("residual-mark", "vector", i, mark_to_u8(mark), ref_live,
                       sticky_vec_cards_.is_dirty(i), sticky_vec_cards_.overflowed());
        }
    }
    // Strings.
    for (std::size_t i = 0; i < n_strings; ++i) {
        const bool ref_live = is_live(ref_string.get_or_dead(i));
        const Mark mark = mark_at_reg(st.marks.marks<HeapKind::String>(), i);
        const bool retained = i < string_heap_.size() && !string_heap_.slot_is_free(i);
        if (sweep_strings && ref_live && !retained && !bit_at(st.free_at_mark, i))
            report("missed-mark", "string", i, mark_to_u8(mark), true, false, false);
        if (is_young(mark) && retained)
            report("residual-mark", "string", i, mark_to_u8(mark), ref_live, false, false);
    }
    // Boxed floats.
    std::vector<std::uint8_t> actual_float_free;
    aura_float_pool_free_snapshot(actual_float_free);
    for (std::size_t i = 0; i < n_floats; ++i) {
        const bool ref_live = is_live(ref_float.get_or_dead(i));
        const Mark mark = mark_at_reg(st.marks.marks<HeapKind::Float>(), i);
        const bool on_free = i < actual_float_free.size() && actual_float_free[i] != 0;
        const bool retained = !on_free;
        if (sweep_floats && ref_live && !retained && !bit_at(st.float_free_at_mark, i))
            report("missed-mark", "boxed_float", i, mark_to_u8(mark), true, false, false);
        if (is_young(mark) && retained)
            report("residual-mark", "boxed_float", i, mark_to_u8(mark), ref_live, false, false);
    }
    // JIT string pool.
    std::vector<std::uint8_t> actual_jit_string_free;
    aura_jit_string_pool_free_snapshot(actual_jit_string_free);
    for (std::size_t i = 0; i < n_jit_strings; ++i) {
        const bool ref_live = is_live(ref_jit_string.get_or_dead(i));
        const Mark mark = mark_at_reg(st.marks.marks<HeapKind::JitString>(), i);
        const bool on_free = i < actual_jit_string_free.size() && actual_jit_string_free[i] != 0;
        const bool retained = !on_free;
        // Slots beyond the free-slot snapshot were reserved/minted during this
        // cycle (including unclaimed 32-slot TLAB reservations that remain
        // on_freelist==1); they were not judged by this cycle's sweep.
        if (sweep_full_only && ref_live && !retained && i < st.jit_string_free_at_mark.size() &&
            !bit_at(st.jit_string_free_at_mark, i))
            report("missed-mark", "jit_string", i, mark_to_u8(mark), true, false, false);
        if (is_young(mark) && retained)
            report("residual-mark", "jit_string", i, mark_to_u8(mark), ref_live, false, false);
    }
    // Error cause slots.
    {
        std::size_t actual_n_errs = 0;
        const auto err_free_actual = primitive_error_free_snapshot(actual_n_errs);
        for (std::size_t i = 0; i < n_errs; ++i) {
            const bool ref_live = is_live(ref_err.get_or_dead(i));
            const Mark mark = mark_at_reg(st.marks.marks<HeapKind::Error>(), i);
            const bool on_free = i < err_free_actual.size() && err_free_actual[i] != 0;
            const bool retained = i < error_values_.size() && !on_free;
            if (sweep_full_only && ref_live && !retained && !bit_at(st.err_free_at_mark, i))
                report("missed-mark", "error", i, mark_to_u8(mark), true, false, false);
            (void)actual_n_errs;
        }
    }
    // Hash-table slots.
    {
        std::scoped_lock hlock(hash_tables_mtx_);
        for (std::size_t i = 0; i < n_hashes; ++i) {
            const bool ref_live = is_live(ref_hash.get_or_dead(i));
            const Mark mark = mark_at_reg(st.marks.marks<HeapKind::Hash>(), i);
            const bool retained = i < g_hash_tables.size() && g_hash_tables[i] != nullptr;
            if (sweep_hashes && ref_live && !retained)
                report("missed-mark", "hash_table", i, mark_to_u8(mark), true,
                       sticky_hash_cards_.is_dirty(i), sticky_hash_cards_.overflowed());
            if (is_young(mark) && retained)
                report("residual-mark", "hash_table", i, mark_to_u8(mark), ref_live,
                       sticky_hash_cards_.is_dirty(i), sticky_hash_cards_.overflowed());
        }
    }
    // EnvFrames (occupancy is settled inside the STW even when deferred clear
    // runs after the epoch).
    for (std::size_t i = 0; i < n_frames; ++i) {
        const bool ref_live = i < ref_live_frame.size() && ref_live_frame[i] != 0;
        const std::uint8_t mark = mark_at(st.live_frame, i);
        const bool on_free = i < env_frame_on_freelist_.size() && env_frame_on_freelist_[i] != 0;
        const bool retained = i < env_frames_.size() && !on_free;
        if (sweep_full_only && ref_live && !retained && !bit_at(st.env_frame_free_at_mark, i))
            report("missed-mark", "env_frame", i, mark, true, false, false);
    }
    // Closures: reference-live closures must be in the map and marked live.
    {
        std::unordered_set<std::uint64_t> actual_closures;
        std::unordered_set<std::uint64_t> arena_closures;
        {
            std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_locks;
            for (std::size_t i = 0; i < kClosuresShardCount; ++i)
                cl_locks[i] = std::shared_lock<std::shared_mutex>(closures_shards_[i].mu);
            for (const auto& shard : closures_shards_) {
                for (const auto& [id, cl] : shard.map) {
                    actual_closures.insert(static_cast<std::uint64_t>(id));
                    if (cl.arena_frame_id != 0)
                        arena_closures.insert(static_cast<std::uint64_t>(id));
                }
            }
        }
        auto check_closure = [&](std::uint64_t id) {
            if (types::is_ffi_closure_id(id))
                return;
            const bool in_map = actual_closures.contains(id);
            const bool actual_mark = st.live_tw.contains(id) || st.seen_ir.contains(id);
            const bool pinned =
                verify_pins(id) || id >= st.closure_hi_at_mark || arena_closures.contains(id);
            if (sweep_full_only && (!in_map || (!actual_mark && !pinned)))
                report("missed-mark", "closure", static_cast<std::size_t>(id), actual_mark ? 1 : 0,
                       true, false, false);
        };
        for (const auto id : ref_tw)
            check_closure(id);
        for (const auto id : ref_ir)
            check_closure(id);
    }
    // Opaque handles.
    for (std::size_t i = 0; i < n_opaque; ++i) {
        const bool ref_live = i < ref_opaque.size() && ref_opaque.is_live(i);
        const bool on_free = i < opaque_free_actual.size() && opaque_free_actual[i] != 0;
        const bool retained = i < opaque_heap_.size() && !on_free;
        if (sweep_full_only && ref_live && !retained && !bit_at(st.opaque_free_at_mark, i))
            report("missed-mark", "opaque", i, 0, true, false, false);
    }
    (void)mark_at;
}

bool Evaluator::reclaim_tw_unreachable(std::span<const Env* const> stack_envs,
                                       std::span<const types::EvalValue> held,
                                       TwSweepDeferred* deferred) {
    if (in_startup_phase()) {
        constexpr std::uint64_t kStartupAllocDeferCap = 1ull << 16;
        constexpr std::uint64_t kStartupByteDeferCap = 8ull << 20;
        if (file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) <
                kStartupAllocDeferCap &&
            tw_closure_allocs_.load(std::memory_order_relaxed) < kStartupAllocDeferCap &&
            file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) < kStartupByteDeferCap)
            return false;
        end_startup_phase();
    }
    if (startup_phase_touched_.load(std::memory_order_acquire) &&
        !startup_phase_promoted_.load(std::memory_order_acquire))
        promote_startup_phase_();
    // Issue #5923: aborting the incremental cycle before the stand-down
    // checks discarded a viable cycle whenever a full reclaim was then
    // refused (defer/codec roots). Abort only after the full cycle commits.
    // Issue #4768: newborn-closure bound published at the caller's stand-down
    // check (see aura_gc_sweep_publish_closure_hi).
    const std::uint64_t closure_hi_at_mark = aura_gc_sweep_published_closure_hi() != 0
                                                 ? aura_gc_sweep_published_closure_hi()
                                                 : closure_id_watermark();
    PendingClosurePins pending_pins(*this);
    // Same destructive-GC predicate as compact_sweep, plus an
    // EnvFrameLifetimeGuard: freelist reuse would alias a held index.
    // A whole-eval mutation boundary is NOT a skip — file mode holds
    // none on this path, and treating one as fatal would disable reclaim.
    if (aura::gc_hooks::should_defer_destructive_gc())
        (void)aura::gc_hooks::reconcile_stale_gc_defer_bits();
    if (file_reclaim_active_ || aura::gc_hooks::should_defer_destructive_gc() ||
        has_panic_checkpoint() || codec_inflight_roots::collection_blocked() ||
        aura::core::envframe_lifetime::should_block_compact_for_guards()) {
        note_deferred_reclaim_window();
        tw_closure_allocs_.store(0, std::memory_order_relaxed);
        reset_file_heap_allocs_since_reclaim();
        // Issue #4474: nothing was learned about the heap — back to the
        // floor so a deferred/guarded window keeps the #4459 cadence.
        tw_closure_allocs_trigger_ = kReclaimTriggerFloor;
        file_heap_allocs_trigger_ = kReclaimTriggerFloor;
        tw_cooldown_alloc_cap_.store(0, std::memory_order_relaxed);
        tw_cooldown_bytes_cap_.store(0, std::memory_order_relaxed);
        return false;
    }
    struct Active {
        bool& flag;
        explicit Active(bool& f)
            : flag(f) {
            flag = true;
        }
        Active(const Active&) = delete;
        Active& operator=(const Active&) = delete;
        Active(Active&&) = delete;
        Active& operator=(Active&&) = delete;
        ~Active() { flag = false; }
    } active(file_reclaim_active_);
    // Issue #5561: same host-frame pause as file reclaim. Nested entry
    // stands down without ending the outer pause.
    if (!aura_host_gc_begin())
        return false;
    struct HostGcEnd {
        ~HostGcEnd() { aura_host_gc_end(); }
    } host_gc_end;
    (void)host_gc_end;
    // Issue #5744: a full STW reclaim rebuilds freelists directly outside
    // IncGcState, so invalidate sticky old marks before collecting.
    inc_gc_abort();
    const std::uint64_t trace_fm_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_fm_wall_start_ms = aura::gc_trace::now_wall_ms();

    // Issue #4854: snapshot the channel slots the mark may settle (see the
    // file-mode reclaim for the snapshot-bound argument; this function runs
    // inside the caller's stop-the-world epoch).
    std::unordered_set<std::int64_t> live_channel_ids;
    std::vector<const void*> channels_at_mark;
    {
        std::scoped_lock lk(channels_mtx_);
        channels_at_mark.reserve(channels_.size());
        for (const auto& c : channels_)
            channels_at_mark.push_back(c.get());
    }

    // Issue #5294: pair, vector and string bounds are sampled with the codec
    // roots below. An earlier snapshot let a parked channel:recv publish an
    // inner cons into the wipe window before the outer cons existed.
    std::size_t n_pairs = 0;
    std::size_t n_vecs = 0;
    std::size_t n_cells = 0;
    std::size_t n_errs = 0;
    std::size_t n_strings = 0;
    std::vector<std::uint8_t> free_at_mark;
    // Float-pool mark snapshot (same contract as the file-mode reclaim).
    std::size_t n_floats = 0;
    std::vector<std::uint8_t> float_free_at_mark;
    std::uint64_t float_mint_limit = 0;
    std::size_t n_jit_strings = 0;
    std::vector<std::uint8_t> jit_string_free_at_mark;
    std::uint64_t jit_string_mint_limit = 0;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        n_cells = cells_.size();
    }
    // Issue #5924: sample the error store bound and its free flags together;
    // causes minted after this are newborn and stay live.
    std::vector<std::uint8_t> err_free_at_mark = primitive_error_free_snapshot(n_errs);
    std::size_t n_frames = 0;
    {
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        n_frames = env_frames_.size();
    }

    // Issue #6134: unified GcMarkRegistry sized via AllHeapKinds.
    GcMarkRegistry marks;
    auto& seen_pair = marks.marks<HeapKind::Pair>();
    auto& seen_jit_pair = marks.marks<HeapKind::JitPair>();
    auto& seen_vec = marks.marks<HeapKind::Vector>();
    auto& seen_hash = marks.marks<HeapKind::Hash>();
    auto& seen_ev_cell = marks.marks<HeapKind::Cell>();
    auto& seen_err = marks.marks<HeapKind::Error>();
    auto& seen_string = marks.marks<HeapKind::String>();
    auto& seen_float = marks.marks<HeapKind::Float>();
    auto& seen_jit_string = marks.marks<HeapKind::JitString>();
    auto& seen_opaque = marks.marks<HeapKind::Opaque>();
    std::vector<std::uint8_t> live_frame(n_frames, 0);
    std::vector<std::uint8_t> frame_scanned(n_frames, 0);
    std::unordered_set<std::uint64_t> seen_ir;
    std::unordered_set<std::uint64_t> live_tw;
    std::vector<EvalValue> work;
    work.reserve(held.size() + 4096);

    auto push_env = [&](const Env& e) {
        // Issue #4717: e may be the shared top env, appended by another body.
        auto bind_guard = e.lock_bindings_shared();
        // Issue #5433: mirror arrays; one walk when aligned.
        const auto named = e.bindings();
        const auto sym = e.bindings_symid();
        if (named.size() == sym.size()) {
            for (const auto& b : sym)
                work.push_back(b.second);
        } else {
            for (const auto& b : named)
                work.push_back(b.second);
            for (const auto& b : sym)
                work.push_back(b.second);
        }
    };
    std::vector<EnvId> pending;
    auto note_frame = [&](EnvId id) {
        if (id != NULL_ENV_ID)
            pending.push_back(id);
    };
    // Frame 0 is the SoA root walk (parent_id 0 means "live top_").
    // top_'s parent frame stays even when no closure names it (#4448).
    if (n_frames > 0)
        note_frame(static_cast<EnvId>(0));
    note_frame(top_.parent_id());

    std::unordered_set<const Env*> visited_envs;
    visited_envs.reserve(std::min<std::size_t>(stack_envs.size() + 16, 4096));
    for (const Env* root : stack_envs) {
        const Env* cur = root;
        int hops = 0;
        while (cur && hops < 64) {
            if (!visited_envs.insert(cur).second)
                break;
            ++hops;
            push_env(*cur);
            note_frame(cur->parent_id());
            if (const auto& snap = cur->cap_snapshot()) {
                int sh = 0;
                for (auto sp = snap; sp && sh < 32; sp = sp->parent, ++sh) {
                    if (sp->bindings_.size() == sp->bindings_symid_.size()) {
                        for (const auto& b : sp->bindings_symid_)
                            work.push_back(b.second);
                    } else {
                        for (const auto& b : sp->bindings_)
                            work.push_back(b.second);
                        for (const auto& b : sp->bindings_symid_)
                            work.push_back(b.second);
                    }
                    note_frame(sp->source_frame);
                    note_frame(sp->parent_id);
                }
            }
            cur = cur->parent();
        }
    }
    if (visited_envs.insert(&top_env()).second)
        push_env(top_env());
    if (require_inject_env_ && visited_envs.insert(require_inject_env_).second)
        push_env(*require_inject_env_);
    for (Env* m : modules_) {
        if (m && visited_envs.insert(m).second)
            push_env(*m);
    }
    for (const auto& h : held)
        work.push_back(h);
    // Issue #5294: see the file-mode reclaim — the serial limit is read
    // before the codec roots below.
    std::uint64_t hash_mint_limit = 0;
    // Issue #4710: a finished-but-unjoined fiber's result lives ONLY in
    // the messaging partition's fiber:join registry (s_fiber_results),
    // which this walk cannot name. Without it the mark proved the
    // result's (hash) table unreachable, freed it, and the next mint
    // reused the slot before the joiner read it: an empty table (-1) or
    // another fiber's table (alias). The provider appears once the
    // messaging primitives are registered.
    {
        std::vector<std::int64_t> fiber_results;
        if (fiber_result_roots::collect(fiber_results) > 0) {
            work.reserve(work.size() + fiber_results.size());
            for (const auto raw : fiber_results)
                work.push_back(EvalValue(raw));
        }
        // Issue #4849: same root set for the tree-walker reclaim — a
        // pending overlay define / set! value is reachable by the program
        // through fiber:overlay-get and the eventual commit.
        std::vector<std::int64_t> overlay_pending;
        if (fiber_overlay_roots::collect(overlay_pending) > 0) {
            work.reserve(work.size() + overlay_pending.size());
            for (const auto raw : overlay_pending)
                work.push_back(EvalValue(raw));
        }
        std::vector<std::int64_t> metrics_keys;
        if (metrics_intern_roots::collect(metrics_keys) > 0) {
            work.reserve(work.size() + metrics_keys.size());
            for (const auto raw : metrics_keys)
                work.push_back(EvalValue(raw));
        }
    }
    // Issue #5294: same critical section as the file-mode reclaim. The size
    // sample stays WITH the collect: moving it after this lock, or leaving
    // the early snapshot in front of a later collect, is the window that
    // wiped the inner cons.
    {
        codec_inflight_roots::RegistryLock codec_registry;
        hash_mint_limit = hash_mint_serial_next_.load(std::memory_order_acquire);
        std::vector<std::int64_t> codec_values;
        if (codec_inflight_roots::collect(codec_values) > 0) {
            work.reserve(work.size() + codec_values.size());
            for (const auto raw : codec_values)
                work.push_back(EvalValue(raw));
        }
        n_strings = string_heap_.size();
        string_mint_limit_at_mark_ = string_heap_.mint_serial_limit();
        free_at_mark = string_heap_.free_slot_snapshot();
        n_floats = static_cast<std::size_t>(aura_float_pool_high_water());
        aura_float_pool_free_snapshot(float_free_at_mark);
        float_mint_limit = aura_float_pool_mint_limit();
        n_jit_strings = static_cast<std::size_t>(aura_jit_pool_size());
        aura_jit_string_pool_free_snapshot(jit_string_free_at_mark);
        jit_string_mint_limit = aura_jit_string_pool_mint_limit();
        {
            std::scoped_lock lock(alloc_storage_lock_);
            drain_all_pair_tlabs_locked();
            n_pairs = pairs_.size();
            n_vecs = vector_heap_.size();
        }
    }
    marks.reset_all_exact(
        GcHeapBoundsProvider{
            .n_pairs = n_pairs,
            .n_jit_pairs =
                static_cast<std::size_t>(aura_pair_jit_high_water() - aura_pair_jit_base()),
            .n_vecs = n_vecs,
            .n_cells = n_cells,
            .n_errs = n_errs,
            .n_strings = n_strings,
            .n_floats = n_floats,
            .n_jit_strings = n_jit_strings,
            .n_hashes = 0,
            .n_opaque = 0,
        },
        /*include_hash=*/false);
    // Issue #4608: the intern caches hold string indices (symbol
    // names, quote literals, keywords). They are roots: a cached
    // index must never be released under the cache.
    {
        std::scoped_lock lock(alloc_storage_lock_);
        if (!error_values_.empty())
            work.push_back(error_values_[0]);
        for (const auto& entry : short_str_cache_)
            work.push_back(entry.second);
        for_each_string_intern_live([&work](const EvalValue& v) { work.push_back(v); });
        for_each_keyword_intern_live([&work](const EvalValue& v) { work.push_back(v); });
        // The float-literal intern holds boxed float-pool indices (per node,
        // bit-exact). Like the string intern, a cached box is a root: it must
        // never be released under the cache, or the next literal eval serves
        // a reused slot holding another value.
        for_each_float_intern_live([&work](const EvalValue& v) { work.push_back(v); });
        if (last_eval_current_result_)
            work.push_back(*last_eval_current_result_);
    }
    // Issue #4787: the capture-snapshot cache is NOT a root set.
    //
    // #4608 made every cached CapSnapshot a root so that a snapshot's
    // bindings (and their string/hash slots) could not be released under
    // the cache. That is unnecessary for the tree walker: a snapshot is an
    // exact copy of its source frame's bindings (cap_snap_for_frame copies
    // bindings_ / bindings_symid_ under the frame's shard lock, and frames
    // are immutable after fill), so every value a live snapshot holds is
    // already marked through the frame it was built from - and that frame
    // is marked because the live Env holding the snapshot is walked below
    // (push_env + note_frame(snapshot->source_frame)).
    //
    // Worse, it made the GC defeat itself: the cache is keyed per capture
    // frame and only evicted on reuse / truncate / compact, so every call
    // that materialises a closure leaves one entry behind. Rooting those
    // bindings resurrected each dead capture frame's cell -> closure ->
    // capture-frame chain, so live_frame marked every frame the sweep was
    // supposed to free (measured: live=3 of 40017 before the cache roots,
    // live=40016 after). EnvFrame slots were then never recycled and the
    // arena filled to kMaxSlots; at that point alloc_env_frame returns
    // NULL_ENV_ID and a closure is built with no capture, so its free
    // variables read unbound far from the cause ("8:32: unbound variable:
    // cap" inside an inner named let, #4787).
    //
    // Entries for frames the sweep does NOT mark live are dropped below
    // with the frame (dead_snaps), which also bounds the cache to the live
    // capture frames instead of growing one entry per call.
    // Issue #4632: inactive workspace define closures live in the
    // switch snapshot, not in the shared cells. Mark them so a
    // reclaim between switches does not erase the closure the next
    // switch will reinstall.
    for (const auto& snap : switch_define_snaps_) {
        for (const auto& e : snap.entries)
            work.push_back(e.value);
    }

    auto absorb = [&](std::vector<EnvId>& ids) {
        if (ids.empty())
            return;
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        // Issue #5784: a frame minted after the snapshot is past n_frames.
        // Sweep keeps that range (newborn). Scanning it marks an old string
        // stored only in the new frame; skipping it freed the slot.
        if (live_frame.size() < env_frames_.size()) {
            const std::size_t grown = env_frames_.size();
            live_frame.resize(grown, 0);
            frame_scanned.resize(grown, 0);
        }
        std::vector<EnvId> queue;
        queue.swap(ids);
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            const EnvId id = queue[qi];
            if (id == NULL_ENV_ID || static_cast<std::size_t>(id) >= live_frame.size())
                continue;
            if (frame_scanned[id])
                continue;
            frame_scanned[id] = 1;
            live_frame[id] = 1;
            const EnvFrame& fr = env_frames_[id];
            // Issue #5433: aligned mirrors need one walk, not two.
            if (fr.bindings_.size() == fr.bindings_symid_.size()) {
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            } else {
                for (const auto& b : fr.bindings_)
                    work.push_back(b.second);
                for (const auto& b : fr.bindings_symid_)
                    work.push_back(b.second);
            }
            const EnvId parent = fr.parent_id;
            if (parent != NULL_ENV_ID && static_cast<std::size_t>(parent) < live_frame.size() &&
                !frame_scanned[parent])
                queue.push_back(parent);
        }
    };
    absorb(pending);

    // Issue #4597: snapshot before the walk. Newborn slots stay unmarked
    // and are not finalized.
    std::vector<std::uint32_t> opaque_gen;
    std::vector<std::uint8_t> opaque_free_at_mark;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto gens = ffi_runtime_.opaque_generations();
        opaque_gen.assign(gens.begin(), gens.end());
        const auto frees = ffi_runtime_.opaque_free_flags();
        opaque_free_at_mark.assign(frees.begin(), frees.end());
        GcHeapTraits<HeapKind::Opaque>::reset(seen_opaque, opaque_heap_.size());
    }

    FileModeReclaimView view;
    FileModeMarkContext mark_ctx{work,        seen_pair,     seen_jit_pair,   seen_vec,
                                 seen_hash,   seen_ev_cell,  seen_err,        seen_ir,
                                 live_tw,     view,          pairs_,          vector_heap_,
                                 cells_,      error_values_, seen_opaque,     opaque_gen,
                                 seen_string, seen_float,    live_channel_ids};
    mark_ctx.seen_jit_string = &seen_jit_string;
    mark_ctx.init_fast_ptrs(vector_layout_);
    if (gc_verify_enabled()) {
        mark_ctx.verify_counter = &gc_verify_shared_to_private_;
        mark_ctx.pair_owner = &pairs_;
        mark_ctx.vec_owner = &vector_arena_owner_;
        mark_ctx.cell_owner = &cells_;
        mark_ctx.string_owner = &string_arena_owner_;
    }
    std::vector<std::uint64_t> pending_closures;
    mark_ctx.pending_closures = &pending_closures;
    seed_pinned_closures_5535(closures_shards_, pending_pins, pending_closures);
    // Issue #5518 phase 2: every registered execution context (parked fibers
    // and thread fallbacks) exposes its slot mirrors; fold them into the same
    // mark so a pair only a frame holds survives. Captureless lambda -> the
    // C callback the runtime expects.
    scan_jit_and_raii_roots_6135(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_jit_child(types::EvalValue{raw},
                                        *static_cast<FileModeMarkContext*>(ud));
        },
        &mark_ctx);
    if (aura_pair_roots_overflowed() != 0) [[unlikely]] {
        const std::size_t n_cons = std::min(mark_ctx.seen_pair.size(), mark_ctx.pairs.size());
        for (std::size_t ci = 0; ci < n_cons; ++ci) {
            if (!mark_ctx.pairs.slot_on_freelist(ci))
                file_reclaim_mark_child(types::EvalValue{static_cast<std::int64_t>((ci << 6) | 1u)},
                                        mark_ctx);
        }
    }
    aura_host_gc_for_each_snapshot(
        [](std::int64_t raw, void* ud) {
            file_reclaim_mark_child(types::EvalValue{raw}, *static_cast<FileModeMarkContext*>(ud));
        },
        &mark_ctx);
    std::unordered_set<std::uint64_t> expanded;
    std::size_t marked_count = 0;
    // Issue #4613: the hash-table slot snapshot (the table pointer per
    // slot) taken under the mark's own hash lock. The release compares
    // the slot's table against it, so a table re-minted (or grown)
    // between the mark and the release is left alone.
    std::vector<FlatHashTable*> hash_at_mark;
    bool hash_snapshot_taken = false;
    if (gc_concurrent_mark_enabled_5740() && !gc_verify_enabled() && pairs_.size() >= 65536) {
        std::size_t parallel_marked = 0;
        const auto pkts = parallel_mark_pair_packets_5740(
            work, pairs_, cells_, vector_heap_, seen_pair, seen_ev_cell, seen_vec, seen_string,
            seen_float, &seen_jit_string, mark_ctx.jit_base, parallel_marked);
        if (pkts > 0) {
            gc_parallel_mark_packets_total_.fetch_add(pkts, std::memory_order_relaxed);
            marked_count += parallel_marked;
        }
    }
    for (int guard = 0; guard < 1000000; ++guard) {
        {
            std::scoped_lock hash_lock(hash_tables_mtx_);
            GcHeapTraits<HeapKind::Hash>::grow(seen_hash, g_hash_tables.size());
            if (!hash_snapshot_taken) {
                hash_at_mark.assign(g_hash_tables.begin(), g_hash_tables.end());
                hash_snapshot_taken = true;
            }
            while (!work.empty()) {
                const EvalValue cur_v = work.back();
                work.pop_back();
                ++marked_count;
                file_reclaim_mark_value(cur_v, mark_ctx);
            }
        }
        std::vector<EnvId> more;
        // Issue #5535: same pending-closure expansion as file-mode reclaim.
        expand_pending_closures_5535(closures_shards_, pending_closures, expanded, pending_pins,
                                     live_tw, seen_ir, more,
                                     [](std::uint64_t id) { return closures_shard_index(id); });
        if (more.empty() && pending_closures.empty())
            break;
        absorb(more);
        if (work.empty() && pending_closures.empty())
            break;
    }

    const std::uint64_t trace_tw_mark_end_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_tw_mark_wall_end_ms = aura::gc_trace::now_wall_ms();
    gc_nopointers_vecs_skipped_.fetch_add(mark_ctx.nopointers_vecs_skipped,
                                          std::memory_order_relaxed);
    gc_nopointers_hashes_skipped_.fetch_add(mark_ctx.nopointers_hashes_skipped,
                                            std::memory_order_relaxed);
    gc_immkey_hashes_scanned_.fetch_add(mark_ctx.immkey_hashes_scanned, std::memory_order_relaxed);
    gc_pair_chain_fast_marked_.fetch_add(mark_ctx.pair_chain_fast_marked,
                                         std::memory_order_relaxed);
    aura::gc_trace::record_stw_phase(
        "mark", "tw_reclaim", trace_fm_start_us, trace_tw_mark_end_us, trace_fm_wall_start_ms,
        trace_tw_mark_wall_end_ms,
        static_cast<std::uint64_t>(marked_count + mark_ctx.pair_chain_fast_marked), 0);

    if (deferred != nullptr) {
        // Issue #5761: the caller sweeps the closure registry after the
        // parked threads run again (tw_closure_sweep_lock / _run). The
        // verdict below is the whole input of that sweep.
        auto& job = deferred->closure_sweep;
        job.hi = closure_hi_at_mark;
        job.pin_freeze = pending_pins.freeze;
        job.pinned = std::move(pending_pins.ids);
        job.live_tw = std::move(live_tw);
        job.seen_ir = std::move(seen_ir);
        job.armed = true;
    } else {
        // Issue #4891: owner stamps of the closures swept below are dropped
        // when this goes out of scope — after the shard locks (never nested).
        SweptClosureStamps swept_stamps(*this);
        {
            aura::compiler::lock_order::AuditScope lo_closures(
                aura::compiler::lock_order::Level::Closures);
            std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
            for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
                cl_lock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
            bump_closures_apply_epoch();
            drop_apply_closure_tls();
            for (auto& cl_sh : closures_shards_) {
                for (auto it = cl_sh.map.begin(); it != cl_sh.map.end();) {
                    const auto id = it->first;
                    if (pending_pins(id) || id >= closure_hi_at_mark || live_tw.contains(id) ||
                        seen_ir.contains(id) || it->second.arena_frame_id != 0) {
                        ++it;
                        continue;
                    }
                    invalidate_closure_lifetime(it->second);
                    swept_stamps.note(it->first);
                    it = cl_sh.map.erase(it);
                }
            }
        }
        // Issue #5662 P1-3: drop owner stamps whose closure left the map
        // through a path that did not carry the SweptClosureStamps batch.
        if (should_prune_closure_stamps_6018_gc())
            (void)prune_closure_tenant_stamps();
    }

    std::vector<EnvId> dead_snaps;
    {
        std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> ef_barrier;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            ef_barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
        std::unique_lock<std::shared_mutex> wlock(env_frames_mtx_);
        if (env_frame_on_freelist_.size() < env_frames_.size())
            env_frame_on_freelist_.resize(env_frames_.size(), 0);
        std::vector<EnvId> rebuilt;
        rebuilt.reserve(env_frames_.size());
        std::size_t newly = 0;
        for (std::size_t i = 0; i < env_frames_.size(); ++i) {
            const bool live = i < live_frame.size() && live_frame[i] != 0;
            // Allocated after the snapshot: another fiber's frame. Keep it.
            const bool newborn = i >= n_frames;
            if (live || newborn) {
                env_frame_on_freelist_[i] = 0;
                continue;
            }
            bool withheld_for_deferred_clear = false;
            if (!env_frame_on_freelist_[i]) {
                if (env_frames_[i].is_tlab_spare()) {
                    env_frames_[i].set_tlab_spare(false);
                } else {
                    if (deferred != nullptr) {
                        // Issue #6087 (G3): keep off env_frame_reuse_ until
                        // tw_frame_sweep_run clears it in bounded batches.
                        deferred->frame_sweep.dead.push_back(static_cast<EnvId>(i));
                        withheld_for_deferred_clear = true;
                    } else {
                        EnvFrame& fr = env_frames_[i];
                        fr.invalidate_lookup_index();
                        fr.bindings_.clear();
                        fr.bindings_symid_.clear();
                        fr.bindings_linear_ownership_state_.clear();
                        fr.pool_ = nullptr;
                        fr.live_safe_top_ = false; // Issue #5059
                        fr.version_ = INVALID_VERSION;
                    }
                    ++newly;
                }
            }
            env_frame_on_freelist_[i] = 1;
            const auto id = static_cast<EnvId>(i);
            if (!withheld_for_deferred_clear)
                rebuilt.push_back(id);
            dead_snaps.push_back(id);
        }
        // Issue #5057 AC4 / #5100: count frames newly handed back, not the
        // frames that were already on the freelist.
        env_frame_reclaimed_total_.fetch_add(newly, std::memory_order_relaxed);
        env_frame_reuse_ = std::move(rebuilt);
        env_frame_tlab_epoch_.fetch_add(1, std::memory_order_release);
        if (deferred != nullptr)
            deferred->frame_sweep.armed = !deferred->frame_sweep.dead.empty();
    }
    if (deferred != nullptr) {
        // Issue #5761: unlinked after the release (tw_cap_snap_sweep_run).
        deferred->snap_ids = std::move(dead_snaps);
        dead_snaps.clear();
    }
    if (!dead_snaps.empty()) {
        bool erased = false;
        for (const EnvId id : dead_snaps) {
            auto& cs = cap_snap_shard(id);
            std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
            if (deferred == nullptr) {
                erased = cs.cap_snap_cache_.erase(id) > 0 || erased;
                continue;
            }
            // Issue #5761: unlink now, free after the epoch.
            if (auto node = cs.cap_snap_cache_.extract(id); !node.empty()) {
                deferred->snaps.push_back(std::move(node));
                erased = true;
            }
        }
        if (erased)
            cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
    }

    // Issue #4608: release the string slots the mark found
    // unreachable. They go on the heap's free list, so the next mint
    // reuses a slot instead of growing the heap — a loop that mints
    // and drops strings keeps a flat heap (and a flat RSS) instead of
    // one slot per minted string.
    const auto live_strings = release_unreachable_string_slots(seen_string, free_at_mark);
    // Issue #4613: release the hash tables the mark found unreachable.
    // The table's block is freed and the slot goes on the hash free
    // list, so the next (hash) mint reuses the slot instead of leaking
    // the block (a 32-slot table is ~560 bytes). A table this
    // evaluator did not mint is left alone.
    std::uint64_t live_hash_bytes = 0;
    const auto live_hash_units =
        release_unreachable_hash_tables(seen_hash, hash_at_mark, hash_mint_limit, &live_hash_bytes);
    // Release the float-pool slots the mark found unreachable (this owner
    // only). The dead slots go on the pool free list for aura_alloc_float to
    // reuse, so a general-path float loop keeps a flat pool instead of one
    // slot per op — the float-pool face of the string slot reclaim above.
    const auto live_floats = aura_float_pool_release_unmarked(
        seen_float, float_free_at_mark,
        AuraPoolSweepWindow{.mint_limit = float_mint_limit, .owner_tenant = capability_tenant_id_});

    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto voidv = types::make_void();
        cell_reuse_eval_.clear();
        cell_reuse_eval_.reserve(std::min<std::size_t>(n_cells, 1uz << 20));
        const auto cell_n = std::min(n_cells, cells_.size());
        cell_tlab_epoch_.fetch_add(1, std::memory_order_release);
        // Issue #4474: reachable counts drive the dynamic reclaim triggers.
        std::size_t live_cells = 0;
        std::size_t live_pairs = 0;
        std::size_t live_vecs = 0;
        live_cells = cells_.reclaim_unmarked_cells(
            seen_ev_cell.data(), cell_n, cell_reuse_eval_, [&](std::size_t i) {
                // Issue #5909: a pinned slot is never put on the freelist.
                return gc_pin_registry_->pinned.get(i) || cells_.slot_pinned(i);
            });
        cells_.reclaim_empty_blocks();
        tw_cell_freelist_at_sweep_.store(cell_reuse_eval_.size(), std::memory_order_relaxed);
        // A plain parent waiting in fiber:join takes a blocked-wait
        // collection while the body keeps allocating (#5761). Keep pair
        // slots in place for that mid-body sweep so the running body's pair
        // high-water survives until its exit mark (#4758/#5292); other
        // object classes still reclaim.
        const bool defer_pair_sweep = aura_tw_blocked_wait_collect_active() != 0 &&
                                      aura_tw_blocked_wait_keep_pairs_active() != 0;
        const auto pair_n = std::min(n_pairs, pairs_.size());
        if (defer_pair_sweep) {
            if (inc_gc_ != nullptr)
                inc_gc_->pair_sweep_deferred = true;
            live_pairs = pair_n;
            for (std::size_t i = 0; i < pair_n; ++i) {
                if (seen_pair.is_live(i) || pairs_.owner_at(i) != 0) {
                    seen_pair.force_old_in_sweep(i, GcMarkStage::Sweeping);
                    pairs_.clear_slot_freelist(i);
                }
            }
        } else {
            pair_reuse_freelist_.clear();
            pair_reuse_freelist_.reserve(std::min<std::size_t>(pair_n, 1uz << 20));
            std::size_t trim_keep = std::size_t{0};
            live_pairs = pairs_.reclaim_unmarked_pairs(
                seen_pair.data(), pair_n, pair_reuse_freelist_,
                [&](std::size_t i) {
                    static const bool trace_void_5518 =
                        std::getenv("AURA_PAIR_GC_TRACE") != nullptr;
                    if (i < g_pair_slots.size() && g_pair_slots[i]) {
                        if (trace_void_5518)
                            std::fprintf(stderr, "[5518] pairs-void id=%zu\n", i);
                        g_pair_slots[i]->car = voidv.val;
                        g_pair_slots[i]->cdr = voidv.val;
                    }
                },
                &trim_keep);
            trim_pair_tail_after_reclaim(seen_pair.span(), n_pairs, trim_keep);
        }
        pairs_.refresh_live_counts();
        pairs_.reclaim_empty_blocks();
        // Issue #5518 phase 2: reclaim JIT heap pairs. Armed only in root
        // mode, and only when every active native frame is rooted in THIS
        // thread (global count == this thread's root depth); another
        // thread's frame would have roots this mark cannot see. Unmarked
        // ids above the evaluator index space are dead: clear the cell,
        // hand the slot to the thread free list, recycle the id.
        // Issue #5518: global gate now that every context is registered:
        // every live native frame must have pushed its mirror somewhere.
        if (aura_pair_gc_armed() && aura_jit_frames_active() == aura_pair_roots_total_depth()) {
            const std::uint64_t jit_base = aura_pair_jit_base();
            const std::size_t jit_n = std::min<std::size_t>(
                static_cast<std::size_t>(aura_pair_jit_high_water() - jit_base),
                seen_jit_pair.size());
            for (std::size_t jx = 0; jx < jit_n; ++jx) {
                if (seen_jit_pair.is_live(jx))
                    continue;
                const std::size_t id = static_cast<std::size_t>(jit_base) + jx;
                PairSlot* jit_slot = g_pair_slots[id];
                if (!jit_slot)
                    continue;
                if (g_pair_slots.load_tenant(id) != capability_tenant_id_)
                    continue;
                if (g_pair_slots.release(id, jit_slot)) {
                    static const bool trace5518 = std::getenv("AURA_PAIR_GC_TRACE") != nullptr;
                    if (trace5518)
                        std::fprintf(stderr, "[5518] jit-sweep free id=%zu frames=%llu roots=%u\n",
                                     id, static_cast<unsigned long long>(aura_jit_frames_active()),
                                     aura_pair_roots_depth());
                    aura_pair_slot_free(jit_slot);
                    aura_pair_id_recycle(id);
                }
            }
            (void)aura_jit_string_pool_release_unmarked_range(
                seen_jit_string, jit_string_free_at_mark,
                AuraPoolSweepWindow{
                    .mint_limit = jit_string_mint_limit, .begin_idx = 0, .end_idx = n_jit_strings},
                nullptr);
        }
        if (vector_on_freelist_.size() < n_vecs)
            vector_on_freelist_.resize(n_vecs, 0);
        vector_reuse_freelist_.clear();
        const auto vec_n = std::min(n_vecs, vector_heap_.size());
        std::uint64_t live_vec_bytes = 0;
        for (std::size_t i = 0; i < vec_n; ++i) {
            if (seen_vec.is_live(i) ||
                (i < vector_arena_owner_.size() && vector_arena_owner_[i] != 0)) {
                vector_on_freelist_[i] = 0;
                ++live_vecs;
                live_vec_bytes +=
                    sizeof(std::vector<EvalValue>) +
                    vector_slot(VectorSlotId::from_size(i)).size() * sizeof(EvalValue);
                continue;
            }
            if (!vector_on_freelist_[i]) {
                if (vector_slot(VectorSlotId::from_size(i)).capacity() > 64)
                    vector_slot(VectorSlotId::from_size(i)).clear_and_release();
                else
                    vector_slot(VectorSlotId::from_size(i)).clear();
            }
            vector_on_freelist_[i] = 1;
            vector_reuse_freelist_.push_back(i);
        }
        trim_vector_tail_after_reclaim(seen_vec.span(), n_vecs);
        // Issue #4525: capture the burst rate the mark fired on before
        // the reset — note_live_set uses it to detect allocation bursts.
        const auto mints_at_mark = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
        file_heap_allocs_since_reclaim_.store(0, std::memory_order_relaxed);
        file_heap_bytes_since_reclaim_.store(0, std::memory_order_relaxed);
        // Issue #5924: full mark -> every reachable error was visited.
        (void)sweep_primitive_error_store(seen_err, n_errs, err_free_at_mark);
        const std::size_t dead_pairs = reclaim_dead_slots(n_pairs, live_pairs);
        const std::size_t dead_high_water =
            dead_pairs + reclaim_dead_slots(n_vecs, live_vecs) +
            reclaim_dead_slots(n_strings, live_strings) + reclaim_dead_slots(n_cells, live_cells) +
            reclaim_dead_slots(n_floats, static_cast<std::size_t>(live_floats));
        const std::size_t live_mark = live_pairs + live_vecs + live_cells + live_strings +
                                      live_hash_units + static_cast<std::size_t>(live_floats);
        tw_last_live_.store(live_mark, std::memory_order_relaxed);
        tw_last_freed_.store(dead_high_water, std::memory_order_relaxed);
        note_live_set_for_reclaim_trigger(
            live_mark, mints_for_burst_double(mints_at_mark, dead_pairs, dead_high_water),
            dead_high_water);
        const std::uint64_t live_bytes =
            static_cast<std::uint64_t>(live_pairs) * sizeof(Pair) +
            static_cast<std::uint64_t>(live_strings) * sizeof(std::string) + live_vec_bytes +
            static_cast<std::uint64_t>(live_cells) * sizeof(EvalValue) + live_hash_bytes;
        const std::uint64_t next_bytes_trigger =
            std::max<std::uint64_t>(kReclaimBytesFloor, live_bytes / 4);
        file_heap_bytes_trigger_.store(next_bytes_trigger, std::memory_order_relaxed);
    }
    tw_closure_allocs_.store(0, std::memory_order_relaxed);
    // Issue #4525: benchmark observability — a full whole-heap mark ran.
    ++file_heap_reclaim_runs_;
    // Issue #4597: same finalizer pass as file-mode reclaim. The suite's
    // tree walker hits this function, not reclaim_file_mode_unreachable.
    std::vector<std::pair<void*, void*>> native_fins;
    {
        std::scoped_lock lock(alloc_storage_lock_);
        ffi_runtime_.keep_newborn_opaques(seen_opaque.mut_span(), opaque_gen, opaque_free_at_mark);
        ffi_runtime_.mark_live_view_owners(seen_opaque.mut_span());
        native_fins = ffi_runtime_.take_unreachable_handles(opaque_heap_, seen_opaque.span());
        // Issue #5711: dead views (std/bytes slices) give their slot back.
        (void)ffi_runtime_.recycle_unreachable_views(opaque_heap_, seen_opaque.span());
    }
    for (const auto& fp : native_fins)
        FFIRuntime::run_native_finalizer(fp.first, fp.second);
    // Issue #4854: settle channels whose tagged id no live value names.
    (void)sweep_unreachable_channels_4854(channels_, channels_free_, channels_mtx_,
                                          channels_at_mark, std::move(live_channel_ids));
    // Issue #5738: trim dead trailing string blocks, shrink oversized
    // incremental scratch buffers if a sync (gc-heap) reclaimed a spike,
    // run bounded sparse-region evacuation if fragmentation > 25%, and
    // scavenge empty regions to OS.
    (void)string_heap_.trim_dead_tail_blocks(n_strings, &string_slot_tenants_);
    if (IncGcState* st = inc_gc_.get(); st != nullptr && st->phase == IncGcState::Phase::Idle) {
        const std::size_t live_pairs_cur = pairs_.size();
        if (st->marks.marks<HeapKind::Pair>().capacity() >= 512uz * 1024 &&
            st->marks.marks<HeapKind::Pair>().capacity() >
                std::max<std::size_t>(live_pairs_cur * 4, 65536)) {
            st->marks.marks<HeapKind::Pair>().release_memory();
            st->pair_free_at_mark.clear();
            st->pair_free_at_mark.shrink_to_fit();
        }
        const std::size_t live_str_cur = string_heap_.size();
        if (st->marks.marks<HeapKind::String>().capacity() >= 512uz * 1024 &&
            st->marks.marks<HeapKind::String>().capacity() >
                std::max<std::size_t>(live_str_cur * 4, 65536)) {
            st->marks.marks<HeapKind::String>().release_memory();
            st->free_at_mark.clear();
            st->free_at_mark.shrink_to_fit();
        }
        if (st->work.capacity() >= 64uz * 1024) {
            st->work.clear();
            st->work.shrink_to_fit();
        }
    }
    {
        const auto rsnap = aura::region_heap::global_heap().snapshot();
        if (rsnap.fragmentation_pct > 25 && rsnap.occ_hist[0] > 0) {
            std::scoped_lock hlock(hash_tables_mtx_);
            (void)aura_gc_evacuate_sparse_hash_tables(1024);
        }
        (void)aura::region_heap::global_heap().scavenge_free_regions(/*force_all=*/false);
    }
    aura::gc_trace::record_stw_phase("sweep", "tw_reclaim", trace_tw_mark_end_us,
                                     aura::gc_trace::now_steady_us(), trace_tw_mark_wall_end_ms,
                                     aura::gc_trace::now_wall_ms());
    return true;
}

namespace {

    // Issue #5740: runtime config helpers for TLAB, work-packet parallel mark,
    // and SATB overflow fallback.
    [[nodiscard]] bool gc_tlab_enabled_5740() noexcept {
        static const bool enabled = []() {
            const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_TLAB);
            if (!raw || raw[0] == '\0')
                return true;
            const std::string_view val(raw);
            return val != "0" && val != "false" && val != "FALSE" && val != "off" && val != "OFF";
        }();
        return enabled;
    }

    [[nodiscard]] bool gc_concurrent_mark_enabled_5740() noexcept {
        static const bool enabled = []() {
            // Issue #5931: the knob controls PARALLEL marking (several GC
            // workers), not concurrent marking with the mutator. The new name
            // wins when set; AURA_GC_CONCURRENT stays as a compatibility
            // alias for existing scripts.
            const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_PARALLEL_MARK);
            if (!raw || raw[0] == '\0')
                raw = ::aura::config::raw(::aura::config::Key::AURA_GC_CONCURRENT);
            if (!raw || raw[0] == '\0')
                return true;
            const std::string_view val(raw);
            return val != "0" && val != "false" && val != "FALSE" && val != "off" && val != "OFF";
        }();
        return enabled;
    }

    [[nodiscard]] std::size_t gc_satb_max_entries_5740() noexcept {
        static const std::size_t cap = []() {
            const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_SATB_MAX);
            if (!raw || raw[0] == '\0')
                return std::size_t{262144};
            const unsigned long long parsed = std::strtoull(raw, nullptr, 10);
            return parsed == 0 ? std::size_t{262144} : static_cast<std::size_t>(parsed);
        }();
        return cap;
    }

    // Issue #5740: thread-local PairTlab holder supporting up to 4 live
    // Evaluators per thread. Marks nodes as thread_exited on thread exit so
    // Evaluator::drain_all_pair_tlabs_locked can reclaim leftovers without UAF.
    struct PairTlabTls5740 {
        struct Entry {
            const Evaluator* eval = nullptr;
            std::shared_ptr<PairTlabNode> node;
        };
        std::array<Entry, 4> entries{};
        std::size_t count = 0;
        // Issue #6163: fast-path cache for the owning thread's current
        // (Evaluator, instance) TLAB node and WorkerTlabContext. The node is
        // still owned by entries[] (shared_ptr), so eviction/replacement must
        // clear these raw pointers before dropping the old shared_ptr.
        const Evaluator* fast_eval = nullptr;
        std::uint64_t fast_instance = 0;
        PairTlabNode* fast_node = nullptr;
        ::aura::compiler::WorkerTlabContext* fast_ctx = nullptr;

        void clear_fast_if(PairTlabNode* old) noexcept {
            if (fast_node != old)
                return;
            fast_eval = nullptr;
            fast_instance = 0;
            fast_node = nullptr;
            fast_ctx = nullptr;
        }

        ~PairTlabTls5740() {
            for (std::size_t idx = 0; idx < count; ++idx) {
                if (entries[idx].node)
                    entries[idx].node->thread_exited.store(true, std::memory_order_release);
            }
        }

        PairTlabNode* get_or_create(const Evaluator* eval, PairTlabRegistry& reg) {
            for (std::size_t idx = 0; idx < count; ++idx) {
                if (entries[idx].eval == eval) {
                    if (entries[idx].node &&
                        !entries[idx].node->detached.load(std::memory_order_acquire))
                        return entries[idx].node.get();
                    auto* old = entries[idx].node.get();
                    entries[idx].node = reg.register_node();
                    clear_fast_if(old);
                    return entries[idx].node.get();
                }
            }
            auto node = reg.register_node();
            PairTlabNode* raw = node.get();
            if (count < entries.size()) {
                entries[count++] = Entry{eval, std::move(node)};
            } else {
                // Evict slot 0 safely.
                auto* old = entries[0].node.get();
                if (entries[0].node)
                    entries[0].node->thread_exited.store(true, std::memory_order_release);
                entries[0] = Entry{eval, std::move(node)};
                clear_fast_if(old);
            }
            return raw;
        }

        [[nodiscard]] PairTlabNode* get_fast(const Evaluator* eval, std::uint64_t instance,
                                             PairTlabRegistry& reg) {
            if (fast_node != nullptr && fast_eval == eval && fast_instance == instance &&
                !fast_node->detached.load(std::memory_order_relaxed)) {
                if (fast_ctx == nullptr || fast_ctx->owner != eval ||
                    fast_ctx->instance != instance) {
                    fast_ctx = &::aura::compiler::worker_tlab_context(eval, instance);
                    fast_ctx->pair_tlab_node = fast_node;
                } else if (fast_ctx->pair_tlab_node != fast_node) {
                    fast_ctx->pair_tlab_node = fast_node;
                }
                return fast_node;
            }
            PairTlabNode* node = get_or_create(eval, reg);
            fast_eval = eval;
            fast_instance = instance;
            fast_node = node;
            fast_ctx = &::aura::compiler::worker_tlab_context(eval, instance);
            fast_ctx->pair_tlab_node = node;
            return node;
        }
    };

    thread_local PairTlabTls5740 tls_pair_tlab_5740{};

    // Issue #5740: parallel WorkPacket pair-chain pre-mark for large heaps.
    // Processes pure RefPair items across bounded worker threads using atomic
    // seen_pair / seen_string / seen_float flags and feeds non-pair children
    // back into `work` so complex objects (vectors, hashes, closures) stay on
    // the exact main mark path.
    std::uint64_t parallel_mark_pair_packets_5740(
        std::vector<EvalValue>& work, const PairHeap& pairs, const CellHeap& cells,
        const std::vector<EvalVector>& vecs, GcMarkArray& seen_pair, GcMarkArray& seen_ev_cell,
        GcMarkArray& seen_vec, GcMarkArray& seen_string, GcMarkArray& seen_float,
        GcMarkArray* seen_jit_string, std::uint64_t jit_base, std::size_t& out_marked_count,
        std::uint64_t deadline_us, std::atomic<bool>* out_budget_hit) {
        const std::size_t pair_n = std::min(seen_pair.size(), pairs.size());
        const std::size_t cell_n = std::min(seen_ev_cell.size(), cells.size());
        const std::size_t vec_n = std::min(seen_vec.size(), vecs.size());
        const std::size_t str_n = seen_string.size();
        const std::size_t flt_n = seen_float.size();
        auto mark_jit_str_6013 = [&](std::size_t idx) {
            if (seen_jit_string != nullptr && idx < seen_jit_string->size()) {
                std::atomic_ref<Mark> bit(seen_jit_string->data()[idx]);
                bit.store(Mark::Old, std::memory_order_relaxed);
            }
        };
        // Issue #6019/#6021: an incremental slice (deadline_us != 0) must
        // stay inside its micro-budget. Spawning helper threads and joining
        // them costs more than the serial mark for a 250us slice, and under
        // HTTP load these per-park slices serialized every request on thread
        // creation. Full collections keep the parallel pre-mark.
        if (deadline_us != 0)
            return 0;
        const unsigned int hw = std::thread::hardware_concurrency();
        const std::size_t num_workers = hw >= 4 ? std::min<std::size_t>(hw / 2, 4) : 1;
        if (num_workers <= 1 || work.size() < 4 || pair_n < 65536)
            return 0;

        std::vector<std::int64_t> pair_roots;
        pair_roots.reserve(work.size());
        std::vector<EvalValue> non_pairs;
        non_pairs.reserve(work.size());
        auto classify_val = [&](EvalValue val) {
            const std::int64_t raw = val.val;
            if ((raw & 3) == 1) {
                const auto u = static_cast<std::uint64_t>(raw);
                const auto rtype = (u >> 2) & 0xFULL;
                const auto idx = static_cast<std::size_t>(u >> 6);
                if (rtype == aura::compiler::types::RefPair && idx < jit_base && idx < pair_n) {
                    pair_roots.push_back(raw);
                    return;
                }
            }
            non_pairs.push_back(val);
        };
        std::vector<EvalValue> expanded_cells;
        expanded_cells.reserve(work.size());
        for (const EvalValue val : work) {
            const std::int64_t raw = val.val;
            if ((raw & 3) == 1) {
                const auto u = static_cast<std::uint64_t>(raw);
                const auto rtype = (u >> 2) & 0xFULL;
                const auto idx = static_cast<std::size_t>(u >> 6);
                if (rtype == aura::compiler::types::RefCell && idx < cell_n) {
                    if (seen_ev_cell.is_dead(idx)) {
                        seen_ev_cell.mark_old(idx, GcMarkStage::Marking);
                        expanded_cells.push_back(cells[idx]);
                    }
                    continue;
                }
            }
            expanded_cells.push_back(val);
        }
        for (const EvalValue val : expanded_cells) {
            const std::int64_t raw = val.val;
            if ((raw & 3) == 1) {
                const auto u = static_cast<std::uint64_t>(raw);
                const auto rtype = (u >> 2) & 0xFULL;
                const auto idx = static_cast<std::size_t>(u >> 6);
                if (rtype == aura::compiler::types::RefVector && idx < vec_n &&
                    vecs[idx].size() >= 64) {
                    if (seen_vec.is_dead(idx)) {
                        seen_vec.mark_old(idx, GcMarkStage::Marking);
                        for (const EvalValue elem : vecs[idx])
                            classify_val(elem);
                    }
                    continue;
                }
            }
            classify_val(val);
        }
        if (pair_roots.size() < 2) {
            non_pairs.reserve(non_pairs.size() + pair_roots.size());
            for (const std::int64_t raw : pair_roots)
                non_pairs.push_back(EvalValue(raw));
            work.swap(non_pairs);
            return 0;
        }
        const std::size_t target_per_pkt = std::clamp<std::size_t>(
            pair_roots.size() / (num_workers * 2), 1, gc_packets::WorkPacket::kCapacity);
        gc_packets::WorkPacketQueue queue;
        gc_packets::WorkPacket cur_pkt;
        for (const std::int64_t raw : pair_roots) {
            cur_pkt.push(raw);
            if (cur_pkt.count >= target_per_pkt) {
                queue.push(std::move(cur_pkt));
                cur_pkt.clear();
            }
        }
        if (!cur_pkt.empty())
            queue.push(std::move(cur_pkt));
        if (queue.approx_size() < 2)
            return 0;
        work.swap(non_pairs);

        std::mutex spill_mu;
        std::vector<EvalValue> spilled;
        std::atomic<std::size_t> total_marked{0};
        // Review R1: one bounds-checked view per bitmap instead of raw
        // pointers with a hand-written limit check at every store. A wrong
        // vector/limit pairing is now a contract violation, not corruption.
        const ByteMarkTable seen_pair_t{seen_pair, Mark::Old};
        const ByteMarkTable seen_str_t{seen_string, Mark::Old};
        const ByteMarkTable seen_flt_t{seen_float, Mark::Old};

        const std::uint64_t packets_done = gc_packets::run_parallel_packets(
            queue, num_workers, [&](gc_packets::WorkPacket& pkt, gc_packets::WorkPacketQueue& q) {
                // Review R3: the loop below decodes every item as a pair id.
                // A packet tagged for another kernel would be silently
                // reinterpreted, so the tag is checked at the worker edge.
                contract_assert(pkt.kernel == gc_packets::Kernel::MarkSpan);
                std::vector<EvalValue> local_spill;
                gc_packets::WorkPacket out_pkt;
                std::size_t local_marked = 0;
                // Issue #5739 follow-up: the incremental slice passes its
                // pause deadline; an expired budget stops this packet and
                // hands its unmarked items back through the spill list.
                if (deadline_us != 0 && aura::gc_trace::now_steady_us() >= deadline_us) {
                    if (out_budget_hit)
                        out_budget_hit->store(true, std::memory_order_relaxed);
                    for (std::uint16_t i = 0; i < pkt.count; ++i)
                        local_spill.push_back(EvalValue(pkt.items[i]));
                    const std::scoped_lock lock(spill_mu);
                    spilled.insert(spilled.end(), local_spill.begin(), local_spill.end());
                    return;
                }

                auto handle_child = [&](std::int64_t child_raw) {
                    if ((child_raw & 1) == 0) {
                        if ((child_raw >> 1) >= aura::compiler::channel_id::kBase)
                            local_spill.push_back(EvalValue(child_raw));
                        return;
                    }
                    if ((child_raw & 3) == 3) {
                        const auto low8 = child_raw & 0xFF;
                        if (low8 == aura::compiler::types::kStringLow8) {
                            const auto idx = static_cast<std::size_t>(
                                static_cast<std::uint64_t>(child_raw) >> 8);
                            if (idx < str_n)
                                seen_str_t.mark(idx);
                            mark_jit_str_6013(idx);
                            return;
                        }
                        if (low8 == aura::compiler::types::kFloatLow8) {
                            const auto idx = static_cast<std::size_t>(
                                static_cast<std::uint64_t>(child_raw) >> 8);
                            if (idx < flt_n)
                                seen_flt_t.mark(idx);
                            return;
                        }
                        return;
                    }
                    if ((child_raw & 0x3F) ==
                        static_cast<std::int64_t>(aura::compiler::types::kRefLowTag)) {
                        const auto cpid =
                            static_cast<std::size_t>(static_cast<std::uint64_t>(child_raw) >> 6);
                        if (cpid < jit_base && cpid < pair_n) {
                            if (!seen_pair_t.is_marked(cpid)) {
                                out_pkt.push(child_raw);
                                if (out_pkt.full()) {
                                    q.push(std::move(out_pkt));
                                    out_pkt.clear();
                                }
                            }
                            return;
                        }
                    }
                    local_spill.push_back(EvalValue(child_raw));
                };

                for (std::uint16_t idx = 0; idx < pkt.count; ++idx) {
                    if ((idx & 31u) == 0 && deadline_us != 0 &&
                        aura::gc_trace::now_steady_us() >= deadline_us) {
                        if (out_budget_hit)
                            out_budget_hit->store(true, std::memory_order_relaxed);
                        if (!out_pkt.empty()) {
                            // WorkPacket is trivially copyable, so std::move
                            // is a no-op the linter rejects; pass a copy.
                            q.push(gc_packets::WorkPacket(out_pkt));
                            out_pkt.clear();
                        }
                        for (std::uint16_t j = idx; j < pkt.count; ++j)
                            local_spill.push_back(EvalValue(pkt.items[j]));
                        const std::scoped_lock lock(spill_mu);
                        spilled.insert(spilled.end(), local_spill.begin(), local_spill.end());
                        return;
                    }
                    std::size_t pid =
                        static_cast<std::size_t>(static_cast<std::uint64_t>(pkt.items[idx]) >> 6);
                    for (std::size_t step = 0; step < 256; ++step) {
                        if (pid >= pair_n)
                            break;
                        if (!seen_pair_t.test_and_set(pid))
                            break;
                        pairs.set_slot_mark(pid, Mark::Old);
                        ++local_marked;
                        const Pair pair_ref = pairs.load_slot(PairSlotId::from_size(pid));
                        handle_child(pair_ref.car.val);
                        const std::int64_t cdr_raw = pair_ref.cdr.val;
                        if ((cdr_raw & 0x3F) ==
                            static_cast<std::int64_t>(aura::compiler::types::kRefLowTag)) {
                            const auto next_pid =
                                static_cast<std::size_t>(static_cast<std::uint64_t>(cdr_raw) >> 6);
                            if (next_pid < jit_base && next_pid < pair_n) {
                                if (step + 1 < 256) {
                                    pid = next_pid;
                                    continue;
                                }
                                out_pkt.push(cdr_raw);
                                if (out_pkt.full()) {
                                    q.push(std::move(out_pkt));
                                    out_pkt.clear();
                                }
                                break;
                            }
                        }
                        handle_child(cdr_raw);
                        break;
                    }
                }
                if (!out_pkt.empty())
                    q.push(std::move(out_pkt));
                if (!local_spill.empty()) {
                    const std::scoped_lock lock(spill_mu);
                    spilled.insert(spilled.end(), local_spill.begin(), local_spill.end());
                }
                total_marked.fetch_add(local_marked, std::memory_order_relaxed);
            });

        if (!spilled.empty())
            work.insert(work.end(), spilled.begin(), spilled.end());
        out_marked_count += total_marked.load(std::memory_order_relaxed);
        return packets_done;
    }

} // namespace

void Evaluator::IncGcDeleter::operator()(IncGcState* state) const noexcept {
    delete state;
}

// Issue #6135: built-in RootSource implementations registered into
// Evaluator::root_providers_ on construction and unregistered on teardown.
// Zero virtual dispatch, zero std::function — all dispatched via compile-time
// template thunks constrained by concept gc_roots::RootSource<T>.
struct Evaluator::BuiltinRootProviders {
    struct EnvAndModulesSource {
        const Evaluator* ev;
        void enumerate_roots(gc_roots::RootVisitor& visitor) const {
            if (ev->inc_gc_ && ev->inc_gc_->n_frames > 0)
                visitor.visit_frame(static_cast<std::uint32_t>(0));
            const EnvId top_parent = ev->top_.parent_id();
            if (top_parent != NULL_ENV_ID)
                visitor.visit_frame(static_cast<std::uint32_t>(top_parent));
            visitor.visit_env(&ev->top_env());
            if (ev->require_inject_env_ != nullptr)
                visitor.visit_env(ev->require_inject_env_);
            for (const Env* m : ev->modules_) {
                if (m != nullptr)
                    visitor.visit_env(m);
            }
        }
    };

    struct FiberResultSource {
        void enumerate_roots(gc_roots::RootVisitor& visitor) const {
            std::vector<std::int64_t> values;
            if (fiber_result_roots::collect(values) > 0)
                visitor.visit_span(values);
        }
    };

    struct FiberOverlaySource {
        void enumerate_roots(gc_roots::RootVisitor& visitor) const {
            std::vector<std::int64_t> values;
            if (fiber_overlay_roots::collect(values) > 0)
                visitor.visit_span(values);
        }
    };

    struct MetricsInternSource {
        void enumerate_roots(gc_roots::RootVisitor& visitor) const {
            std::vector<std::int64_t> values;
            if (metrics_intern_roots::collect(values) > 0)
                visitor.visit_span(values);
        }
    };

    struct CodecInflightSource {
        void enumerate_roots(gc_roots::RootVisitor& visitor) const {
            codec_inflight_roots::RegistryLock codec_registry;
            std::vector<std::int64_t> values;
            if (codec_inflight_roots::collect(values) > 0)
                visitor.visit_span(values);
        }
    };

    struct EvaluatorInternsSource {
        Evaluator* ev;
        void enumerate_roots(gc_roots::RootVisitor& visitor) const {
            std::scoped_lock lock(ev->alloc_storage_lock_);
            const bool initial = visitor.is_initial_snapshot();
            if (initial) {
                if (ev->inc_gc_)
                    ev->inc_gc_->idle_short_str_cache_n = ev->short_str_cache_.size();
                if (!ev->error_values_.empty())
                    visitor.visit_value(ev->error_values_[0]);
                for (const auto& entry : ev->short_str_cache_)
                    visitor.visit_value(entry.second);
                ev->for_each_string_intern_live(
                    [&](const EvalValue& val) { visitor.visit_value(val); });
                ev->for_each_keyword_intern_live(
                    [&](const EvalValue& val) { visitor.visit_value(val); });
                ev->for_each_float_intern_live(
                    [&](const EvalValue& val) { visitor.visit_value(val); });
            } else if (!ev->inc_gc_ ||
                       ev->short_str_cache_.size() != ev->inc_gc_->idle_short_str_cache_n) {
                for (const auto& entry : ev->short_str_cache_)
                    visitor.visit_value(entry.second);
            }
            if (ev->last_eval_current_result_)
                visitor.visit_value(*ev->last_eval_current_result_);
        }
    };

    struct SwitchDefineSnapsSource {
        Evaluator* ev;
        void enumerate_roots(gc_roots::RootVisitor& visitor) const {
            const bool initial = visitor.is_initial_snapshot();
            if (initial) {
                if (ev->inc_gc_)
                    ev->inc_gc_->idle_switch_snaps_n = ev->switch_define_snaps_.size();
                for (const auto& snap : ev->switch_define_snaps_) {
                    for (const auto& entry : snap.entries)
                        visitor.visit_value(entry.value);
                }
            } else if (!ev->inc_gc_ ||
                       ev->switch_define_snaps_.size() != ev->inc_gc_->idle_switch_snaps_n) {
                for (const auto& snap : ev->switch_define_snaps_) {
                    for (const auto& entry : snap.entries)
                        visitor.visit_value(entry.value);
                }
            }
        }
    };

    struct ScopedRaiiHandlesSource {
        void enumerate_roots(gc_roots::RootVisitor& visitor) const {
            gc_roots::GlobalRootSlotRegistry::instance().enumerate_roots(visitor);
        }
    };

    static_assert(gc_roots::RootSource<EnvAndModulesSource>);
    static_assert(gc_roots::RootSource<FiberResultSource>);
    static_assert(gc_roots::RootSource<FiberOverlaySource>);
    static_assert(gc_roots::RootSource<MetricsInternSource>);
    static_assert(gc_roots::RootSource<CodecInflightSource>);
    static_assert(gc_roots::RootSource<EvaluatorInternsSource>);
    static_assert(gc_roots::RootSource<SwitchDefineSnapsSource>);
    static_assert(gc_roots::RootSource<ScopedRaiiHandlesSource>);

    EnvAndModulesSource env_and_modules;
    FiberResultSource fiber_results{};
    FiberOverlaySource fiber_overlays{};
    MetricsInternSource metrics_intern{};
    CodecInflightSource codec_inflight{};
    EvaluatorInternsSource evaluator_interns;
    SwitchDefineSnapsSource switch_define_snaps;
    ScopedRaiiHandlesSource scoped_raii_handles{};

    explicit BuiltinRootProviders(Evaluator* ev)
        : env_and_modules{ev}
        , evaluator_interns{ev}
        , switch_define_snaps{ev} {}
};

void Evaluator::init_gc_root_providers() {
    if (builtin_root_providers_)
        return;
    builtin_root_providers_ = std::make_shared<BuiltinRootProviders>(this);
    auto& p = *builtin_root_providers_;
    root_providers_.register_provider(p.env_and_modules, "env_and_modules");
    root_providers_.register_provider(p.fiber_results, "fiber_results");
    root_providers_.register_provider(p.fiber_overlays, "fiber_overlays");
    root_providers_.register_provider(p.metrics_intern, "metrics_intern");
    root_providers_.register_provider(p.codec_inflight, "codec_inflight");
    root_providers_.register_provider(p.evaluator_interns, "evaluator_interns");
    root_providers_.register_provider(p.switch_define_snaps, "switch_define_snaps");
    root_providers_.register_provider(p.scoped_raii_handles, "scoped_raii_handles");
}

void Evaluator::teardown_gc_root_providers() noexcept {
    if (!builtin_root_providers_)
        return;
    auto& p = *builtin_root_providers_;
    root_providers_.unregister_provider(&p.scoped_raii_handles);
    root_providers_.unregister_provider(&p.switch_define_snaps);
    root_providers_.unregister_provider(&p.evaluator_interns);
    root_providers_.unregister_provider(&p.codec_inflight);
    root_providers_.unregister_provider(&p.metrics_intern);
    root_providers_.unregister_provider(&p.fiber_overlays);
    root_providers_.unregister_provider(&p.fiber_results);
    root_providers_.unregister_provider(&p.env_and_modules);
    builtin_root_providers_.reset();
}

void Evaluator::gc_satb_record_slow(types::EvalValue old_val) noexcept {
    if (!inc_gc_marking_.load(std::memory_order_acquire))
        return;
    IncGcState* st = inc_gc_.get();
    if (st == nullptr)
        return;
    try {
        std::scoped_lock lock(st->satb_mtx);
        if (inc_gc_marking_.load(std::memory_order_relaxed)) {
            if (st->satb_buf.size() >= gc_satb_max_entries_5740()) {
                st->satb_overflowed.store(true, std::memory_order_release);
                return;
            }
            st->satb_buf.push_back(old_val);
            inc_gc_satb_writes_total_.fetch_add(1, std::memory_order_relaxed);
        }
    } catch (...) {
        // [SILENCE-PRIM-#5715] noexcept SATB barrier: an allocation failure
        // in the recording buffer triggers SATB overflow fallback so the
        // remark phase re-scans roots conservatively rather than aborting.
        st->satb_overflowed.store(true, std::memory_order_release);
    }
}

void Evaluator::inc_gc_satb_push(types::EvalValue value) noexcept {
    if (types::is_bool(value) || types::is_void(value) || types::is_unspecified(value) ||
        types::is_primitive(value) || types::is_symbol(value))
        return;
    if (types::is_int(value) && types::as_int(value) < (std::int64_t{1} << 40))
        return;
    IncGcState* st = inc_gc_.get();
    if (st == nullptr || st->phase == IncGcState::Phase::Idle)
        return;
    // Issue #6140: a reference stored after remark, while the cycle is
    // sweeping, has no later mark pass in this cycle. Pin a JIT string by
    // advancing its mint serial past this cycle's snapshot; no cycle grace.
    if (st->phase == IncGcState::Phase::Sweeping) {
        if (types::is_string(value))
            aura_jit_string_pool_touch(value.val);
        return;
    }
    try {
        std::scoped_lock lock(st->satb_mtx);
        if (st->phase == IncGcState::Phase::Marking &&
            st->satb_buf.size() >= gc_satb_max_entries_5740()) {
            st->satb_overflowed.store(true, std::memory_order_release);
            return;
        }
        st->satb_buf.push_back(value);
        inc_gc_satb_writes_total_.fetch_add(1, std::memory_order_relaxed);
    } catch (...) {
        // [SILENCE-PRIM-#5784] same contract as gc_satb_record_slow: a failed
        // push must not abort the mutator. The next sweep slice also
        // re-reads active frames, so a dropped leaf still has that root.
        if (st->phase == IncGcState::Phase::Marking)
            st->satb_overflowed.store(true, std::memory_order_release);
    }
}

void Evaluator::inc_gc_note_pair_reuse(std::size_t index) noexcept {
    inc_gc_note_pair_reuse_n(std::span<const std::size_t>(&index, 1));
}

void Evaluator::inc_gc_note_pair_reuse_n(std::span<const std::size_t> ids) noexcept {
    IncGcState* st = inc_gc_.get();
    if (ids.empty() || st == nullptr || st->phase == IncGcState::Phase::Idle)
        return;
    const bool sticky = sticky_eval_enabled();
    const Mark mark_val =
        (st->minor_cycle && st->phase != IncGcState::Phase::Sweeping) ? Mark::Young : Mark::Old;
    auto& pair_marks = st->marks.marks<HeapKind::Pair>();
    std::size_t promoted_during_sweep = 0;
    for (const auto index : ids) {
        if (sticky && index < st->sticky_reused_pairs.size())
            st->sticky_reused_pairs[index] = 1;
        if (index < pair_marks.size() && pair_marks.is_dead(index)) {
            pair_marks.mark_barrier_live(index, mark_val);
            pairs_.set_slot_mark(index, mark_val);
            if (sticky) {
                if (is_old(mark_val))
                    (void)sticky_pair_cards_.mark_dirty(index);
                else if (is_young(mark_val))
                    (void)sticky_pair_young_blocks_.mark_dirty(index);
            }
            if (st->minor_cycle && st->phase == IncGcState::Phase::Sweeping)
                ++promoted_during_sweep;
        }
    }
    // inc_gc_satb_push's filter, then one lock for the whole batch
    auto keep = [](types::EvalValue value) {
        if (types::is_bool(value) || types::is_void(value) || types::is_unspecified(value) ||
            types::is_primitive(value) || types::is_symbol(value))
            return false;
        return !(types::is_int(value) && types::as_int(value) < (std::int64_t{1} << 40));
    };
    try {
        std::scoped_lock lock(st->satb_mtx);
        if (promoted_during_sweep != 0) {
            st->sticky_new_live_pairs += promoted_during_sweep;
            st->sticky_old_pairs += promoted_during_sweep;
        }
        const std::size_t satb_cap = gc_satb_max_entries_5740();
        const bool marking = st->phase == IncGcState::Phase::Marking;
        std::uint64_t n = 0;
        for (const auto index : ids) {
            if (index >= pairs_.size())
                continue;
            for (const auto v : {pairs_.load_car(PairSlotId::from_size(index)),
                                 pairs_.load_cdr(PairSlotId::from_size(index))}) {
                if (keep(v)) {
                    if (marking && st->satb_buf.size() >= satb_cap) {
                        st->satb_overflowed.store(true, std::memory_order_release);
                        break;
                    }
                    st->satb_buf.push_back(v);
                    ++n;
                }
            }
            if (marking && st->satb_overflowed.load(std::memory_order_relaxed))
                break;
        }
        inc_gc_satb_writes_total_.fetch_add(n, std::memory_order_relaxed);
    } catch (...) {
        // [SILENCE-PRIM-#5784] same contract as inc_gc_satb_push.
        if (st->phase == IncGcState::Phase::Marking)
            st->satb_overflowed.store(true, std::memory_order_release);
    }
}

void Evaluator::inc_gc_note_string_mint(std::size_t index) noexcept {
    IncGcState* st = inc_gc_.get();
    if (st == nullptr || st->phase == IncGcState::Phase::Idle)
        return;
    if (index < st->marks.marks<HeapKind::String>().size())
        st->marks.marks<HeapKind::String>().mark_barrier_live(index, Mark::Old);
}

void Evaluator::inc_gc_note_vec_reuse(std::size_t index) noexcept {
    IncGcState* st = inc_gc_.get();
    if (st == nullptr || st->phase == IncGcState::Phase::Idle)
        return;
    if (index < st->marks.marks<HeapKind::Vector>().size())
        st->marks.marks<HeapKind::Vector>().mark_barrier_live(index, Mark::Old);
    if (index < vector_heap_.size()) {
        for (const auto& element : vector_slot(VectorSlotId::from_size(index)))
            inc_gc_satb_push(element);
    }
}

void Evaluator::inc_gc_note_cell_reuse(std::size_t index) noexcept {
    IncGcState* st = inc_gc_.get();
    if (st == nullptr || st->phase == IncGcState::Phase::Idle)
        return;
    // Once SweepStage::Cells has already passed index, the slot cannot be
    // swept again in this cycle; stamping seen_ev_cell[index] = 1 here would
    // falsely promote a brand-new young cell to sticky-old for all subsequent
    // minor cycles until the next full GC.
    const bool cell_sweep_passed =
        st->phase == IncGcState::Phase::Sweeping &&
        (st->sweep_stage != SweepStage::Cells || index < st->sweep_cursor);
    if (!cell_sweep_passed) {
        if (index < st->marks.marks<HeapKind::Cell>().size())
            st->marks.marks<HeapKind::Cell>().mark_barrier_live(index, Mark::Old);
        cells_.set_slot_mark(index, Mark::Old);
    }
    if (index < cells_.size() && !cells_.slot_on_freelist(index))
        inc_gc_satb_push(cells_.load_slot(CellSlotId::from_size(index)));
}

void Evaluator::inc_gc_note_frame_reuse(EnvId index) noexcept {
    IncGcState* st = inc_gc_.get();
    if (st == nullptr || st->phase == IncGcState::Phase::Idle)
        return;
    if (index != NULL_ENV_ID && static_cast<std::size_t>(index) < st->live_frame.size()) {
        st->live_frame[index] = 1;
        // Bindings are filled after this note (the slot is cleared first).
        // A frame already scanned this cycle would keep the pre-clear
        // values and the new string would be swept.
        st->frame_scanned[index] = 0;
    }
}

bool Evaluator::inc_gc_needs_roots() const noexcept {
    const IncGcState* st = inc_gc_.get();
    if (st == nullptr)
        return true;
    return st->phase == IncGcState::Phase::Idle || st->phase == IncGcState::Phase::RootScan ||
           (st->phase == IncGcState::Phase::Remark && !st->remark_roots_done);
}

bool Evaluator::inc_gc_in_root_scan() const noexcept {
    const IncGcState* st = inc_gc_.get();
    return st != nullptr && st->phase == IncGcState::Phase::RootScan;
}

bool Evaluator::inc_gc_should_skip_clean_roots_for_minor() const noexcept {
    const IncGcState* st = inc_gc_.get();
    if (st == nullptr || !sticky_eval_enabled() || gc_verify_enabled() || aura_gc_pending_reclaim())
        return false;
    if (st->phase == IncGcState::Phase::RootScan)
        return st->minor_cycle;
    if (st->phase != IncGcState::Phase::Idle || !st->sticky_valid)
        return false;
    constexpr std::uint32_t kStickyMaxMinorStreak = 8;
    constexpr std::uint32_t kStickyClosureFullThreshold = 2048;
    if (st->sticky_minor_streak >= kStickyMaxMinorStreak ||
        tw_closure_allocs_.load(std::memory_order_relaxed) >= kStickyClosureFullThreshold)
        return false;
    if (sticky_pair_cards_.overflowed() || sticky_vec_cards_.overflowed() ||
        sticky_cell_cards_.overflowed() || sticky_hash_cards_.overflowed())
        return false;
    if (pairs_.size() >= 65536) {
        const std::size_t total_pair_cards = std::max<std::size_t>(1, pairs_.size() >> 6);
        if (sticky_pair_cards_.count_dirty_cards() * 4 > total_pair_cards)
            return false;
    }
    return true;
}

void Evaluator::inc_gc_abort() noexcept {
    inc_gc_marking_.store(false, std::memory_order_release);
    inc_gc_starting_.store(false, std::memory_order_release);
    inc_gc_active_.store(false, std::memory_order_release);
    inc_sweep_deferred_.store(false, std::memory_order_release);
    inc_pending_slice_streak_.store(0, std::memory_order_relaxed);
    inc_pending_bytes_origin_.store(0, std::memory_order_relaxed);
    aura_gc_set_scheduler_work_pending(false);
    sticky_pair_cards_.clear_all();
    sticky_vec_cards_.clear_all();
    sticky_cell_cards_.clear_all();
    sticky_hash_cards_.clear_all();
    sticky_pair_young_blocks_.clear_all();
    IncGcState* st = inc_gc_.get();
    if (st == nullptr)
        return;
    st->set_satb_active(false);
    st->set_card_active(false);
    st->sticky_valid = false;
    st->minor_cycle = false;
    st->sticky_minor_streak = 0;
    inc_gc_move_phase(st->phase, IncGcPhase::Idle);
    st->work.clear();
    st->pending_closures.clear();
    {
        std::scoped_lock lock(st->satb_mtx);
        st->satb_buf.clear();
        st->satb_overflowed.store(false, std::memory_order_release);
    }
}

bool Evaluator::reclaim_tw_incremental_step(
    std::span<const Env* const> stack_envs, std::span<const types::EvalValue> held,
    std::uint64_t slice_start_us, std::int64_t slice_wall_start_ms, std::uint64_t slice_budget_us,
    bool have_roots, bool more_root_chunks, bool remark_roots_complete, bool force_full_cycle,
    bool& out_cycle_done, std::uint64_t& out_cycle_gc_us, TwSweepDeferred* deferred) {
    // Pair TLAB reservations can run ahead of the heap snapshot between GC
    // slices; keep enough mark-bitmap headroom that a fresh pair always gets
    // its seen bit at mint time instead of accumulating an unmarked prefix
    // that the sweep shade would have to walk in one STW window.
    // kIncrementalPairSeenHeadroom is defined in gc_heap_registry.hh (Issue #6134).
    out_cycle_done = false;
    out_cycle_gc_us = 0;
    if (in_startup_phase()) {
        constexpr std::uint64_t kStartupAllocDeferCap = 1ull << 16;
        constexpr std::uint64_t kStartupByteDeferCap = 8ull << 20;
        if (file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) <
                kStartupAllocDeferCap &&
            tw_closure_allocs_.load(std::memory_order_relaxed) < kStartupAllocDeferCap &&
            file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) < kStartupByteDeferCap)
            return false;
        end_startup_phase();
    }

    if (aura::gc_hooks::should_defer_destructive_gc())
        (void)aura::gc_hooks::reconcile_stale_gc_defer_bits();
    if (file_reclaim_active_ || aura::gc_hooks::should_defer_destructive_gc() ||
        has_panic_checkpoint() ||
        aura::core::envframe_lifetime::should_block_compact_for_guards()) {
        if (has_panic_checkpoint())
            inc_gc_abort();
        note_deferred_reclaim_window();
        if (!inc_gc_active_.load(std::memory_order_relaxed)) {
            tw_closure_allocs_.store(0, std::memory_order_relaxed);
            reset_file_heap_allocs_since_reclaim();
            tw_closure_allocs_trigger_ = kReclaimTriggerFloor;
            file_heap_allocs_trigger_ = kReclaimTriggerFloor;
            tw_cooldown_alloc_cap_.store(0, std::memory_order_relaxed);
            tw_cooldown_bytes_cap_.store(0, std::memory_order_relaxed);
        }
        return false;
    }

    struct Active {
        bool& flag;
        explicit Active(bool& f)
            : flag(f) {
            flag = true;
        }
        Active(const Active&) = delete;
        Active& operator=(const Active&) = delete;
        Active(Active&&) = delete;
        Active& operator=(Active&&) = delete;
        ~Active() { flag = false; }
    } active(file_reclaim_active_);

    if (!aura_host_gc_begin())
        return false;
    struct HostGcEnd {
        ~HostGcEnd() { aura_host_gc_end(); }
    } host_gc_end;
    (void)host_gc_end;

    if (!inc_gc_)
        inc_gc_.reset(new IncGcState());
    IncGcState& st = *inc_gc_;
    // Issue #6139: every slice advances progress; a completion closes the
    // active window. poll() from waiters reports if progress stops for too long.
    if (inc_gc_active_.load(std::memory_order_acquire))
        gc_watchdog::note_progress();
    else
        gc_watchdog::note_cycle_start(st.cycle_id + 1);
    struct GcWatchdogDoneGuard {
        bool& done;
        ~GcWatchdogDoneGuard() {
            if (done)
                gc_watchdog::note_cycle_end();
        }
    } watchdog_done_guard{out_cycle_done};
    const std::uint64_t slice_cpu_start_us = gc_thread_cpu_us();
    std::uint64_t deadline_us = slice_start_us + slice_budget_us;

    auto push_env_to = [](const Env& e, std::vector<EvalValue>& dst) {
        auto bind_guard = e.lock_bindings_shared();
        const auto named = e.bindings();
        const auto sym = e.bindings_symid();
        if (named.size() == sym.size()) {
            for (const auto& b : sym)
                dst.push_back(b.second);
        } else {
            for (const auto& b : named)
                dst.push_back(b.second);
            for (const auto& b : sym)
                dst.push_back(b.second);
        }
    };

    auto absorb_frames = [&](std::vector<EnvId>& ids) {
        if (ids.empty())
            return;
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
            rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
        // Issue #5784: a frame minted after the cycle snapshot is past
        // st.n_frames. Sweep still keeps that range (newborn). Scanning it
        // here is what marks an old string stored only in the new frame;
        // skipping it freed the slot while the frame still named it.
        if (st.live_frame.size() < env_frames_.size()) {
            const std::size_t grown = env_frames_.size();
            st.live_frame.resize(grown, 0);
            st.frame_scanned.resize(grown, 0);
        }
        std::vector<EnvId> queue;
        queue.swap(ids);
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            const EnvId id = queue[qi];
            if (id == NULL_ENV_ID || static_cast<std::size_t>(id) >= st.live_frame.size())
                continue;
            if (st.frame_scanned[id])
                continue;
            st.frame_scanned[id] = 1;
            st.live_frame[id] = 1;
            const EnvFrame& fr = env_frames_[id];
            if (fr.bindings_.size() == fr.bindings_symid_.size()) {
                for (const auto& b : fr.bindings_symid_)
                    st.work.push_back(b.second);
            } else {
                for (const auto& b : fr.bindings_)
                    st.work.push_back(b.second);
                for (const auto& b : fr.bindings_symid_)
                    st.work.push_back(b.second);
            }
            const EnvId parent = fr.parent_id;
            if (parent != NULL_ENV_ID && static_cast<std::size_t>(parent) < st.live_frame.size() &&
                !st.frame_scanned[parent])
                queue.push_back(parent);
        }
    };

    // Issue #6135: collect_roots_into iterates the Evaluator's RootProviderRegistry
    // instead of a hand-maintained per-source checklist.
    auto snapshot_heap_bounds_for_cycle = [&]() {
        st.n_strings = string_heap_.size();
        st.string_mint_limit = string_heap_.mint_serial_limit();
        if (!st.minor_cycle || st.minor_sweep_strings)
            string_heap_.free_slot_snapshot_into(st.free_at_mark);
        st.n_floats = static_cast<std::size_t>(aura_float_pool_high_water());
        if (!st.minor_cycle || st.minor_sweep_floats)
            aura_float_pool_free_snapshot(st.float_free_at_mark);
        st.float_mint_limit = aura_float_pool_mint_limit();
        st.n_jit_strings = static_cast<std::size_t>(aura_jit_pool_size());
        if (!st.minor_cycle) {
            aura_jit_string_pool_free_snapshot(st.jit_string_free_at_mark);
            st.jit_string_mint_limit = aura_jit_string_pool_mint_limit();
        }
        // Issue #5929: the drain runs inside the cycle-start window (asserted
        // below at the guard), so no TLAB fast path can refill between the
        // drain and the active switch.
        std::scoped_lock lock(alloc_storage_lock_);
        drain_all_pair_tlabs_locked();
        st.n_pairs = pairs_.size();
        st.pair_sweep_deferred = false;
        st.sticky_prev_pair_hi = sticky_pair_hi_.load(std::memory_order_relaxed);
        sticky_pair_hi_.store(st.n_pairs, std::memory_order_relaxed);
        st.sticky_new_live_pairs = 0;
        st.sticky_old_live_pairs = 0;
        st.sticky_marked_pairs_full = 0;
        if (sticky_eval_enabled() && !st.minor_cycle)
            st.sticky_reused_pairs.assign(st.n_pairs, 0);
        else
            st.sticky_reused_pairs.clear();
        st.n_vecs = vector_heap_.size();
        st.n_cells = cells_.size();
        // Issue #5924: pair the bound with the free flags so a cause minted
        // after the snapshot is treated as newborn.
        st.err_free_at_mark = primitive_error_free_snapshot(st.n_errs);
        if (!st.minor_cycle)
            pairs_.snapshot_freelist_to(st.pair_free_at_mark, st.n_pairs);
        if (!st.minor_cycle || st.minor_sweep_vecs)
            st.vec_free_at_mark.assign(vector_on_freelist_.begin(), vector_on_freelist_.end());
        if (!st.minor_cycle || st.minor_sweep_cells)
            cells_.snapshot_freelist_to(st.cell_free_at_mark, st.n_cells);
        if (!st.minor_cycle) {
            const auto gens = ffi_runtime_.opaque_generations();
            st.opaque_gen.assign(gens.begin(), gens.end());
            const auto frees = ffi_runtime_.opaque_free_flags();
            st.opaque_free_at_mark.assign(frees.begin(), frees.end());
            GcHeapTraits<HeapKind::Opaque>::reset(st.marks.marks<HeapKind::Opaque>(),
                                                  opaque_heap_.size());
        } else {
            GcHeapTraits<HeapKind::Opaque>::grow(st.marks.marks<HeapKind::Opaque>(),
                                                 opaque_heap_.size());
        }
    };

    auto collect_roots_into = [&](bool initial_snapshot, const PendingClosurePins& pending_pins) {
        std::vector<EnvId> pending;
        // Open-addressed power-of-2 pointer set reusing st.visited_env_table
        // (zero per-node malloc/free when scanning 10k+ parked fibers, #5739).
        EnvPtrSet visited(st.visited_env_table, (stack_envs.size() + modules_.size() + 32) * 2);

        struct VisitorCtx {
            IncGcState* st;
            std::vector<EnvId>* pending;
            EnvPtrSet* visited;
            void (*push_env)(const Env&, std::vector<EvalValue>&);
        } vctx{&st, &pending, &visited, +push_env_to};

        auto on_value = [](void* raw_ctx, std::int64_t raw) {
            static_cast<VisitorCtx*>(raw_ctx)->st->work.push_back(EvalValue(raw));
        };
        auto on_frame = [](void* raw_ctx, std::uint32_t frame_id) {
            const auto id = static_cast<EnvId>(frame_id);
            if (id != NULL_ENV_ID)
                static_cast<VisitorCtx*>(raw_ctx)->pending->push_back(id);
        };
        auto on_env = [](void* raw_ctx, const void* raw_env) {
            auto* c = static_cast<VisitorCtx*>(raw_ctx);
            const Env* cur = static_cast<const Env*>(raw_env);
            int hops = 0;
            while (cur != nullptr && hops < 64) {
                if (!c->visited->insert(cur))
                    break;
                ++hops;
                c->push_env(*cur, c->st->work);
                if (const EnvId pid = cur->parent_id(); pid != NULL_ENV_ID)
                    c->pending->push_back(pid);
                if (const auto& snap = cur->cap_snapshot()) {
                    int sh = 0;
                    for (auto sp = snap; sp && sh < 32; sp = sp->parent, ++sh) {
                        if (sp->bindings_.size() == sp->bindings_symid_.size()) {
                            for (const auto& b : sp->bindings_symid_)
                                c->st->work.push_back(b.second);
                        } else {
                            for (const auto& b : sp->bindings_)
                                c->st->work.push_back(b.second);
                            for (const auto& b : sp->bindings_symid_)
                                c->st->work.push_back(b.second);
                        }
                        if (sp->source_frame != NULL_ENV_ID)
                            c->pending->push_back(sp->source_frame);
                        if (sp->parent_id != NULL_ENV_ID)
                            c->pending->push_back(sp->parent_id);
                    }
                }
                cur = cur->parent();
            }
        };

        struct CallFrameRootSource {
            std::span<const Env* const> call_envs;
            std::span<const EvalValue> call_held;
            void enumerate_roots(gc_roots::RootVisitor& visitor) const {
                for (const Env* root : call_envs)
                    visitor.visit_env(root);
                for (const auto& h : call_held)
                    visitor.visit_value(h);
            }
        };
        static_assert(gc_roots::RootSource<CallFrameRootSource>);

        const CallFrameRootSource call_source{stack_envs, held};
        const gc_roots::ScopedRootProvider call_reg(root_providers_, call_source, "call_frame");
        gc_roots::RootVisitor visitor(&vctx, on_value, on_frame, on_env, initial_snapshot);

        if (initial_snapshot) {
            // Issue #5294: hold the codec registry lock across root enumeration
            // and heap-bound sampling so a concurrent decode cannot mint between
            // the two.
            codec_inflight_roots::RegistryLock codec_registry;
            st.hash_mint_limit = hash_mint_serial_next_.load(std::memory_order_acquire);
            root_providers_.enumerate_all(visitor);
            snapshot_heap_bounds_for_cycle();
        } else {
            root_providers_.enumerate_all(visitor);
        }

        absorb_frames(pending);
        seed_pinned_closures_5535(closures_shards_, pending_pins, st.pending_closures);
    };

    auto drain_satb = [&]() {
        {
            std::scoped_lock lock(st.satb_mtx);
            if (!st.satb_buf.empty()) {
                st.work.insert(st.work.end(), st.satb_buf.begin(), st.satb_buf.end());
                st.satb_buf.clear();
            }
        }
        std::vector<std::int64_t> global_satb;
        aura_gc_satb_drain(global_satb);
        if (!global_satb.empty()) {
            st.work.reserve(st.work.size() + global_satb.size());
            for (const auto raw : global_satb)
                st.work.push_back(EvalValue(raw));
        }
    };

    // Issue #5784: objects minted after the snapshot are invisible to a
    // bitmap sized once at Idle (`id >= seen_*_n` returns without tracing).
    // Grow the bitmaps to the live heap so a reachable newborn is traced.
    // Sweep limits stay at st.n_* — a slot allocated during the sweep is
    // still kept, not judged by a zero bit. Refresh fast pointers after
    // any resize; a realloc dangles seen_*_ptr.
    auto grow_seen_to_heap = [&]() {
        const std::size_t cur_floats = static_cast<std::size_t>(aura_float_pool_high_water());
        const std::size_t cur_jit_strings = static_cast<std::size_t>(aura_jit_pool_size());
        const std::size_t cur_jit_pairs =
            static_cast<std::size_t>(aura_pair_jit_high_water() - aura_pair_jit_base());
        std::scoped_lock lock(alloc_storage_lock_);
        // Issue #6134: grow every registered non-hash heap via AllHeapKinds.
        st.marks.grow_all(
            GcHeapBoundsProvider{
                .n_pairs = pairs_.size(),
                .n_jit_pairs = cur_jit_pairs,
                .n_vecs = vector_heap_.size(),
                .n_cells = cells_.size(),
                .n_errs = error_values_.size(),
                .n_strings = string_heap_.size(),
                .n_floats = cur_floats,
                .n_jit_strings = cur_jit_strings,
                .n_hashes = 0,
                .n_opaque = opaque_heap_.size(),
            },
            /*include_hash=*/false);
    };

    // Issue #5744: scan dirty cards in the lock-free remembered set and push
    // outgoing heap pointers from OLD containers (seen_* == 1) onto st.work.
    // O(dirty cards) via 2-level summary bitmasks; zero cost when clean.
    auto scan_sticky_cards_into = [&]() {
        const std::uint64_t scan_t0 = aura::gc_trace::now_steady_us();
        std::uint64_t cards_scanned = 0;
        {
            std::scoped_lock lock(alloc_storage_lock_);
            const auto& seen_pair_m = st.marks.marks<HeapKind::Pair>();
            const std::size_t pair_limit = std::min(seen_pair_m.size(), pairs_.size());
            // Review R2: ranges come from the card table's own span so the
            // scan cannot drift from the dirty granularity.
            cards_scanned += sticky_pair_cards_.drain_dirty_ranges(
                [&](std::size_t beg, std::size_t end) {
                    for (std::size_t idx = beg; idx < end; ++idx) {
                        if (seen_pair_m.is_dead(idx))
                            continue;
                        const Pair pr = pairs_.load_slot(PairSlotId::from_size(idx));
                        if (!gc_raw_is_no_pointer_imm(pr.car.val))
                            st.work.push_back(pr.car);
                        if (!gc_raw_is_no_pointer_imm(pr.cdr.val))
                            st.work.push_back(pr.cdr);
                    }
                },
                pair_limit);
            const auto& seen_vec_m = st.marks.marks<HeapKind::Vector>();
            const std::size_t vec_limit = std::min(seen_vec_m.size(), vector_heap_.size());
            cards_scanned += sticky_vec_cards_.drain_dirty_ranges(
                [&](std::size_t beg, std::size_t end) {
                    for (std::size_t idx = beg; idx < end; ++idx) {
                        if (seen_vec_m.is_dead(idx))
                            continue;
                        if (idx < vector_layout_.size() &&
                            vector_layout_[idx] ==
                                static_cast<std::uint8_t>(GcObjLayout::NoPointers))
                            continue;
                        for (const auto& el : vector_slot(VectorSlotId::from_size(idx))) {
                            if (!gc_raw_is_no_pointer_imm(el.val))
                                st.work.push_back(el);
                        }
                    }
                },
                vec_limit);
            const auto& seen_cell_m = st.marks.marks<HeapKind::Cell>();
            const std::size_t cell_limit = std::min(seen_cell_m.size(), cells_.size());
            cards_scanned += sticky_cell_cards_.drain_dirty_ranges(
                [&](std::size_t beg, std::size_t end) {
                    for (std::size_t idx = beg; idx < end; ++idx) {
                        if (seen_cell_m.is_dead(idx))
                            continue;
                        const EvalValue cv = cells_.load_slot(CellSlotId::from_size(idx));
                        if (!gc_raw_is_no_pointer_imm(cv.val))
                            st.work.push_back(cv);
                    }
                },
                cell_limit);
        }
        std::vector<std::size_t> jit_dirty_hashes;
        aura_gc_card_drain_hashes(jit_dirty_hashes);
        if (sticky_hash_cards_.has_dirty() || !jit_dirty_hashes.empty()) {
            std::scoped_lock hlock(hash_tables_mtx_);
            const auto& seen_hash_m = st.marks.marks<HeapKind::Hash>();
            const std::size_t hash_limit = std::min(seen_hash_m.size(), g_hash_tables.size());
            auto scan_one_hash = [&](std::size_t hidx) {
                if (hidx >= hash_limit || seen_hash_m.is_dead(hidx))
                    return;
                auto* ht = g_hash_tables[hidx];
                if (ht == nullptr)
                    return;
                const std::uint8_t hflags = g_hash_tables.get_layout_flags(hidx);
                if (hflags == kHashLayoutAllNoPtr)
                    return;
                const auto* meta = ht->metadata();
                const auto* keys = ht->keys();
                const auto* vals = ht->values();
                const std::uint64_t cap = ht->capacity;
                const bool scan_keys = (hflags & kHashLayoutKeysNoPtr) == 0;
                const bool scan_vals = (hflags & kHashLayoutValsNoPtr) == 0;
                for (std::uint64_t slot = 0; slot < cap; ++slot) {
                    if (!::aura::compiler::hash::hash_slot_is_live(meta[slot]))
                        continue;
                    if (scan_keys && !gc_raw_is_no_pointer_imm(keys[slot]))
                        st.work.push_back(EvalValue{keys[slot]});
                    if (scan_vals && !gc_raw_is_no_pointer_imm(vals[slot]))
                        st.work.push_back(EvalValue{vals[slot]});
                }
            };
            for (const std::size_t hidx : jit_dirty_hashes)
                (void)sticky_hash_cards_.mark_dirty(hidx);
            cards_scanned += sticky_hash_cards_.drain_dirty_ranges(
                [&](std::size_t beg, std::size_t end) {
                    for (std::size_t hidx = beg; hidx < end; ++hidx)
                        scan_one_hash(hidx);
                },
                hash_limit);
        }
        std::vector<std::int64_t> jit_dirty_vals;
        aura_gc_card_drain_vals(jit_dirty_vals);
        if (!jit_dirty_vals.empty()) {
            cards_scanned += jit_dirty_vals.size();
            for (const auto raw : jit_dirty_vals) {
                if (!gc_raw_is_no_pointer_imm(raw))
                    st.work.push_back(EvalValue{raw});
            }
        }
        if (cards_scanned > 0) {
            const std::uint64_t scan_end = aura::gc_trace::now_steady_us();
            gc_sticky_cards_scanned_.fetch_add(cards_scanned, std::memory_order_relaxed);
            gc_sticky_card_scan_us_.fetch_add(scan_end >= scan_t0 ? (scan_end - scan_t0) : 0,
                                              std::memory_order_relaxed);
        }
    };

    if (st.phase != IncGcState::Phase::Idle && st.cycle_id != 0)
        aura::gc_trace::set_current_cycle_context(st.cycle_id, st.minor_cycle);

    // ── Phase 1: Idle -> StartCycle (Root Snapshot STW) ────────────────────
    if (st.phase == IncGcState::Phase::Idle) {
        // Issue #5929: the drain of every PairTlab and the switch to the
        // slow allocation path are separated by the root scan. The whole
        // window is inside the STW, but mark it explicitly: the TLAB fast
        // path checks this flag, so a future edit that releases the STW here
        // cannot let a refill take a freelist slot without note-reuse.
        struct IncGcStartingGuard {
            explicit IncGcStartingGuard(std::atomic<bool>& flag) noexcept
                : flag_(flag) {
                flag_.store(true, std::memory_order_release);
            }
            ~IncGcStartingGuard() noexcept { flag_.store(false, std::memory_order_release); }
            IncGcStartingGuard(const IncGcStartingGuard&) = delete;
            IncGcStartingGuard& operator=(const IncGcStartingGuard&) = delete;
            IncGcStartingGuard(IncGcStartingGuard&&) = delete;
            IncGcStartingGuard& operator=(IncGcStartingGuard&&) = delete;

        private:
            std::atomic<bool>& flag_;
        };
        const IncGcStartingGuard starting_guard(inc_gc_starting_);
        contract_assert(inc_gc_starting_.load(std::memory_order_relaxed));
        const std::uint64_t roots_t0 = aura::gc_trace::now_steady_us();
        const std::int64_t roots_w0 = aura::gc_trace::now_wall_ms();

        // Issue #5744: decide Sticky Minor vs Full cycle.
        constexpr std::uint32_t kStickyMaxMinorStreak = 8;
        constexpr std::uint32_t kStickyClosureFullThreshold = 2048;
        bool run_minor = false;
        if (sticky_eval_enabled() && st.sticky_valid && !gc_verify_enabled() && !force_full_cycle &&
            st.sticky_minor_streak < kStickyMaxMinorStreak &&
            tw_closure_allocs_.load(std::memory_order_relaxed) < kStickyClosureFullThreshold) {
            const bool card_overflow =
                sticky_pair_cards_.overflowed() || sticky_vec_cards_.overflowed() ||
                sticky_cell_cards_.overflowed() || sticky_hash_cards_.overflowed();
            bool dirty_saturated = false;
            if (!card_overflow && pairs_.size() >= 65536) {
                const std::size_t total_pair_cards = std::max<std::size_t>(1, pairs_.size() >> 6);
                if (sticky_pair_cards_.count_dirty_cards() * 4 > total_pair_cards)
                    dirty_saturated = true;
            }
            if (card_overflow || dirty_saturated) {
                gc_sticky_full_promotions_dirty_.fetch_add(1, std::memory_order_relaxed);
            } else {
                run_minor = true;
            }
        }
        st.minor_cycle = run_minor;
        st.cycle_id = aura::gc_trace::next_cycle_id();
        st.cycle_slices = 0;
        aura::gc_trace::set_current_cycle_context(st.cycle_id, st.minor_cycle);

        // Atomically consume young-allocation flags for this cycle so any
        // allocation during the cycle is guaranteed to be seen by the next one.
        const std::uint64_t young_str_a =
            sticky_young_string_allocs_.exchange(0, std::memory_order_acq_rel);
        const std::uint64_t young_vec_a =
            sticky_young_vec_allocs_.exchange(0, std::memory_order_acq_rel);
        const std::uint64_t young_cell_a =
            sticky_young_cell_allocs_.exchange(0, std::memory_order_acq_rel);
        const std::uint64_t young_hash_a =
            sticky_young_hash_allocs_.exchange(0, std::memory_order_acq_rel);
        const std::uint64_t cur_hash_serial =
            hash_mint_serial_next_.load(std::memory_order_acquire);
        const std::uint64_t cur_float_serial = aura_float_pool_mint_limit();
        if (st.minor_cycle) {
            st.minor_sweep_strings =
                young_str_a != 0 || string_heap_.size() > st.sticky_prev_n_strings;
            st.minor_sweep_vecs = young_vec_a != 0 || vector_heap_.size() > st.n_vecs;
            st.minor_sweep_cells = young_cell_a != 0 || cells_.size() > st.n_cells;
            st.minor_sweep_hashes =
                young_hash_a != 0 || cur_hash_serial != st.sticky_prev_hash_mint_limit;
            st.minor_sweep_floats = cur_float_serial != st.sticky_prev_float_mint_limit;
        } else {
            st.minor_sweep_strings = true;
            st.minor_sweep_vecs = true;
            st.minor_sweep_cells = true;
            st.minor_sweep_hashes = true;
            st.minor_sweep_floats = true;
        }

        st.closure_hi_at_mark = aura_gc_sweep_published_closure_hi() != 0
                                    ? aura_gc_sweep_published_closure_hi()
                                    : closure_id_watermark();
        st.mints_at_mark = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
        st.cells_swept_this_cycle = false;
        st.allocs_at_cells_swept = 0;
        st.bytes_at_cells_swept = 0;
        st.cycle_gc_us = 0;
        st.marked_count = 0;

        if (!st.minor_cycle) {
            st.live_channel_ids.clear();
            st.channels_at_mark.clear();
            {
                std::scoped_lock lk(channels_mtx_);
                st.channels_at_mark.reserve(channels_.size());
                for (const auto& c : channels_)
                    st.channels_at_mark.push_back(c.get());
            }
        }
        {
            std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
            for (std::size_t i = 0; i < kEnvFramesShardCount; ++i)
                rlock[i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[i].mu);
            std::shared_lock<std::shared_mutex> flk(env_frames_mtx_);
            st.n_frames = env_frames_.size();
            if (!st.minor_cycle)
                st.env_frame_free_at_mark.assign(env_frame_on_freelist_.begin(),
                                                 env_frame_on_freelist_.end());
        }
        if (!st.minor_cycle) {
            st.live_frame.assign(st.n_frames, 0);
            st.frame_scanned.assign(st.n_frames, 0);
            st.seen_ir.clear();
            st.live_tw.clear();
            st.expanded.clear();
        } else {
            if (st.live_frame.size() < st.n_frames)
                st.live_frame.resize(st.n_frames, 0);
            if (st.frame_scanned.size() < st.n_frames)
                st.frame_scanned.resize(st.n_frames, 0);
        }
        st.work.clear();
        st.pending_closures.clear();
        {
            std::scoped_lock lock(st.satb_mtx);
            st.satb_buf.clear();
            st.satb_overflowed.store(false, std::memory_order_release);
        }
        {
            std::vector<std::int64_t> stale_satb;
            aura_gc_satb_drain(stale_satb);
        }

        const PendingClosurePins pending_pins(*this);
        collect_roots_into(/*initial_snapshot=*/true, pending_pins);

        const std::size_t jit_pair_n =
            static_cast<std::size_t>(aura_pair_jit_high_water() - aura_pair_jit_base());
        const GcHeapBoundsProvider snap_bounds{
            .n_pairs = st.n_pairs,
            .n_jit_pairs = jit_pair_n,
            .n_vecs = st.n_vecs,
            .n_cells = st.n_cells,
            .n_errs = st.n_errs,
            .n_strings = st.n_strings,
            .n_floats = st.n_floats,
            .n_jit_strings = st.n_jit_strings,
            .n_hashes = 0,
            .n_opaque = st.marks.marks<HeapKind::Opaque>().size(),
        };
        if (!st.minor_cycle) {
            // Full cycle: zero all registered mark arrays reusing capacities.
            st.marks.reset_all(snap_bounds, /*include_hash=*/false);
            {
                std::scoped_lock hash_lock(hash_tables_mtx_);
                st.hash_at_mark.assign(g_hash_tables.begin(), g_hash_tables.end());
                st.n_hashes = st.hash_at_mark.size();
                GcHeapTraits<HeapKind::Hash>::reset(st.marks.marks<HeapKind::Hash>(), st.n_hashes);
            }
            // Full cycle traces the entire heap; clear any stale sticky cards,
            // then arm kAuraGcBarrierCard if sticky mode is enabled so any
            // old->new write during full sweep is visible to the next minor cycle.
            sticky_pair_cards_.clear_all();
            sticky_vec_cards_.clear_all();
            sticky_cell_cards_.clear_all();
            sticky_hash_cards_.clear_all();
            sticky_pair_young_blocks_.clear_all();
            {
                std::vector<std::size_t> drop_h;
                std::vector<std::int64_t> drop_v;
                aura_gc_card_drain_hashes(drop_h);
                aura_gc_card_drain_vals(drop_v);
            }
            if (sticky_eval_enabled())
                st.set_card_active(true);
        } else {
            // Sticky Minor cycle: KEEP all existing Mark::Old marks intact;
            // only extend mark arrays for newly grown slots (filled with Mark::Dead).
            st.marks.grow_all(snap_bounds, /*include_hash=*/false);
            {
                std::scoped_lock hash_lock(hash_tables_mtx_);
                if (st.minor_sweep_hashes) {
                    st.hash_at_mark.assign(g_hash_tables.begin(), g_hash_tables.end());
                    st.n_hashes = st.hash_at_mark.size();
                } else {
                    st.n_hashes = g_hash_tables.size();
                }
                GcHeapTraits<HeapKind::Hash>::grow(st.marks.marks<HeapKind::Hash>(), st.n_hashes);
            }
            // Enqueue all old->new edges recorded in the remembered set.
            scan_sticky_cards_into();
        }

        FileModeReclaimView view;
        FileModeMarkContext init_ctx{st.work,
                                     st.marks.marks<HeapKind::Pair>(),
                                     st.marks.marks<HeapKind::JitPair>(),
                                     st.marks.marks<HeapKind::Vector>(),
                                     st.marks.marks<HeapKind::Hash>(),
                                     st.marks.marks<HeapKind::Cell>(),
                                     st.marks.marks<HeapKind::Error>(),
                                     st.seen_ir,
                                     st.live_tw,
                                     view,
                                     pairs_,
                                     vector_heap_,
                                     cells_,
                                     error_values_,
                                     st.marks.marks<HeapKind::Opaque>(),
                                     st.opaque_gen,
                                     st.marks.marks<HeapKind::String>(),
                                     st.marks.marks<HeapKind::Float>(),
                                     st.live_channel_ids};
        init_ctx.seen_jit_string = &st.marks.marks<HeapKind::JitString>();
        init_ctx.init_fast_ptrs(vector_layout_);
        init_ctx.mark_val = st.minor_cycle ? Mark::Young : Mark::Old;
        init_ctx.pending_closures = &st.pending_closures;
        scan_jit_and_raii_roots_6135(
            [](std::int64_t raw, void* ud) {
                file_reclaim_mark_jit_child(types::EvalValue{raw},
                                            *static_cast<FileModeMarkContext*>(ud));
            },
            &init_ctx);
        if (aura_pair_roots_overflowed() != 0) [[unlikely]] {
            const std::size_t n_cons = std::min(init_ctx.seen_pair.size(), init_ctx.pairs.size());
            for (std::size_t ci = 0; ci < n_cons; ++ci) {
                if (!init_ctx.pairs.slot_on_freelist(ci))
                    file_reclaim_mark_child(
                        types::EvalValue{static_cast<std::int64_t>((ci << 6) | 1u)}, init_ctx);
            }
        }
        aura_host_gc_for_each_snapshot(
            [](std::int64_t raw, void* ud) {
                file_reclaim_mark_child(types::EvalValue{raw},
                                        *static_cast<FileModeMarkContext*>(ud));
            },
            &init_ctx);

        inc_gc_move_phase(st.phase, more_root_chunks ? IncGcPhase::RootScan : IncGcPhase::Marking);
        st.set_satb_active(true);
        inc_gc_marking_.store(true, std::memory_order_release);
        inc_gc_active_.store(true, std::memory_order_release);
        tw_cell_pressure_due_.store(false, std::memory_order_relaxed);
        cell_tlab_epoch_.fetch_add(1, std::memory_order_release);

        const std::uint64_t roots_init_end_us = aura::gc_trace::now_steady_us();
        aura::gc_trace::record_stw_phase("roots", "tw_inc_gc", roots_t0, roots_init_end_us,
                                         roots_w0, aura::gc_trace::now_wall_ms());
        aura::gc_trace::record_roots_subphase(
            aura::gc_trace::RootsSubPhase::Init,
            roots_init_end_us >= roots_t0 ? (roots_init_end_us - roots_t0) : 0);
    } else if (st.phase == IncGcState::Phase::RootScan) {
        // ── Phase 1b: Incremental Fiber Root-Scan Chunk (#5739) ───────────
        const std::uint64_t roots_t0 = aura::gc_trace::now_steady_us();
        const std::int64_t roots_w0 = aura::gc_trace::now_wall_ms();
        auto& pending = st.pending_env_ids;
        pending.clear();
        auto note_frame = [&](EnvId id) {
            if (id != NULL_ENV_ID)
                pending.push_back(id);
        };
        EnvPtrSet visited(st.visited_env_table, (stack_envs.size() + 32) * 2);
        auto mark_visited_env = [&](const Env* p) -> bool {
            // Skip top_env() — already scanned in Phase 1 (Idle).
            if (p == &top_env() || p == require_inject_env_)
                return false;
            return visited.insert(p);
        };
        for (const Env* root : stack_envs) {
            const Env* cur = root;
            int hops = 0;
            while (cur && hops < 64) {
                if (!mark_visited_env(cur))
                    break;
                ++hops;
                push_env_to(*cur, st.work);
                note_frame(cur->parent_id());
                if (const auto& snap = cur->cap_snapshot()) {
                    int sh = 0;
                    for (auto sp = snap; sp && sh < 32; sp = sp->parent, ++sh) {
                        if (sp->bindings_.size() == sp->bindings_symid_.size()) {
                            for (const auto& b : sp->bindings_symid_)
                                st.work.push_back(b.second);
                        } else {
                            for (const auto& b : sp->bindings_)
                                st.work.push_back(b.second);
                            for (const auto& b : sp->bindings_symid_)
                                st.work.push_back(b.second);
                        }
                        note_frame(sp->source_frame);
                        note_frame(sp->parent_id);
                    }
                }
                cur = cur->parent();
            }
        }
        for (const auto& h : held)
            st.work.push_back(h);
        absorb_frames(pending);
        if (!more_root_chunks)
            inc_gc_move_phase(st.phase, IncGcPhase::Marking);
        const std::uint64_t roots_scan_end_us = aura::gc_trace::now_steady_us();
        aura::gc_trace::record_stw_phase("roots", "tw_inc_gc", roots_t0, roots_scan_end_us,
                                         roots_w0, aura::gc_trace::now_wall_ms());
        aura::gc_trace::record_roots_subphase(
            aura::gc_trace::RootsSubPhase::Scan,
            roots_scan_end_us >= roots_t0 ? (roots_scan_end_us - roots_t0) : 0);
    }

    // Issue #5923: a remark root scan can consume the whole slice budget.
    // Without a fresh deadline the remark body is skipped forever and the
    // same root scan repeats; grant the bounded remark one more budget.
    // Issue #6081: cap remark extension to max(2*slice, 16ms) instead of 100ms
    // so remark still finishes without livelock while bounding tail STW pause.
    if (st.phase == IncGcState::Phase::Remark && have_roots)
        deadline_us =
            aura::gc_trace::now_steady_us() + std::max<std::uint64_t>(slice_budget_us * 2, 16'000);
    // ── Phase 2: Incremental Mark Slice ────────────────────────────────────
    if (st.phase == IncGcState::Phase::Marking &&
        (!have_roots || aura::gc_trace::now_steady_us() < deadline_us)) {
        const std::uint64_t mark_t0 = aura::gc_trace::now_steady_us();
        const std::int64_t mark_w0 = aura::gc_trace::now_wall_ms();
        std::size_t slice_marked = 0;

        drain_satb();
        // Issue #5784: newborns minted since the snapshot are past the
        // bitmap. Grow before init_fast_ptrs so this slice traces them.
        grow_seen_to_heap();

        FileModeReclaimView view;
        FileModeMarkContext mark_ctx{st.work,
                                     st.marks.marks<HeapKind::Pair>(),
                                     st.marks.marks<HeapKind::JitPair>(),
                                     st.marks.marks<HeapKind::Vector>(),
                                     st.marks.marks<HeapKind::Hash>(),
                                     st.marks.marks<HeapKind::Cell>(),
                                     st.marks.marks<HeapKind::Error>(),
                                     st.seen_ir,
                                     st.live_tw,
                                     view,
                                     pairs_,
                                     vector_heap_,
                                     cells_,
                                     error_values_,
                                     st.marks.marks<HeapKind::Opaque>(),
                                     st.opaque_gen,
                                     st.marks.marks<HeapKind::String>(),
                                     st.marks.marks<HeapKind::Float>(),
                                     st.live_channel_ids};
        mark_ctx.seen_jit_string = &st.marks.marks<HeapKind::JitString>();
        mark_ctx.init_fast_ptrs(vector_layout_);
        mark_ctx.mark_val = st.minor_cycle ? Mark::Young : Mark::Old;
        if (gc_verify_enabled()) {
            mark_ctx.verify_counter = &gc_verify_shared_to_private_;
            mark_ctx.pair_owner = &pairs_;
            mark_ctx.vec_owner = &vector_arena_owner_;
            mark_ctx.cell_owner = &cells_;
            mark_ctx.string_owner = &string_arena_owner_;
        }
        mark_ctx.pending_closures = &st.pending_closures;

        const PendingClosurePins pending_pins(*this);
        // Issue #5740: SATB queue overflow fallback — degrade cleanly to STW
        // Remark which re-scans all roots so no dropped SATB edge is lost.
        if (st.satb_overflowed.exchange(false, std::memory_order_acq_rel)) {
            gc_satb_overflow_fallbacks_total_.fetch_add(1, std::memory_order_relaxed);
            inc_gc_move_phase(st.phase, IncGcPhase::Remark);
            st.remark_roots_done = false;
        }
        // Issue #5740: parallel WorkPacket pair-chain pre-mark on large full heaps.
        // Issue #5739 follow-up: it honours the slice deadline (the serial
        // loop below is already bounded); unmarked packets return through the
        // spill list and the slice ends.
        std::atomic<bool> pre_mark_budget_hit{false};
        if (st.phase == IncGcState::Phase::Marking && !st.minor_cycle &&
            gc_concurrent_mark_enabled_5740() && !gc_verify_enabled() && st.work.size() >= 4 &&
            pairs_.size() >= 65536) {
            std::size_t parallel_marked = 0;
            const auto pkts = parallel_mark_pair_packets_5740(
                st.work, pairs_, cells_, vector_heap_, st.marks.marks<HeapKind::Pair>(),
                st.marks.marks<HeapKind::Cell>(), st.marks.marks<HeapKind::Vector>(),
                st.marks.marks<HeapKind::String>(), st.marks.marks<HeapKind::Float>(),
                &st.marks.marks<HeapKind::JitString>(), mark_ctx.jit_base, parallel_marked,
                deadline_us, &pre_mark_budget_hit);
            if (pkts > 0) {
                gc_parallel_mark_packets_total_.fetch_add(pkts, std::memory_order_relaxed);
                slice_marked += parallel_marked;
                st.marked_count += parallel_marked;
            }
        }
        constexpr std::size_t kMarkCheckBatch = 1024;
        bool budget_exhausted = pre_mark_budget_hit.load(std::memory_order_relaxed);

        for (int guard = 0; st.phase == IncGcState::Phase::Marking && guard < 1000000; ++guard) {
            {
                std::scoped_lock hash_lock(hash_tables_mtx_);
                GcHeapTraits<HeapKind::Hash>::grow(st.marks.marks<HeapKind::Hash>(),
                                                   g_hash_tables.size());
                std::size_t batch = 0;
                while (!st.work.empty()) {
                    const EvalValue cur_v = st.work.back();
                    st.work.pop_back();
                    const std::uint64_t chain_before = mark_ctx.pair_chain_fast_marked;
                    file_reclaim_mark_value(cur_v, mark_ctx);
                    const std::size_t done_here =
                        1 +
                        static_cast<std::size_t>(mark_ctx.pair_chain_fast_marked - chain_before);
                    slice_marked += done_here;
                    st.marked_count += done_here;
                    batch += done_here;
                    if (batch >= kMarkCheckBatch) {
                        batch = 0;
                        if (aura::gc_trace::now_steady_us() >= deadline_us) {
                            budget_exhausted = true;
                            break;
                        }
                    }
                }
            }
            if (budget_exhausted)
                break;
            if (st.pending_closures.empty())
                break;
            // Issue #5739: expand at most 512 pending closures per batch so
            // 10k-fiber closure expansion respects the incremental slice deadline.
            std::vector<std::uint64_t> cl_chunk;
            constexpr std::size_t kClosureExpandBatch = 512;
            if (st.pending_closures.size() <= kClosureExpandBatch) {
                cl_chunk.swap(st.pending_closures);
            } else {
                const std::size_t cut = st.pending_closures.size() - kClosureExpandBatch;
                cl_chunk.assign(st.pending_closures.begin() + static_cast<std::ptrdiff_t>(cut),
                                st.pending_closures.end());
                st.pending_closures.resize(cut);
            }
            std::vector<EnvId> more;
            expand_pending_closures_5535(closures_shards_, cl_chunk, st.expanded, pending_pins,
                                         st.live_tw, st.seen_ir, more,
                                         [](std::uint64_t id) { return closures_shard_index(id); });
            if (!more.empty())
                absorb_frames(more);
            if (aura::gc_trace::now_steady_us() >= deadline_us) {
                budget_exhausted = true;
                break;
            }
            if (st.work.empty() && st.pending_closures.empty())
                break;
        }

        gc_nopointers_vecs_skipped_.fetch_add(mark_ctx.nopointers_vecs_skipped,
                                              std::memory_order_relaxed);
        gc_nopointers_hashes_skipped_.fetch_add(mark_ctx.nopointers_hashes_skipped,
                                                std::memory_order_relaxed);
        gc_immkey_hashes_scanned_.fetch_add(mark_ctx.immkey_hashes_scanned,
                                            std::memory_order_relaxed);
        gc_pair_chain_fast_marked_.fetch_add(mark_ctx.pair_chain_fast_marked,
                                             std::memory_order_relaxed);

        if (slice_marked > 0) {
            aura::gc_trace::record_stw_phase(
                "mark", "tw_inc_gc", mark_t0, aura::gc_trace::now_steady_us(), mark_w0,
                aura::gc_trace::now_wall_ms(), static_cast<std::uint64_t>(slice_marked), 0);
        }

        if (st.work.empty() && st.pending_closures.empty() &&
            (!budget_exhausted || slice_marked == 0)) {
            inc_gc_move_phase(st.phase, IncGcPhase::Remark);
            st.remark_roots_done = false;
        }
    }

    // ── Phase 2b: Final Remark STW (requires fresh root snapshot) ──────────
    // Do not start remark after this slice's deadline. The old work.empty()
    // clause walked the whole live set in the slice that finished marking.
    // That one STW was 63 ms on arm64 while p99 stayed on the sliced marks
    // (#5715 max < 20 ms). The loop yields like the incremental mark. SATB
    // stays armed until the worklist drains.
    if (st.phase == IncGcState::Phase::Remark && (have_roots || st.remark_roots_done) &&
        (st.marked_count == 0 || st.remark_roots_done ||
         aura::gc_trace::now_steady_us() < deadline_us)) {
        const std::uint64_t rem_t0 = aura::gc_trace::now_steady_us();
        const std::int64_t rem_w0 = aura::gc_trace::now_wall_ms();

        // Issue #5784: last chance to see a newborn before SATB disarms.
        // init_fast_ptrs below must observe the grown buffers.
        grow_seen_to_heap();

        FileModeReclaimView view;
        FileModeMarkContext mark_ctx{st.work,
                                     st.marks.marks<HeapKind::Pair>(),
                                     st.marks.marks<HeapKind::JitPair>(),
                                     st.marks.marks<HeapKind::Vector>(),
                                     st.marks.marks<HeapKind::Hash>(),
                                     st.marks.marks<HeapKind::Cell>(),
                                     st.marks.marks<HeapKind::Error>(),
                                     st.seen_ir,
                                     st.live_tw,
                                     view,
                                     pairs_,
                                     vector_heap_,
                                     cells_,
                                     error_values_,
                                     st.marks.marks<HeapKind::Opaque>(),
                                     st.opaque_gen,
                                     st.marks.marks<HeapKind::String>(),
                                     st.marks.marks<HeapKind::Float>(),
                                     st.live_channel_ids};
        mark_ctx.seen_jit_string = &st.marks.marks<HeapKind::JitString>();
        mark_ctx.init_fast_ptrs(vector_layout_);
        mark_ctx.mark_val = st.minor_cycle ? Mark::Young : Mark::Old;
        if (gc_verify_enabled()) {
            mark_ctx.verify_counter = &gc_verify_shared_to_private_;
            mark_ctx.pair_owner = &pairs_;
            mark_ctx.vec_owner = &vector_arena_owner_;
            mark_ctx.cell_owner = &cells_;
            mark_ctx.string_owner = &string_arena_owner_;
        }
        mark_ctx.pending_closures = &st.pending_closures;

        const PendingClosurePins remark_pins(*this);
        if (st.satb_overflowed.exchange(false, std::memory_order_acq_rel))
            gc_satb_overflow_fallbacks_total_.fetch_add(1, std::memory_order_relaxed);
        // Issue #6089 (G5): take the Remark root snapshot only once per cycle;
        // continuation slices after a budget break only drain new SATB / cards.
        if (!st.remark_roots_done) {
            collect_roots_into(/*initial_snapshot=*/false, remark_pins);
            scan_jit_and_raii_roots_6135(
                [](std::int64_t raw, void* ud) {
                    file_reclaim_mark_jit_child(types::EvalValue{raw},
                                                *static_cast<FileModeMarkContext*>(ud));
                },
                &mark_ctx);
            if (aura_pair_roots_overflowed() != 0) [[unlikely]] {
                const std::size_t n_cons =
                    std::min(mark_ctx.seen_pair.size(), mark_ctx.pairs.size());
                for (std::size_t ci = 0; ci < n_cons; ++ci) {
                    if (!mark_ctx.pairs.slot_on_freelist(ci))
                        file_reclaim_mark_child(
                            types::EvalValue{static_cast<std::int64_t>((ci << 6) | 1u)}, mark_ctx);
                }
            }
            aura_host_gc_for_each_snapshot(
                [](std::int64_t raw, void* ud) {
                    file_reclaim_mark_child(types::EvalValue{raw},
                                            *static_cast<FileModeMarkContext*>(ud));
                },
                &mark_ctx);
        }
        drain_satb();
        if (st.minor_cycle)
            scan_sticky_cards_into();

        constexpr std::size_t kRemarkCheckBatch = 1024;
        bool remark_budget_exhausted = false;
        for (int guard = 0; guard < 1000000; ++guard) {
            {
                std::scoped_lock hash_lock(hash_tables_mtx_);
                GcHeapTraits<HeapKind::Hash>::grow(st.marks.marks<HeapKind::Hash>(),
                                                   g_hash_tables.size());
                std::size_t batch = 0;
                while (!st.work.empty()) {
                    const EvalValue cur_v = st.work.back();
                    st.work.pop_back();
                    ++st.marked_count;
                    const auto chain_before = mark_ctx.pair_chain_fast_marked;
                    file_reclaim_mark_value(cur_v, mark_ctx);
                    batch += 1 + static_cast<std::size_t>(mark_ctx.pair_chain_fast_marked -
                                                          chain_before);
                    if (batch >= kRemarkCheckBatch) {
                        batch = 0;
                        if (aura::gc_trace::now_steady_us() >= deadline_us) {
                            remark_budget_exhausted = true;
                            break;
                        }
                    }
                }
            }
            if (remark_budget_exhausted)
                break;
            if (st.pending_closures.empty())
                break;
            std::vector<EnvId> more;
            expand_pending_closures_5535(closures_shards_, st.pending_closures, st.expanded,
                                         remark_pins, st.live_tw, st.seen_ir, more,
                                         [](std::uint64_t id) { return closures_shard_index(id); });
            if (!more.empty())
                absorb_frames(more);
            if (aura::gc_trace::now_steady_us() >= deadline_us) {
                remark_budget_exhausted = true;
                break;
            }
            if (st.work.empty() && st.pending_closures.empty())
                break;
        }

        gc_nopointers_vecs_skipped_.fetch_add(mark_ctx.nopointers_vecs_skipped,
                                              std::memory_order_relaxed);
        gc_nopointers_hashes_skipped_.fetch_add(mark_ctx.nopointers_hashes_skipped,
                                                std::memory_order_relaxed);
        gc_immkey_hashes_scanned_.fetch_add(mark_ctx.immkey_hashes_scanned,
                                            std::memory_order_relaxed);
        gc_pair_chain_fast_marked_.fetch_add(mark_ctx.pair_chain_fast_marked,
                                             std::memory_order_relaxed);
        if (!remark_roots_complete) {
            // A timed-out STW or a live walking/fiber segment not parked for
            // the remark scan leaves roots partial; drop this cycle and retry.
            inc_gc_abort();
            return false;
        }
        const bool remark_done =
            !remark_budget_exhausted && st.work.empty() && st.pending_closures.empty();
        if (remark_done) {
            inc_gc_marking_.store(false, std::memory_order_release);
            // Issue #6140: keep the SATB flag armed through Sweeping so an
            // incremental write during the sweep still routes through
            // inc_gc_satb_push (which pins a JIT string without a grace cycle).
            inc_gc_move_phase(st.phase, IncGcPhase::Sweeping);
            inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Cells);
            st.sweep_cursor = 0;
            st.live_pairs = 0;
            st.live_strings = 0;
            st.live_vecs = 0;
            st.live_vec_bytes = 0;
            st.live_cells = 0;
            st.live_hash_units = 0;
            st.live_hash_bytes = 0;
            st.live_floats = 0;
            st.freed_pairs = 0;
            st.freed_strings = 0;
            st.freed_vecs = 0;
            st.freed_cells = 0;
            st.freed_floats = 0;
            // Issue #5923 grants remark a fresh deadline to finish its
            // root scan; that extension must not leak into Sweeping. For a
            // large heap, don't stack a sweep slice onto the remark STW slice:
            // under runner contention a preempted combined slice blows the
            // bounded-sweep guard. The next slice starts Sweeping with a
            // fresh budget (same-slice sweep is kept for tiny heaps so
            // one-slice cycles do not double their reclaim window).
            const std::uint64_t now_us = aura::gc_trace::now_steady_us();
            constexpr std::size_t kRemarkSweepBacklogSlots = std::size_t{4} * std::size_t{8192};
            const std::size_t sweep_backlog =
                st.n_pairs + st.n_strings + st.n_vecs + st.n_cells + st.n_floats + st.n_hashes;
            const bool large_sweep_backlog = sweep_backlog > kRemarkSweepBacklogSlots;
            if (large_sweep_backlog)
                inc_sweep_deferred_.store(true, std::memory_order_release);
            deadline_us =
                std::min(deadline_us, large_sweep_backlog ? now_us : now_us + slice_budget_us);
        }

        st.remark_roots_done = true;
        const std::uint64_t rem_end_us = aura::gc_trace::now_steady_us();
        aura::gc_trace::record_stw_phase("roots", "tw_inc_gc", rem_t0, rem_end_us, rem_w0,
                                         aura::gc_trace::now_wall_ms());
        aura::gc_trace::record_roots_subphase(aura::gc_trace::RootsSubPhase::Remark,
                                              rem_end_us >= rem_t0 ? (rem_end_us - rem_t0) : 0);
    }

    // ── Phase 3: Incremental Bounded-Slice Sweep ───────────────────────────
    if (st.phase == IncGcState::Phase::Sweeping &&
        (!have_roots || aura::gc_trace::now_steady_us() < deadline_us)) {
        inc_sweep_deferred_.store(false, std::memory_order_relaxed);
        const std::uint64_t sweep_t0 = aura::gc_trace::now_steady_us();
        const std::int64_t sweep_w0 = aura::gc_trace::now_wall_ms();
        bool did_sweep_work = false;
        constexpr std::size_t kSweepChunk = 8192;
        constexpr std::size_t kHashSweepChunk = 4096;
        // Issue #5920: check the slice deadline inside a stage chunk so one
        // slow 8192-slot chunk cannot exceed the STW budget on a loaded or
        // slower core. One sub-chunk still guarantees forward progress when
        // a remark/root slice already consumed the budget.
        constexpr std::size_t kSweepSubChunk = 512;
        auto sweep_deadline_passed = [&]() noexcept {
            return aura::gc_trace::now_steady_us() >= deadline_us;
        };
        std::size_t minor_blocks_per_chunk = 2; // 8192 pairs
        const auto voidv = types::make_void();

        // Issue #5784: remark disarms SATB, then the mutator runs between
        // sweep slices. A string that becomes reachable after remark (newborn
        // pair, reused black cell, or a frame entered since the last slice)
        // stays length N until this cursor swaps the slot. Shade the active
        // stack and the reuse-note buffer before any free. Already-black
        // objects return immediately. Do not free if the shade did not finish.
        bool shade_done = false;
        {
            grow_seen_to_heap();
            drain_satb();
            if (st.minor_cycle)
                scan_sticky_cards_into();
            auto& pending = st.pending_env_ids;
            pending.clear();
            auto note_frame = [&](EnvId id) {
                if (id != NULL_ENV_ID)
                    pending.push_back(id);
            };
            // Issue #6081: reuse flat open-addressed visited_env_table instead of
            // allocating a fresh std::unordered_set on every sweep slice.
            EnvPtrSet visited(st.visited_env_table, (stack_envs.size() + 32) * 2);
            auto mark_visited_env = [&](const Env* p) -> bool { return visited.insert(p); };
            for (const Env* root : stack_envs) {
                const Env* cur = root;
                int hops = 0;
                while (cur && hops < 64) {
                    if (!mark_visited_env(cur))
                        break;
                    ++hops;
                    push_env_to(*cur, st.work);
                    note_frame(cur->parent_id());
                    if (const auto& snap = cur->cap_snapshot()) {
                        int sh = 0;
                        for (auto sp = snap; sp && sh < 32; sp = sp->parent, ++sh) {
                            if (sp->bindings_.size() == sp->bindings_symid_.size()) {
                                for (const auto& b : sp->bindings_symid_)
                                    st.work.push_back(b.second);
                            } else {
                                for (const auto& b : sp->bindings_)
                                    st.work.push_back(b.second);
                                for (const auto& b : sp->bindings_symid_)
                                    st.work.push_back(b.second);
                            }
                            note_frame(sp->source_frame);
                            note_frame(sp->parent_id);
                        }
                    }
                    cur = cur->parent();
                }
            }
            for (const auto& h : held)
                st.work.push_back(h);
            absorb_frames(pending);

            FileModeReclaimView view;
            FileModeMarkContext mark_ctx{st.work,
                                         st.marks.marks<HeapKind::Pair>(),
                                         st.marks.marks<HeapKind::JitPair>(),
                                         st.marks.marks<HeapKind::Vector>(),
                                         st.marks.marks<HeapKind::Hash>(),
                                         st.marks.marks<HeapKind::Cell>(),
                                         st.marks.marks<HeapKind::Error>(),
                                         st.seen_ir,
                                         st.live_tw,
                                         view,
                                         pairs_,
                                         vector_heap_,
                                         cells_,
                                         error_values_,
                                         st.marks.marks<HeapKind::Opaque>(),
                                         st.opaque_gen,
                                         st.marks.marks<HeapKind::String>(),
                                         st.marks.marks<HeapKind::Float>(),
                                         st.live_channel_ids};
            mark_ctx.seen_jit_string = &st.marks.marks<HeapKind::JitString>();
            mark_ctx.init_fast_ptrs(vector_layout_);
            // Issue #6123: Remark already marked every surviving young slot with Young;
            // objects shaded during Sweeping may sit below a completed sweep stage
            // cursor, so stamp Mark::Old directly to prevent stale Young marks from
            // leaking into the next minor cycle.
            mark_ctx.mark_val = Mark::Old;
            if (gc_verify_enabled()) {
                mark_ctx.verify_counter = &gc_verify_shared_to_private_;
                mark_ctx.pair_owner = &pairs_;
                mark_ctx.vec_owner = &vector_arena_owner_;
                mark_ctx.cell_owner = &cells_;
                mark_ctx.string_owner = &string_arena_owner_;
            }
            mark_ctx.pending_closures = &st.pending_closures;
            const PendingClosurePins sweep_pins(*this);
            scan_jit_and_raii_roots_6135(
                [](std::int64_t raw, void* ud) {
                    file_reclaim_mark_jit_child(types::EvalValue{raw},
                                                *static_cast<FileModeMarkContext*>(ud));
                },
                &mark_ctx);
            if (aura_pair_roots_overflowed() != 0) [[unlikely]] {
                const std::size_t n_cons =
                    std::min(mark_ctx.seen_pair.size(), mark_ctx.pairs.size());
                for (std::size_t ci = 0; ci < n_cons; ++ci) {
                    if (!mark_ctx.pairs.slot_on_freelist(ci))
                        file_reclaim_mark_child(
                            types::EvalValue{static_cast<std::int64_t>((ci << 6) | 1u)}, mark_ctx);
                }
            }
            // Shade stays in this STW. SATB is already off, so yielding to the
            // mutator here would miss a write into an already-shaded object.
            // Remark has marked the previous live set, so this walk stops at
            // the first seen pair and only traces what the mutator added.
            for (int guard = 0; guard < 1000000; ++guard) {
                {
                    std::scoped_lock hash_lock(hash_tables_mtx_);
                    GcHeapTraits<HeapKind::Hash>::grow(st.marks.marks<HeapKind::Hash>(),
                                                       g_hash_tables.size());
                    while (!st.work.empty()) {
                        const EvalValue cur_v = st.work.back();
                        st.work.pop_back();
                        file_reclaim_mark_value(cur_v, mark_ctx);
                    }
                }
                if (st.pending_closures.empty())
                    break;
                std::vector<EnvId> more;
                expand_pending_closures_5535(
                    closures_shards_, st.pending_closures, st.expanded, sweep_pins, st.live_tw,
                    st.seen_ir, more, [](std::uint64_t id) { return closures_shard_index(id); });
                if (!more.empty())
                    absorb_frames(more);
                if (st.work.empty() && st.pending_closures.empty())
                    break;
            }
            gc_nopointers_vecs_skipped_.fetch_add(mark_ctx.nopointers_vecs_skipped,
                                                  std::memory_order_relaxed);
            gc_nopointers_hashes_skipped_.fetch_add(mark_ctx.nopointers_hashes_skipped,
                                                    std::memory_order_relaxed);
            gc_immkey_hashes_scanned_.fetch_add(mark_ctx.immkey_hashes_scanned,
                                                std::memory_order_relaxed);
            gc_pair_chain_fast_marked_.fetch_add(mark_ctx.pair_chain_fast_marked,
                                                 std::memory_order_relaxed);
            shade_done = st.work.empty() && st.pending_closures.empty();
        }

        // Issue #5739 follow-up: arena pairs minted between slices are shaded
        // here, once per slice, before any string slot can be freed. The
        // mutator is stopped inside this slice, so the per-chunk repeat in
        // the string stage walked the same arena pairs again.
        if (shade_done) {
            std::scoped_lock shade_lock(alloc_storage_lock_);
            shade_arena_pair_strings(st.marks.marks<HeapKind::String>());
        }

        // Escalation bursts (#5930) run several slices from one safepoint
        // with a shared slice start; those slices start past the nominal
        // deadline but must still advance one full chunk per slice. Only
        // enforce the mid-chunk deadline when this slice began with budget.
        const bool sweep_started_overdue = aura::gc_trace::now_steady_us() >= deadline_us;
        while (shade_done && st.phase == IncGcState::Phase::Sweeping) {
            const bool slice_overdue = aura::gc_trace::now_steady_us() >= deadline_us;
            if (did_sweep_work && slice_overdue)
                break;
            // Always advance at least one full chunk (progress); the
            // sub-chunk checks below stop when a fresh slice deadline expires
            // so a full 8192-slot chunk cannot leak past the budget.
            minor_blocks_per_chunk = slice_overdue ? 1 : 2;

            if (st.sweep_stage == SweepStage::Pairs) {
                // Stage 1: pairs_
                std::scoped_lock lock(alloc_storage_lock_);
                const std::size_t pair_n = std::min(st.n_pairs, pairs_.size());
                if (aura_tw_blocked_wait_collect_active() != 0 &&
                    aura_tw_blocked_wait_keep_pairs_active() != 0) {
                    // Mid-body join-wait collection (#5761): retain pair slots
                    // for the running body's exit mark (#4758/#5292). Keep the
                    // slots young/unclassified and force the next cycle full so
                    // the exit mark counts the whole dead high-water.
                    st.pair_sweep_deferred = true;
                    st.live_pairs = pair_n;
                    st.sticky_old_pairs = pair_n;
                    st.sticky_new_live_pairs = 0;
                    st.sticky_old_live_pairs = pair_n;
                    st.sticky_prev_pair_hi = pair_n;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Strings);
                    st.sweep_cursor = 0;
                    did_sweep_work = true;
                    continue;
                }
                if (st.minor_cycle) {
                    // Issue #5744: Sticky Minor Sweep visits ONLY 4096-pair blocks
                    // that received allocations since the previous cycle, skipping
                    // pure-old blocks in O(1) each.
                    if (st.sweep_cursor == 0) {
                        drain_all_pair_tlabs_locked();
                        st.minor_pair_blocks.clear();
                        sticky_pair_young_blocks_.drain_dirty_cards(
                            [&](std::size_t blk_idx) { st.minor_pair_blocks.push_back(blk_idx); });
                        if (pair_n > st.sticky_prev_pair_hi) {
                            // Review R2: block index derived from the pair
                            // heap's published block size, not a literal 2^12.
                            const std::size_t tail_beg =
                                st.sticky_prev_pair_hi / PairHeap::kBlockSize;
                            const std::size_t tail_end = (pair_n - 1) / PairHeap::kBlockSize;
                            for (std::size_t blk = tail_beg; blk <= tail_end; ++blk)
                                st.minor_pair_blocks.push_back(blk);
                        }
                        if (st.minor_pair_blocks.size() > 1) {
                            std::sort(st.minor_pair_blocks.begin(), st.minor_pair_blocks.end());
                            st.minor_pair_blocks.erase(std::unique(st.minor_pair_blocks.begin(),
                                                                   st.minor_pair_blocks.end()),
                                                       st.minor_pair_blocks.end());
                        }
                        st.minor_pair_block_idx = 0;
                        st.minor_pair_slot_cursor = 0;
                        st.sweep_cursor = 1;
                    }
                    const std::size_t blk_end_idx =
                        std::min(st.minor_pair_blocks.size(),
                                 st.minor_pair_block_idx + minor_blocks_per_chunk);
                    std::size_t bi = st.minor_pair_block_idx;
                    while (bi < blk_end_idx) {
                        const std::size_t blk_idx = st.minor_pair_blocks[bi];
                        const std::size_t slot_beg = blk_idx * PairHeap::kBlockSize;
                        if (slot_beg >= pair_n) {
                            st.minor_pair_slot_cursor = 0;
                            ++bi;
                            continue;
                        }
                        const std::size_t slot_end =
                            std::min(slot_beg + PairHeap::kBlockSize, pair_n);
                        std::size_t i = slot_beg + st.minor_pair_slot_cursor;
                        bool block_has_arena_young = false;
                        while (i < slot_end) {
                            const std::size_t sub_end = std::min(slot_end, i + kSweepSubChunk);
                            auto& pair_marks = st.marks.marks<HeapKind::Pair>();
                            for (; i < sub_end; ++i) {
                                const Mark mk = pair_marks.get(i);
                                if (is_old(mk))
                                    continue; // already old
                                if (is_young(mk)) {
                                    if (pairs_.slot_on_freelist(i)) {
                                        pair_marks.clear_in_sweep(i, GcMarkStage::Sweeping);
                                        continue;
                                    }
                                    pair_marks.promote_in_sweep(i, GcMarkStage::Sweeping);
                                    ++st.sticky_new_live_pairs;
                                    ++st.sticky_old_pairs;
                                    continue;
                                }
                                if (pairs_.owner_at(i) != 0) {
                                    // Issue #6166: an unmarked arena-owned pair stays young
                                    // (seen_pair[i] == 0); keep its block dirty so the next
                                    // minor cycle visits it if it is marked or promoted.
                                    block_has_arena_young = true;
                                    continue;
                                }
                                if (pairs_.slot_on_freelist(i))
                                    continue;
                                (void)pairs_.store_slot(PairSlotId::from_size(i),
                                                        Pair{voidv, voidv});
                                if (i < g_pair_slots.size() && g_pair_slots[i]) {
                                    g_pair_slots[i]->car = voidv.val;
                                    g_pair_slots[i]->cdr = voidv.val;
                                }
                                pairs_.set_slot_freelist(i);
                                pair_reuse_freelist_.push_back(i);
                                ++st.freed_pairs;
                            }
                            if (i < slot_end && !sweep_started_overdue && sweep_deadline_passed())
                                break;
                        }
                        if (block_has_arena_young)
                            (void)sticky_pair_young_blocks_.mark_dirty(slot_beg);
                        if (i < slot_end) {
                            st.minor_pair_slot_cursor = i - slot_beg;
                            break;
                        }
                        st.minor_pair_slot_cursor = 0;
                        ++bi;
                        if (bi < blk_end_idx && !sweep_started_overdue && sweep_deadline_passed())
                            break;
                    }
                    st.minor_pair_block_idx = bi;
                    did_sweep_work = true;
                    if (st.minor_pair_block_idx >= st.minor_pair_blocks.size()) {
                        st.live_pairs =
                            st.sticky_old_pairs +
                            (pairs_.size() > st.n_pairs ? pairs_.size() - st.n_pairs : 0);
                        st.sticky_old_live_pairs =
                            st.sticky_old_pairs >= st.sticky_new_live_pairs
                                ? (st.sticky_old_pairs - st.sticky_new_live_pairs)
                                : 0;
                        drain_all_pair_tlabs_locked();
                        trim_pair_tail_after_reclaim(st.marks.marks<HeapKind::Pair>().span(),
                                                     st.n_pairs);
                        pairs_.refresh_live_counts();
                        pairs_.reclaim_empty_blocks();
                        GcHeapTraits<HeapKind::Pair>::trim(st.marks.marks<HeapKind::Pair>(),
                                                           pairs_.size());
                        inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Strings);
                        st.minor_pair_slot_cursor = 0;
                        st.sweep_cursor = 0;
                    }
                } else {
                    if (st.sweep_cursor == 0)
                        drain_all_pair_tlabs_locked();
                    const std::size_t start = st.sweep_cursor;
                    const std::size_t end = std::min(pair_n, start + kSweepChunk);
                    // Keep the full pair chunk as the unit of progress for
                    // small-budget escalation (#5930); the expensive string /
                    // finalize stages below still stop at the slice deadline.
                    auto& pair_marks = st.marks.marks<HeapKind::Pair>();
                    for (std::size_t i = start; i < end; ++i) {
                        if (pairs_.slot_on_freelist(i)) {
                            pair_marks.clear_in_sweep(i, GcMarkStage::Sweeping);
                            continue;
                        }
                        if (pair_marks.is_live(i)) {
                            pair_marks.promote_in_sweep(i, GcMarkStage::Sweeping);
                            ++st.live_pairs;
                            ++st.sticky_marked_pairs_full;
                            if (sticky_eval_enabled()) {
                                const bool reused = i < st.sticky_reused_pairs.size() &&
                                                    st.sticky_reused_pairs[i] != 0;
                                if (i >= st.sticky_prev_pair_hi || reused)
                                    ++st.sticky_new_live_pairs;
                                else
                                    ++st.sticky_old_live_pairs;
                            }
                            continue;
                        }
                        if (pairs_.owner_at(i) != 0) {
                            ++st.live_pairs;
                            continue;
                        }
                        if ((i < st.pair_free_at_mark.size() && st.pair_free_at_mark[i]) ||
                            pairs_.slot_on_freelist(i))
                            continue;
                        (void)pairs_.store_slot(PairSlotId::from_size(i), Pair{voidv, voidv});
                        if (i < g_pair_slots.size() && g_pair_slots[i]) {
                            g_pair_slots[i]->car = voidv.val;
                            g_pair_slots[i]->cdr = voidv.val;
                        }
                        pairs_.set_slot_freelist(i);
                        pair_reuse_freelist_.push_back(i);
                        ++st.freed_pairs;
                    }
                    st.sweep_cursor = end;
                    did_sweep_work = true;
                    if (st.sweep_cursor >= pair_n) {
                        if (pairs_.size() > st.n_pairs)
                            st.live_pairs += (pairs_.size() - st.n_pairs);
                        drain_all_pair_tlabs_locked();
                        trim_pair_tail_after_reclaim(st.marks.marks<HeapKind::Pair>().span(),
                                                     st.n_pairs);
                        pairs_.refresh_live_counts();
                        pairs_.reclaim_empty_blocks();
                        GcHeapTraits<HeapKind::Pair>::trim(st.marks.marks<HeapKind::Pair>(),
                                                           pairs_.size());
                        inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Strings);
                        st.sweep_cursor = 0;
                    }
                }
            } else if (st.sweep_stage == SweepStage::Strings) {
                // Stage 2: string_heap_
                if (st.minor_cycle && !st.minor_sweep_strings) {
                    st.live_strings = st.sticky_old_strings;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Vectors);
                    st.sweep_cursor = 0;
                    continue;
                }
                std::scoped_lock lock(alloc_storage_lock_);
                // Issue #5790: arena pairs may name interned shared strings
                // the mark did not reach. The slice shades them above, before
                // its first free; the lock here keeps a new pair from
                // appearing mid-release.
                const std::size_t str_n = std::min(st.n_strings, string_heap_.size());
                const std::size_t start = st.sweep_cursor;
                const std::size_t end = std::min(str_n, start + kSweepChunk);
                std::size_t chunk_live = 0;
                std::size_t chunk_freed = 0;
                std::size_t i = start;
                while (i < end) {
                    const std::size_t sub_end = std::min(end, i + kSweepSubChunk);
                    auto& str_marks = st.marks.marks<HeapKind::String>();
                    const auto [sub_live, sub_freed] = string_heap_.release_unmarked_range(
                        str_marks.span(), st.free_at_mark, i, sub_end, &string_slot_tenants_,
                        &string_arena_owner_, st.string_mint_limit);
                    if (st.minor_cycle)
                        (void)str_marks.promote_range_in_sweep(i, sub_end, GcMarkStage::Sweeping);
                    chunk_live += sub_live;
                    chunk_freed += sub_freed;
                    i = sub_end;
                    if (i < end && !sweep_started_overdue && sweep_deadline_passed())
                        break;
                }
                st.live_strings += chunk_live;
                st.freed_strings += chunk_freed;
                st.sweep_cursor = i;
                did_sweep_work = true;
                if (st.sweep_cursor >= str_n) {
                    if (string_heap_.size() > st.n_strings)
                        st.live_strings += (string_heap_.size() - st.n_strings);
                    st.sticky_old_strings = st.live_strings;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Vectors);
                    st.sweep_cursor = 0;
                }
            } else if (st.sweep_stage == SweepStage::Vectors) {
                // Stage 3: vector_heap_
                if (st.minor_cycle && !st.minor_sweep_vecs) {
                    st.live_vecs = st.sticky_old_vecs;
                    st.live_vec_bytes = st.sticky_old_vec_bytes;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Hashes);
                    st.sweep_cursor = 0;
                    continue;
                }
                std::scoped_lock lock(alloc_storage_lock_);
                const std::size_t vec_n = std::min(st.n_vecs, vector_heap_.size());
                if (vector_on_freelist_.size() < vec_n)
                    vector_on_freelist_.resize(vec_n, 0);
                const std::size_t start = st.sweep_cursor;
                const std::size_t end = std::min(vec_n, start + kSweepChunk);
                std::size_t i = start;
                while (i < end) {
                    const std::size_t sub_end = std::min(end, i + kSweepSubChunk);
                    auto& vec_marks = st.marks.marks<HeapKind::Vector>();
                    for (; i < sub_end; ++i) {
                        if (vector_on_freelist_[i]) {
                            vec_marks.clear_in_sweep(i, GcMarkStage::Sweeping);
                            continue;
                        }
                        if (vec_marks.is_live(i) ||
                            (i < vector_arena_owner_.size() && vector_arena_owner_[i] != 0)) {
                            vec_marks.promote_in_sweep(i, GcMarkStage::Sweeping);
                            ++st.live_vecs;
                            st.live_vec_bytes +=
                                sizeof(std::vector<EvalValue>) +
                                vector_slot(VectorSlotId::from_size(i)).size() * sizeof(EvalValue);
                            continue;
                        }
                        if ((i < st.vec_free_at_mark.size() && st.vec_free_at_mark[i]) ||
                            vector_on_freelist_[i])
                            continue;
                        if (vector_slot(VectorSlotId::from_size(i)).capacity() > 64)
                            vector_slot(VectorSlotId::from_size(i)).clear_and_release();
                        else
                            vector_slot(VectorSlotId::from_size(i)).clear();
                        vector_on_freelist_[i] = 1;
                        vector_reuse_freelist_.push_back(i);
                        ++st.freed_vecs;
                    }
                    if (i < end && !sweep_started_overdue && sweep_deadline_passed())
                        break;
                }
                st.sweep_cursor = i;
                did_sweep_work = true;
                if (st.sweep_cursor >= vec_n) {
                    if (vector_heap_.size() > st.n_vecs)
                        st.live_vecs += (vector_heap_.size() - st.n_vecs);
                    trim_vector_tail_after_reclaim(st.marks.marks<HeapKind::Vector>().span(),
                                                   st.n_vecs);
                    GcHeapTraits<HeapKind::Vector>::trim(st.marks.marks<HeapKind::Vector>(),
                                                         vector_heap_.size());
                    st.sticky_old_vecs = st.live_vecs;
                    st.sticky_old_vec_bytes = st.live_vec_bytes;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Hashes);
                    st.sweep_cursor = 0;
                }
            } else if (st.sweep_stage == SweepStage::Cells) {
                // Stage 0: cells_
                if (st.minor_cycle && !st.minor_sweep_cells) {
                    st.live_cells = st.sticky_old_cells;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Pairs);
                    st.sweep_cursor = 0;
                    continue;
                }
                std::scoped_lock lock(alloc_storage_lock_);
                const std::size_t cell_n = std::min(st.n_cells, cells_.size());
                const std::size_t start = st.sweep_cursor;
                const std::size_t end = std::min(cell_n, start + kSweepChunk);
                std::size_t i = start;
                while (i < end) {
                    const std::size_t sub_end = std::min(end, i + kSweepSubChunk);
                    auto& cell_marks = st.marks.marks<HeapKind::Cell>();
                    for (; i < sub_end; ++i) {
                        if (cells_.slot_on_freelist(i)) {
                            if (i < cell_marks.size())
                                cell_marks.clear_in_sweep(i, GcMarkStage::Sweeping);
                            continue;
                        }
                        if ((i < cell_marks.size() && cell_marks.is_live(i)) ||
                            cells_.owner_at(i) != 0) {
                            if (i < cell_marks.size())
                                cell_marks.promote_in_sweep(i, GcMarkStage::Sweeping);
                            ++st.live_cells;
                            continue;
                        }
                        if ((i < st.cell_free_at_mark.size() && st.cell_free_at_mark[i]) ||
                            cells_.slot_on_freelist(i))
                            continue;
                        // Issue #5909: a pinned slot is never put on the freelist.
                        if (gc_pin_registry_->pinned.get(i) || cells_.slot_pinned(i)) {
                            cells_.clear_slot_freelist(i);
                            ++st.live_cells;
                            continue;
                        }
                        (void)cells_.store_slot(CellSlotId::from_size(i), voidv);
                        cells_.set_slot_freelist(i);
                        cell_reuse_eval_.push_back(i);
                        ++st.freed_cells;
                    }
                    if (i < end && !sweep_started_overdue && sweep_deadline_passed())
                        break;
                }
                st.sweep_cursor = i;
                did_sweep_work = true;
                if (st.sweep_cursor >= cell_n) {
                    if (cells_.size() > st.n_cells)
                        st.live_cells += (cells_.size() - st.n_cells);
                    cells_.refresh_live_counts();
                    cells_.reclaim_empty_blocks();
                    tw_cell_freelist_at_sweep_.store(cell_reuse_eval_.size(),
                                                     std::memory_order_relaxed);
                    st.sticky_old_cells = st.live_cells;
                    st.cells_swept_this_cycle = true;
                    st.allocs_at_cells_swept =
                        file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
                    st.bytes_at_cells_swept =
                        file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed);
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Pairs);
                    st.sweep_cursor = 0;
                }
            } else if (st.sweep_stage == SweepStage::Hashes) {
                // Stage 4: g_hash_tables
                if (st.minor_cycle && !st.minor_sweep_hashes) {
                    st.live_hash_units = st.sticky_old_hash_units;
                    st.live_hash_bytes = st.sticky_old_hash_bytes;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Floats);
                    st.sweep_cursor = 0;
                    continue;
                }
                std::scoped_lock hlock(hash_tables_mtx_);
                std::scoped_lock lock(alloc_storage_lock_);
                auto& hash_marks = st.marks.marks<HeapKind::Hash>();
                const std::size_t hash_n =
                    std::min({hash_marks.size(), st.hash_at_mark.size(), g_hash_tables.size()});
                const std::size_t start = st.sweep_cursor;
                const std::size_t end = std::min(hash_n, start + kHashSweepChunk);
                std::size_t i = start;
                while (i < end) {
                    const std::size_t sub_end = std::min(end, i + kSweepSubChunk);
                    for (; i < sub_end; ++i) {
                        if (hash_marks.is_live(i)) {
                            hash_marks.promote_in_sweep(i, GcMarkStage::Sweeping);
                            if (g_hash_tables[i] != nullptr) {
                                ++st.live_hash_units;
                                st.live_hash_bytes +=
                                    FlatHashTable::total_bytes(g_hash_tables[i]->capacity);
                            }
                            continue;
                        }
                        if (i >= hash_owned_.size() || !hash_owned_[i])
                            continue;
                        if (i < hash_on_freelist_.size() && hash_on_freelist_[i])
                            continue;
                        if (i < hash_arena_owner_.size() && hash_arena_owner_[i] != 0)
                            continue;
                        if (g_hash_tables[i] != st.hash_at_mark[i])
                            continue;
                        if (i < hash_mint_serial_.size() &&
                            hash_mint_serial_[i] > st.hash_mint_limit)
                            continue;
                        if (codec_inflight_roots::is_hash_slot_protected(i))
                            continue;
                        if (i < g_hash_tenants.size() && g_hash_tenants[i] != capability_tenant_id_)
                            continue;
                        {
                            std::scoped_lock shard_lock(aura_hash_shard_mutex(i));
                            auto* ht = g_hash_tables[i];
                            g_hash_tables[i] = nullptr;
                            if (ht)
                                FlatHashTable::destroy(ht);
                        }
                        if (i < g_hash_tenants.size())
                            g_hash_tenants[i] = 0;
                        hash_owned_[i] = 0;
                        if (hash_on_freelist_.size() <= i)
                            hash_on_freelist_.resize(i + 1, 0);
                        hash_on_freelist_[i] = 1;
                        hash_reuse_freelist_.push_back(i);
                        ++hash_tables_released_;
                    }
                    if (i < end && !sweep_started_overdue && sweep_deadline_passed())
                        break;
                }
                st.sweep_cursor = i;
                did_sweep_work = true;
                if (st.sweep_cursor >= hash_n) {
                    st.sticky_old_hash_units = st.live_hash_units;
                    st.sticky_old_hash_bytes = st.live_hash_bytes;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Floats);
                    st.sweep_cursor = 0;
                }
            } else if (st.sweep_stage == SweepStage::Floats) {
                // Stage 5: float pool
                if (st.minor_cycle && !st.minor_sweep_floats) {
                    st.live_floats = st.sticky_old_floats;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Finalize);
                    st.sweep_cursor = 0;
                    continue;
                }
                const std::size_t start = st.sweep_cursor;
                const std::size_t end = std::min(st.n_floats, start + kSweepChunk);
                std::size_t i = start;
                while (i < end) {
                    const std::size_t sub_end = std::min(end, i + kSweepSubChunk);
                    std::uint64_t chunk_freed = 0;
                    auto& float_marks = st.marks.marks<HeapKind::Float>();
                    st.live_floats =
                        static_cast<std::size_t>(aura_float_pool_release_unmarked_range(
                            float_marks, st.float_free_at_mark,
                            AuraPoolSweepWindow{.mint_limit = st.float_mint_limit,
                                                .owner_tenant = capability_tenant_id_,
                                                .begin_idx = i,
                                                .end_idx = sub_end},
                            &chunk_freed));
                    if (st.minor_cycle)
                        (void)float_marks.promote_range_in_sweep(i, sub_end, GcMarkStage::Sweeping);
                    st.freed_floats += static_cast<std::size_t>(chunk_freed);
                    i = sub_end;
                    if (i < end && !sweep_started_overdue && sweep_deadline_passed())
                        break;
                }
                st.sweep_cursor = i;
                did_sweep_work = true;
                if (st.sweep_cursor >= st.n_floats) {
                    st.sticky_old_floats = st.live_floats;
                    inc_gc_move_sweep_stage(st.sweep_stage, SweepStage::Finalize);
                    st.sweep_cursor = 0;
                }
            } else if (did_sweep_work && !sweep_started_overdue &&
                       (sweep_deadline_passed() ||
                        deadline_us - aura::gc_trace::now_steady_us() <
                            std::min<std::uint64_t>(2000, slice_budget_us / 2))) {
                // Issue #5920: both finalize branches do unbounded closure /
                // env-frame / trim work. Defer them to a fresh slice only
                // when the current budget is nearly spent; tiny-heap cycles
                // keep completing in one slice (otherwise the inter-slice
                // 4096-alloc assist stride inflates the reclaim window and
                // fiber RSS peaks).
                break;
            } else if (st.minor_cycle) {
                // Stage 6 (Sticky Minor finalize): skip global closure / env_frame
                // / JIT-pair / opaque / channel sweeps (handled on periodic Full cycles)
                // and preserve sticky old marks for the next minor cycle.
                {
                    std::scoped_lock lock(alloc_storage_lock_);
                    // Newborn slots allocated above this cycle's snapshot are
                    // not visited by the minor sweep ranges. Promote any 2-bit
                    // marks they carry to old (1) now: leaving a 2 into the
                    // next minor cycle makes mark_value treat the object as
                    // already traced, skipping its children and card scan.
                    // Issue #6134: promote any remaining Mark::Young -> Mark::Old
                    // across every registered heap and enforce post(all_no_residual_young()).
                    (void)st.marks.promote_all_young(GcMarkStage::Sweeping);
                    st.marks.verify_sweep_complete();
                    const auto cur_allocs =
                        file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
                    const auto cur_bytes =
                        file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed);
                    const std::uint32_t carry_allocs =
                        (st.cells_swept_this_cycle && cur_allocs > st.allocs_at_cells_swept)
                            ? static_cast<std::uint32_t>(cur_allocs - st.allocs_at_cells_swept)
                            : 0u;
                    const std::uint64_t carry_bytes =
                        (st.cells_swept_this_cycle && cur_bytes > st.bytes_at_cells_swept)
                            ? (cur_bytes - st.bytes_at_cells_swept)
                            : 0ull;
                    file_heap_allocs_since_reclaim_.store(carry_allocs, std::memory_order_relaxed);
                    file_heap_bytes_since_reclaim_.store(carry_bytes, std::memory_order_relaxed);
                    const std::size_t minor_freed = st.freed_pairs + st.freed_vecs +
                                                    st.freed_strings + st.freed_cells +
                                                    st.freed_floats;
                    const std::size_t live_mark = st.live_pairs + st.live_vecs + st.live_cells +
                                                  st.live_strings + st.live_hash_units +
                                                  st.live_floats;
                    tw_last_live_.store(live_mark, std::memory_order_relaxed);
                    tw_last_freed_.store(minor_freed, std::memory_order_relaxed);
                    note_live_set_for_reclaim_trigger(
                        live_mark,
                        mints_for_burst_double(st.mints_at_mark, st.freed_pairs, minor_freed),
                        minor_freed);
                    const std::uint64_t live_bytes =
                        static_cast<std::uint64_t>(st.live_pairs) * sizeof(Pair) +
                        static_cast<std::uint64_t>(st.live_strings) * sizeof(std::string) +
                        st.live_vec_bytes +
                        static_cast<std::uint64_t>(st.live_cells) * sizeof(EvalValue) +
                        st.live_hash_bytes;
                    file_heap_bytes_trigger_.store(
                        std::max<std::uint64_t>(kReclaimBytesFloor, live_bytes / 4),
                        std::memory_order_relaxed);
                    gc_sticky_minor_freed_.fetch_add(minor_freed, std::memory_order_relaxed);
                }
                ++file_heap_reclaim_runs_;
                st.sticky_prev_n_strings = st.n_strings;
                st.sticky_prev_hash_mint_limit = st.hash_mint_limit;
                st.sticky_prev_float_mint_limit = st.float_mint_limit;
                ++st.sticky_minor_streak;
                st.sticky_valid = !st.pair_sweep_deferred;
                st.minor_cycle = false;
                st.set_satb_active(false);
                inc_gc_move_phase(st.phase, IncGcPhase::Idle);
                inc_gc_active_.store(false, std::memory_order_release);
                inc_pending_slice_streak_.store(0, std::memory_order_relaxed);
                inc_pending_bytes_origin_.store(0, std::memory_order_relaxed);
                inc_gc_cycles_total_.fetch_add(1, std::memory_order_relaxed);
                aura::escape::global_state().aggregate_site_profiles();
                aura::gc_trace::record_cycle_completed(st.cycle_id, /*is_minor=*/true,
                                                       st.cycle_slices + 1);
                gc_sticky_minor_cycles_.fetch_add(1, std::memory_order_relaxed);
                gc_sticky_minor_marked_.fetch_add(st.marked_count, std::memory_order_relaxed);
                gc_sticky_last_cycle_minor_.store(true, std::memory_order_relaxed);
                gc_sticky_new_live_pairs_.store(st.sticky_new_live_pairs,
                                                std::memory_order_relaxed);
                gc_sticky_old_live_pairs_.store(st.sticky_old_live_pairs,
                                                std::memory_order_relaxed);
                gc_sticky_cycles_.fetch_add(1, std::memory_order_relaxed);
                out_cycle_done = true;
                did_sweep_work = true;
            } else {
                // Stage 6: closures, env_frames, JIT pairs, opaques, channels & cycle finalize.
                // Issue #5924: only a full cycle may free error causes; a
                // sticky minor cycle does not visit inside old pairs.
                (void)sweep_primitive_error_store(st.marks.marks<HeapKind::Error>(), st.n_errs,
                                                  st.err_free_at_mark);
                // Issue #5761: with a deferred sink the registry unlink and the
                // frame clear run after tw_stw_release, matching the full collect.
                // The freelist is settled here, while the epoch still holds.
                const PendingClosurePins pending_pins(*this);
                if (deferred != nullptr) {
                    auto& job = deferred->closure_sweep;
                    job.hi = st.closure_hi_at_mark;
                    job.pin_freeze = pending_pins.freeze;
                    job.pinned = std::move(pending_pins.ids);
                    if (sticky_eval_enabled() || gc_liveness_verify_enabled()) {
                        job.live_tw = st.live_tw;
                        job.seen_ir = st.seen_ir;
                    } else {
                        job.live_tw = std::move(st.live_tw);
                        job.seen_ir = std::move(st.seen_ir);
                    }
                    job.armed = true;
                } else {
                    SweptClosureStamps swept_stamps(*this);
                    {
                        aura::compiler::lock_order::AuditScope lo_closures(
                            aura::compiler::lock_order::Level::Closures);
                        std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount>
                            cl_lock;
                        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
                            cl_lock[cl_i] =
                                std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
                        bump_closures_apply_epoch();
                        drop_apply_closure_tls();
                        for (auto& cl_sh : closures_shards_) {
                            for (auto it = cl_sh.map.begin(); it != cl_sh.map.end();) {
                                const auto id = it->first;
                                if (pending_pins(id) || id >= st.closure_hi_at_mark ||
                                    st.live_tw.contains(id) || st.seen_ir.contains(id) ||
                                    it->second.arena_frame_id != 0) {
                                    ++it;
                                    continue;
                                }
                                invalidate_closure_lifetime(it->second);
                                swept_stamps.note(it->first);
                                it = cl_sh.map.erase(it);
                            }
                        }
                    }
                    if (should_prune_closure_stamps_6018_gc())
                        (void)prune_closure_tenant_stamps();
                }

                st.dead_snaps.clear();
                {
                    std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount>
                        ef_barrier;
                    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
                        ef_barrier[ef_i] =
                            std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
                    std::unique_lock<std::shared_mutex> wlock(env_frames_mtx_);
                    const std::size_t ef_n = std::min(st.n_frames, env_frames_.size());
                    if (env_frame_on_freelist_.size() < env_frames_.size())
                        env_frame_on_freelist_.resize(env_frames_.size(), 0);
                    std::size_t newly = 0;
                    std::vector<EnvId> rebuilt;
                    rebuilt.reserve(env_frame_reuse_.size() + 16);
                    for (std::size_t i = 0; i < ef_n; ++i) {
                        const bool live = i < st.live_frame.size() && st.live_frame[i] != 0;
                        if (live) {
                            env_frame_on_freelist_[i] = 0;
                            continue;
                        }
                        const auto id = static_cast<EnvId>(i);
                        // Rebuild the freelist from the current on-freelist bit:
                        // a slot popped and reused mid-cycle is no longer in
                        // env_frame_reuse_, even though free_at_mark still says
                        // it was free at the snapshot. Skipping it here lost the
                        // id permanently (fiber churn grew slots and kept the
                        // dead capture frames allocated).
                        bool withheld_for_deferred_clear = false;
                        if (!env_frame_on_freelist_[i]) {
                            if (env_frames_[i].is_tlab_spare()) {
                                env_frames_[i].set_tlab_spare(false);
                            } else {
                                if (deferred != nullptr) {
                                    // Issue #6087 (G3): keep off env_frame_reuse_ until
                                    // tw_frame_sweep_run clears it in bounded batches.
                                    deferred->frame_sweep.dead.push_back(id);
                                    withheld_for_deferred_clear = true;
                                } else {
                                    EnvFrame& fr = env_frames_[i];
                                    fr.invalidate_lookup_index();
                                    fr.bindings_.clear();
                                    fr.bindings_symid_.clear();
                                    fr.bindings_linear_ownership_state_.clear();
                                    fr.pool_ = nullptr;
                                    fr.live_safe_top_ = false;
                                    fr.version_ = INVALID_VERSION;
                                }
                                st.dead_snaps.push_back(id);
                                ++newly;
                            }
                            env_frame_on_freelist_[i] = 1;
                        }
                        if (!withheld_for_deferred_clear)
                            rebuilt.push_back(id);
                    }
                    env_frame_reuse_ = std::move(rebuilt);
                    env_frame_tlab_epoch_.fetch_add(1, std::memory_order_release);
                    env_frame_reclaimed_total_.fetch_add(newly, std::memory_order_relaxed);
                }
                if (deferred != nullptr) {
                    deferred->frame_sweep.armed = !deferred->frame_sweep.dead.empty();
                    deferred->snap_ids = std::move(st.dead_snaps);
                } else if (!st.dead_snaps.empty()) {
                    for (const EnvId id : st.dead_snaps) {
                        auto& cs = cap_snap_shard(id);
                        std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
                        cs.cap_snap_cache_.erase(id);
                    }
                    cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
                }

                {
                    std::scoped_lock lock(alloc_storage_lock_);
                    if (aura_pair_gc_armed() &&
                        aura_jit_frames_active() == aura_pair_roots_total_depth()) {
                        const std::uint64_t jit_base = aura_pair_jit_base();
                        const auto& jit_pair_marks = st.marks.marks<HeapKind::JitPair>();
                        const std::size_t jit_n = std::min<std::size_t>(
                            static_cast<std::size_t>(aura_pair_jit_high_water() - jit_base),
                            jit_pair_marks.size());
                        for (std::size_t jx = 0; jx < jit_n; ++jx) {
                            if (jit_pair_marks.is_live(jx))
                                continue;
                            const std::size_t id = static_cast<std::size_t>(jit_base) + jx;
                            PairSlot* jit_slot = g_pair_slots[id];
                            if (!jit_slot)
                                continue;
                            if (g_pair_slots.load_tenant(id) != capability_tenant_id_)
                                continue;
                            if (g_pair_slots.release(id, jit_slot)) {
                                aura_pair_slot_free(jit_slot);
                                aura_pair_id_recycle(id);
                            }
                        }
                        if (!st.minor_cycle) {
                            (void)aura_jit_string_pool_release_unmarked_range(
                                st.marks.marks<HeapKind::JitString>(), st.jit_string_free_at_mark,
                                AuraPoolSweepWindow{.mint_limit = st.jit_string_mint_limit,
                                                    .begin_idx = 0,
                                                    .end_idx = st.n_jit_strings},
                                nullptr);
                        }
                    }

                    const auto cur_allocs =
                        file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
                    const auto cur_bytes =
                        file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed);
                    const std::uint32_t carry_allocs =
                        (st.cells_swept_this_cycle && cur_allocs > st.allocs_at_cells_swept)
                            ? static_cast<std::uint32_t>(cur_allocs - st.allocs_at_cells_swept)
                            : 0u;
                    const std::uint64_t carry_bytes =
                        (st.cells_swept_this_cycle && cur_bytes > st.bytes_at_cells_swept)
                            ? (cur_bytes - st.bytes_at_cells_swept)
                            : 0ull;
                    file_heap_allocs_since_reclaim_.store(carry_allocs, std::memory_order_relaxed);
                    file_heap_bytes_since_reclaim_.store(carry_bytes, std::memory_order_relaxed);
                    const std::size_t dead_pairs = reclaim_dead_slots(st.n_pairs, st.live_pairs);
                    const std::size_t dead_high_water =
                        dead_pairs + reclaim_dead_slots(st.n_vecs, st.live_vecs) +
                        reclaim_dead_slots(st.n_strings, st.live_strings) +
                        reclaim_dead_slots(st.n_cells, st.live_cells) +
                        reclaim_dead_slots(st.n_floats, st.live_floats);
                    const std::size_t live_mark = st.live_pairs + st.live_vecs + st.live_cells +
                                                  st.live_strings + st.live_hash_units +
                                                  st.live_floats;
                    tw_last_live_.store(live_mark, std::memory_order_relaxed);
                    tw_last_freed_.store(dead_high_water, std::memory_order_relaxed);
                    note_live_set_for_reclaim_trigger(
                        live_mark,
                        mints_for_burst_double(st.mints_at_mark, dead_pairs, dead_high_water),
                        dead_high_water);
                    const std::uint64_t live_bytes =
                        static_cast<std::uint64_t>(st.live_pairs) * sizeof(Pair) +
                        static_cast<std::uint64_t>(st.live_strings) * sizeof(std::string) +
                        st.live_vec_bytes +
                        static_cast<std::uint64_t>(st.live_cells) * sizeof(EvalValue) +
                        st.live_hash_bytes;
                    file_heap_bytes_trigger_.store(
                        std::max<std::uint64_t>(kReclaimBytesFloor, live_bytes / 4),
                        std::memory_order_relaxed);
                }

                tw_closure_allocs_.store(0, std::memory_order_relaxed);
                ++file_heap_reclaim_runs_;

                std::vector<std::pair<void*, void*>> native_fins;
                {
                    std::scoped_lock lock(alloc_storage_lock_);
                    auto& opaque_marks = st.marks.marks<HeapKind::Opaque>();
                    ffi_runtime_.keep_newborn_opaques(opaque_marks.mut_span(), st.opaque_gen,
                                                      st.opaque_free_at_mark);
                    ffi_runtime_.mark_live_view_owners(opaque_marks.mut_span());
                    native_fins =
                        ffi_runtime_.take_unreachable_handles(opaque_heap_, opaque_marks.span());
                }
                for (const auto& fp : native_fins)
                    FFIRuntime::run_native_finalizer(fp.first, fp.second);
                if (sticky_eval_enabled()) {
                    (void)sweep_unreachable_channels_4854(channels_, channels_free_, channels_mtx_,
                                                          st.channels_at_mark, st.live_channel_ids);
                } else {
                    (void)sweep_unreachable_channels_4854(channels_, channels_free_, channels_mtx_,
                                                          st.channels_at_mark,
                                                          std::move(st.live_channel_ids));
                }

                // Issue #5738: trim dead trailing string blocks, shrink oversized
                // incremental mark bitmaps after spike-and-free, run bounded STW
                // sparse-region evacuation if fragmentation > 25%, and scavenge
                // empty regions above the warm reserve via MADV_NOHUGEPAGE+DONTNEED.
                (void)string_heap_.trim_dead_tail_blocks(st.n_strings, &string_slot_tenants_);
                {
                    const std::size_t live_pairs_cur = pairs_.size();
                    const std::size_t live_str_cur = string_heap_.size();
                    st.marks.verify_sweep_complete();
                    auto& pair_marks = st.marks.marks<HeapKind::Pair>();
                    auto& str_marks = st.marks.marks<HeapKind::String>();
                    if (sticky_eval_enabled()) {
                        pair_marks.trim_to(live_pairs_cur);
                        str_marks.trim_to(live_str_cur);
                    } else {
                        if (pair_marks.capacity() >= 1024uz * 1024 &&
                            pair_marks.capacity() >
                                std::max<std::size_t>(live_pairs_cur * 4,
                                                      4 * kIncrementalPairSeenHeadroom)) {
                            pair_marks.release_memory();
                            st.pair_free_at_mark.clear();
                            st.pair_free_at_mark.shrink_to_fit();
                        }
                        if (str_marks.capacity() >= 1024uz * 1024 &&
                            str_marks.capacity() > std::max<std::size_t>(live_str_cur * 4, 65536)) {
                            str_marks.release_memory();
                            st.free_at_mark.clear();
                            st.free_at_mark.shrink_to_fit();
                        }
                    }
                    if (st.work.capacity() >= 256uz * 1024) {
                        st.work.clear();
                        st.work.shrink_to_fit();
                    }
                }
                {
                    const auto rsnap = aura::region_heap::global_heap().snapshot();
                    if (rsnap.fragmentation_pct > 25 && rsnap.occ_hist[0] > 0) {
                        std::scoped_lock hlock(hash_tables_mtx_);
                        (void)aura_gc_evacuate_sparse_hash_tables(128);
                    }
                    (void)aura::region_heap::global_heap().scavenge_free_regions(
                        /*force_all=*/false);
                }

                // Issue #5744: arm sticky old marks after a clean Full cycle.
                if (sticky_eval_enabled()) {
                    std::scoped_lock lock(alloc_storage_lock_);
                    st.sticky_old_pairs = st.sticky_marked_pairs_full;
                    st.sticky_old_strings = st.live_strings;
                    st.sticky_old_vecs = st.live_vecs;
                    st.sticky_old_vec_bytes = st.live_vec_bytes;
                    st.sticky_old_cells = st.live_cells;
                    st.sticky_old_hash_units = st.live_hash_units;
                    st.sticky_old_hash_bytes = st.live_hash_bytes;
                    st.sticky_old_floats = st.live_floats;
                    st.sticky_prev_n_strings = st.n_strings;
                    st.sticky_prev_hash_mint_limit = st.hash_mint_limit;
                    st.sticky_prev_float_mint_limit = st.float_mint_limit;
                    if (pairs_.size() > st.n_pairs) {
                        const std::size_t nb_beg = st.n_pairs >> 12;
                        const std::size_t nb_end = (pairs_.size() - 1) >> 12;
                        for (std::size_t blk = nb_beg; blk <= nb_end; ++blk)
                            sticky_pair_young_blocks_.mark_dirty(blk << 12);
                    }
                    st.sticky_valid = !st.pair_sweep_deferred;
                    st.sticky_minor_streak = 0;
                    st.set_card_active(true);
                    gc_sticky_full_cycles_.fetch_add(1, std::memory_order_relaxed);
                    gc_sticky_full_marked_.fetch_add(st.marked_count, std::memory_order_relaxed);
                }
                gc_sticky_last_cycle_minor_.store(false, std::memory_order_relaxed);
                st.minor_cycle = false;
                st.set_satb_active(false);
                inc_gc_move_phase(st.phase, IncGcPhase::Idle);
                inc_gc_active_.store(false, std::memory_order_relaxed);
                inc_pending_slice_streak_.store(0, std::memory_order_relaxed);
                inc_pending_bytes_origin_.store(0, std::memory_order_relaxed);
                inc_gc_cycles_total_.fetch_add(1, std::memory_order_relaxed);
                aura::escape::global_state().aggregate_site_profiles();
                aura::gc_trace::record_cycle_completed(st.cycle_id, /*is_minor=*/false,
                                                       st.cycle_slices + 1);
                gc_sticky_new_live_pairs_.store(st.sticky_new_live_pairs,
                                                std::memory_order_relaxed);
                gc_sticky_old_live_pairs_.store(st.sticky_old_live_pairs,
                                                std::memory_order_relaxed);
                gc_sticky_cycles_.fetch_add(1, std::memory_order_relaxed);
                out_cycle_done = true;
                did_sweep_work = true;
            }
        }

        if (did_sweep_work) {
            aura::gc_trace::record_stw_phase("sweep", "tw_inc_gc", sweep_t0,
                                             aura::gc_trace::now_steady_us(), sweep_w0,
                                             aura::gc_trace::now_wall_ms());
        }
    }

    const std::uint64_t slice_end_us = aura::gc_trace::now_steady_us();
    const std::uint64_t slice_cpu_us = gc_thread_cpu_us();
    st.cycle_gc_us +=
        (slice_cpu_us >= slice_cpu_start_us ? (slice_cpu_us - slice_cpu_start_us) : 0);
    ++st.cycle_slices;
    inc_gc_slices_total_.fetch_add(1, std::memory_order_relaxed);
    if (out_cycle_done) {
        out_cycle_gc_us = st.cycle_gc_us;
        // Issue #6025: idle hotness decay advances on completed GC cycles.
        hotness::table().note_gc_cycle();
    }
    return true;
}

void Evaluator::abandon_file_heap_freelists() {
    inc_gc_abort();
    std::scoped_lock lock(alloc_storage_lock_);
    drain_all_pair_tlabs_locked();
    pair_reuse_freelist_.clear();
    pairs_.clear_all_freelist();
    vector_reuse_freelist_.clear();
    vector_on_freelist_.clear();
    cell_reuse_eval_.clear();
    cells_.clear_all_freelist();
    tw_cell_freelist_at_sweep_.store(0, std::memory_order_relaxed);
    tw_cell_pressure_due_.store(false, std::memory_order_relaxed);
    cell_tlab_epoch_.fetch_add(1, std::memory_order_release);
}

void Evaluator::abandon_vector_reuse_freelist() {
    inc_gc_abort();
    std::scoped_lock lock(alloc_storage_lock_);
    vector_reuse_freelist_.clear();
    vector_on_freelist_.clear();
}

void Evaluator::note_file_heap_truncated(std::size_t pairs_n, std::size_t cells_n) {
    inc_gc_abort();
    std::scoped_lock lock(alloc_storage_lock_);
    drain_all_pair_tlabs_locked();
    pairs_.clear_freelist_from(pairs_n);
    pair_workspace_reachable_.clear_from(pairs_n);
    pairs_.clear_owners_from(pairs_n);
    std::erase_if(pair_reuse_freelist_, [pairs_n](std::size_t id) { return id >= pairs_n; });
    cells_.clear_freelist_from(cells_n);
    std::erase_if(cell_reuse_eval_, [cells_n](std::size_t id) { return id >= cells_n; });
    tw_cell_freelist_at_sweep_.store(0, std::memory_order_relaxed);
    tw_cell_pressure_due_.store(false, std::memory_order_relaxed);
    cell_tlab_epoch_.fetch_add(1, std::memory_order_release);
}

// Issue #5781 / #5740: native car/cdr of an interpreter pair. PairHeap blocks
// never reallocate, so in-range reads without production tenant stamps run
// lock-free.
extern "C" void aura_set_eval_pair_field_fn(int (*fn)(std::uint64_t, int, std::int64_t*)) noexcept;
extern "C" std::int64_t aura_alloc_string_len(const char* bytes, std::size_t len);

// Issue #6070 follow-up: a native JIT body reading an evaluator pair (e.g.
// `(car r)` over an interpreter list) receives the field in the JIT value
// model. Evaluator strings carry an evaluator-heap index, so re-mint them in
// the JIT string pool before handing them to JIT instructions/primitives.
static std::int64_t eval_pair_field_for_jit(Evaluator* ev, std::int64_t raw) {
    if (ev == nullptr || !types::is_string(types::EvalValue{raw}))
        return raw;
    const auto sidx = static_cast<std::size_t>(types::as_string_idx(types::EvalValue{raw}));
    auto& sh = ev->primitives().string_heap();
    if (sidx >= sh.size())
        return aura_alloc_string_len("", 0);
    const auto text = sh.view_at(sidx);
    return aura_alloc_string_len(text.data(), text.size());
}

extern "C" int aura_eval_pair_field(std::uint64_t id, int want_car, std::int64_t* out) {
    if (out == nullptr || id >= aura_pair_jit_base())
        return 0;
    auto* ev = Evaluator::get_query_evaluator();
    if (ev == nullptr)
        return 0;
    auto& pairs = ev->pairs();
    if (id < pairs.size() && !ev->tenant_stamps_observable()) {
        const auto raw = want_car ? pairs.load_car_relaxed(static_cast<std::size_t>(id)).val
                                  : pairs.load_cdr_relaxed(static_cast<std::size_t>(id)).val;
        *out = eval_pair_field_for_jit(ev, raw);
        return 1;
    }
    std::int64_t raw = 0;
    {
        std::scoped_lock lock(ev->alloc_storage_lock_);
        if (id >= pairs.size())
            return 0;
        if (!ev->inrange_slot_tenant_allows(static_cast<std::size_t>(id), /*vector_heap=*/false,
                                            /*required_effects=*/0, want_car ? "car" : "cdr"))
            return 0;
        raw = want_car ? pairs.load_car_relaxed(static_cast<std::size_t>(id)).val
                       : pairs.load_cdr_relaxed(static_cast<std::size_t>(id)).val;
    }
    *out = eval_pair_field_for_jit(ev, raw);
    return 1;
}

namespace {
    struct EvalPairFieldInstall {
        EvalPairFieldInstall() noexcept { aura_set_eval_pair_field_fn(&aura_eval_pair_field); }
    };
    const EvalPairFieldInstall g_eval_pair_field_install{};
} // namespace

// Issue #6163: PairTlab fast-path lockless drain contract.
//
// mint_pair's owner-thread fast path bumps cur_id / pops free_buf directly and
// never takes PairTlabNode::busy; drain_all_pair_tlabs_locked therefore runs
// only where no owner thread can be inside that fast path. Audited callsites:
//  - reclaim_file_mode_unreachable / reclaim_tw_unreachable: tree/IR reclaim
//    holds the TwStw epoch or aura_host_gc_begin + sweep gate, so mutator
//    bodies are parked before the alloc lock and this drain.
//  - reclaim_tw_step_incremental (cycle start and pair sweep): whole slice is
//    inside TwStw; inc_gc_starting_ additionally blocks refill until active
//    switch.
//  - gc-heap-reset! / abandon_file_heap_freelists / Evaluator::reset /
//    destructor: caller has exclusive workspace/heap locks or is quiescent
//    teardown; destructive GC refuses inside a fiber and fiber bodies are
//    joined before teardown.
//  - restore_panic_checkpoint / note_file_heap_truncated: panic recovery holds
//    destructive GC defer and runs with the faulting evaluation stopped; the
//    truncate is the same quiescent point as the pre-#6163 lock-protected path.
// pair_tlab_epoch_ is advanced before any reset; the fast path acquire-loads
// it on every allocation, so a resumed owner discards its stale cached slice.
void Evaluator::drain_all_pair_tlabs_locked() noexcept {
    const auto next_epoch = pair_tlab_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    contract_assert(pair_tlab_epoch_.load(std::memory_order_relaxed) == next_epoch);
    const auto voidv = types::make_void();
    const auto cur_size = pairs_.size();
    pair_tlab_registry_.drain_all(
        next_epoch,
        [&](std::size_t slot_id) {
            if (slot_id >= cur_size)
                return;
            // Prefetched TLAB free_buf slots keep their freelist bit (and
            // under ASan, stay poisoned) until consumed; only unconsumed bump
            // slots need voiding and freelist marking/poisoning here.
            if (!pairs_.slot_on_freelist(slot_id)) {
                (void)pairs_.store_slot(PairSlotId::from_size(slot_id), Pair{voidv, voidv});
                pairs_.set_slot_freelist(slot_id);
            }
            pair_workspace_reachable_.clear(slot_id);
            pairs_.set_owner(slot_id, 0);
            pair_reuse_freelist_.push_back(slot_id);
        },
        [&](std::size_t alloc_count, std::size_t hit_count) {
            if (alloc_count > 0) {
                file_heap_allocs_since_reclaim_.fetch_add(static_cast<std::uint32_t>(alloc_count),
                                                          std::memory_order_relaxed);
                file_heap_bytes_since_reclaim_.fetch_add(sizeof(Pair) * alloc_count,
                                                         std::memory_order_relaxed);
            }
            if (hit_count > 0)
                gc_tlab_hits_total_.fetch_add(hit_count, std::memory_order_relaxed);
        });
}

// Issue #5924: the error-cause store is append-only for address stability,
// so dead causes are reclaimed through a free list. Only a full mark proves
// a slot dead: a sticky minor cycle skips old pairs and may not reach an
// error value stored only inside one.
std::uint64_t Evaluator::primitive_error_reused_total() const {
    std::scoped_lock lock(primitives_detail::primitive_error_store_mutex());
    return primitive_error_state_ ? primitive_error_state_->reused_total : 0;
}

std::vector<std::uint8_t> Evaluator::primitive_error_free_snapshot(std::size_t& n) const {
    std::scoped_lock lock(primitives_detail::primitive_error_store_mutex());
    n = error_values_.size();
    std::vector<std::uint8_t> flags(n, 0);
    if (!primitive_error_state_)
        return flags;
    const auto& source = primitive_error_state_->free_flag;
    const std::size_t copy = std::min(n, source.size());
    for (std::size_t i = 0; i < copy; ++i)
        flags[i] = source[i];
    return flags;
}

std::size_t Evaluator::sweep_primitive_error_store(const GcMarkArray& seen, std::size_t n,
                                                   const std::vector<std::uint8_t>& free_at_mark) {
    std::scoped_lock lock(primitives_detail::primitive_error_store_mutex());
    if (!primitive_error_state_)
        return 0;
    auto& state = *primitive_error_state_;
    if (state.free_flag.size() < error_values_.size())
        state.free_flag.resize(error_values_.size(), 0);
    const auto voidv = types::make_void();
    const std::size_t limit = std::min({n, error_values_.size(), seen.size()});
    std::size_t freed = 0;
    for (std::size_t i = 1; i < limit; ++i) {
        if (seen.is_live(i))
            continue;
        if (i < free_at_mark.size() && free_at_mark[i])
            continue;
        if (state.free_flag[i])
            continue;
        error_values_[i] = voidv;
        state.free_flag[i] = 1;
        state.freelist.push_back(static_cast<std::uint32_t>(i));
        if (i < error_locations_.size())
            error_locations_[i] = {};
        if (i < error_kind_marks_.size())
            error_kind_marks_[i] = kErrorKindUnset;
        ++freed;
    }
    if (freed > 0)
        state.reclaim_armed = false;
    return freed;
}

std::size_t Evaluator::mint_pair(types::EvalValue car, types::EvalValue cdr, bool check_quota) {
    auto* req_frame = aura::req_arena::current_frame();
    const bool pace_shared = (req_frame == nullptr || req_frame->fiber_private);
    const std::uint64_t owner_id = req_frame != nullptr ? req_frame->id : 0;

    // Issue #5740: per-thread 256-slot PairTlab lock-free bump / freelist-batch
    // fast path over stable-block PairHeap + PairOwnerHeap. Takes
    // alloc_storage_lock_ only once every 256 pairs on refill.
    if (gc_tlab_enabled_5740() && !inc_gc_starting_.load(std::memory_order_relaxed) &&
        (!check_quota || !prim_heap_quota_pairs_active())) {
        PairTlabNode* tlab = tls_pair_tlab_5740.get_fast(this, instance_id_, pair_tlab_registry_);
        AURA_HOT_CONTRACT(tlab != nullptr);
        const bool tlab_stamps = tenant_stamps_observable();
        const auto tlab_want_stamp = tlab_stamps ? capability_tenant_id_ + 1 : 0;
        // Issue #6163: the owner thread fast path bumps/freelist-pops without
        // taking PairTlabNode::busy. drain_all_pair_tlabs_locked runs at
        // mutator-quiescent points (TW/IR STW or destructive reset/teardown
        // with exclusive workspace/heap locks) and advances pair_tlab_epoch_;
        // the epoch check below invalidates any cached slice after a drain.
        if (!tlab->detached.load(std::memory_order_relaxed)) {
            const auto cur_epoch = pair_tlab_epoch_.load(std::memory_order_acquire);
            if (tlab->epoch == cur_epoch &&
                (!tlab_stamps || tlab->tenant_stamp == tlab_want_stamp)) {
                if (tlab->free_n > 0) {
                    const std::size_t id = tlab->free_buf[--tlab->free_n];
                    pairs_.clear_slot_freelist(id);
                    (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{car, cdr});
                    pairs_.set_owner(id, owner_id);
                    if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
                        inc_gc_note_pair_reuse(id);
                    if (pace_shared)
                        ++tlab->pending_shared_allocs;
                    ++tlab->pending_tlab_hits;
                    if (req_frame != nullptr) {
                        req_frame->push_slot(req_frame->pairs_head, id);
                        req_frame->note_alloc(sizeof(Pair));
                    }
                    aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Pair, sizeof(Pair));
                    return id;
                }
                if (tlab->cur_id < tlab->end_id) {
                    const std::size_t id = tlab->cur_id++;
                    const std::size_t offset = id & PairHeap::kBlockMask;
                    tlab->block_base[offset].car = car;
                    tlab->block_base[offset].cdr = cdr;
                    if (tlab->owner_block != nullptr)
                        tlab->owner_block[offset].store(owner_id, std::memory_order_relaxed);
                    if (pace_shared)
                        ++tlab->pending_shared_allocs;
                    ++tlab->pending_tlab_hits;
                    if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
                        inc_gc_note_pair_reuse(id);
                    if (req_frame != nullptr) {
                        req_frame->push_slot(req_frame->pairs_head, id);
                        req_frame->note_alloc(sizeof(Pair));
                    }
                    aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Pair, sizeof(Pair));
                    return id;
                }
            }
            // Refill TLAB under alloc_storage_lock_ (once per 256 pairs).
            // The node is owner-only on the fast path; the refill shares only
            // the alloc_storage_lock_ and refreshes the epoch for later drains.
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (!inc_gc_starting_.load(std::memory_order_relaxed) &&
                    (!check_quota || !prim_heap_quota_pairs_active())) {
                    if (!tlab->detached.load(std::memory_order_relaxed)) {
                        const bool refill_stamps = tenant_stamps_observable();
                        const auto refill_stamp = refill_stamps ? capability_tenant_id_ + 1 : 0;
                        if (refill_stamps && tlab->tenant_stamp != refill_stamp) {
                            if (pair_slot_tenants_.size() < pairs_.size())
                                pair_slot_tenants_.resize(pairs_.size(), 0);
                            for (std::size_t i = tlab->cur_id; i < tlab->end_id; ++i)
                                pair_slot_tenants_[i] = refill_stamp;
                            for (std::size_t i = 0; i < tlab->free_n; ++i) {
                                const auto fid = tlab->free_buf[i];
                                if (fid < pair_slot_tenants_.size())
                                    pair_slot_tenants_[fid] = refill_stamp;
                            }
                        }
                        tlab->tenant_stamp = refill_stamp;
                        if (tlab->pending_shared_allocs > 0) {
                            file_heap_allocs_since_reclaim_.fetch_add(
                                static_cast<std::uint32_t>(tlab->pending_shared_allocs),
                                std::memory_order_relaxed);
                            file_heap_bytes_since_reclaim_.fetch_add(
                                sizeof(Pair) * tlab->pending_shared_allocs,
                                std::memory_order_relaxed);
                            tlab->pending_shared_allocs = 0;
                        }
                        if (tlab->pending_tlab_hits > 0) {
                            gc_tlab_hits_total_.fetch_add(tlab->pending_tlab_hits,
                                                          std::memory_order_relaxed);
                            tlab->pending_tlab_hits = 0;
                        }
                        const auto ref_epoch = pair_tlab_epoch_.load(std::memory_order_acquire);
                        tlab->epoch = ref_epoch;
                        // Batch-pop up to 256 non-JIT-mirrored freelist ids first.
                        std::size_t popped = 0;
                        bool mirror_blocked = false;
                        const std::size_t cur_pairs_n = pairs_.size();
                        while (popped < PairTlabNode::kBatchSize && !pair_reuse_freelist_.empty()) {
                            const auto fid = pair_reuse_freelist_.back();
                            if (fid < cur_pairs_n && fid < g_pair_slots.size() &&
                                g_pair_slots[fid] != nullptr) {
                                // A mirrored slot cannot ride the bump slice
                                // (the batch writes slice_blk directly, so the
                                // mirror would go stale). Do not grow the heap
                                // around it: fall through to the slow path,
                                // which pops this id and refreshes the mirror.
                                // Reserving a fresh slice here left every
                                // mirrored id on the freelist forever once the
                                // churn was JIT-ed (the #5722 4 h pair cap).
                                mirror_blocked = true;
                                break;
                            }
                            pair_reuse_freelist_.pop_back();
                            if (fid >= cur_pairs_n)
                                continue;
                            // Keep pair_on_freelist_ set while the slot sits
                            // in free_buf; sweep must not reclaim it before
                            // the TLAB writes and shades it. Consume clears it.
                            pair_workspace_reachable_.clear(fid);
                            if (sticky_eval_enabled()) [[unlikely]]
                                sticky_pair_young_blocks_.mark_dirty(fid);
                            if (refill_stamps) {
                                if (pair_slot_tenants_.size() <= fid)
                                    pair_slot_tenants_.resize(fid + 1, 0);
                                pair_slot_tenants_[fid] = refill_stamp;
                            }
                            tlab->free_buf[popped++] = fid;
                        }
                        tlab->free_n = popped;
                        if (popped > 0) {
                            gc_tlab_refills_total_.fetch_add(1, std::memory_order_relaxed);
                            const std::size_t id = tlab->free_buf[--tlab->free_n];
                            pairs_.clear_slot_freelist(id);
                            (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{car, cdr});
                            pairs_.set_owner(id, owner_id);
                            if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
                                inc_gc_note_pair_reuse(id);
                            if (pace_shared)
                                ++tlab->pending_shared_allocs;
                            ++tlab->pending_tlab_hits;
                            if (req_frame != nullptr) {
                                req_frame->push_slot(req_frame->pairs_head, id);
                                req_frame->note_alloc(sizeof(Pair));
                            }
                            aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Pair,
                                                         sizeof(Pair));
                            return id;
                        }
                        // Otherwise reserve a fresh 256-slot contiguous bump
                        // slice — but only when no mirrored id stopped the
                        // batch above; that id is left for the slow path.
                        if (!mirror_blocked) {
                            std::size_t slice_begin = 0;
                            std::size_t slice_end = 0;
                            Pair* slice_blk = nullptr;
                            if (pairs_.reserve_tlab_range(PairTlabNode::kBatchSize, slice_begin,
                                                          slice_end, slice_blk)) {
                                if (sticky_eval_enabled()) [[unlikely]]
                                    sticky_pair_young_blocks_.mark_dirty(slice_begin);
                                (void)prim_heap_quota_allow(PrimHeapDim::Pairs, slice_end);
                                std::atomic<std::uint64_t>* owner_blk =
                                    pairs_.ensure_block_for(slice_begin);
                                pairs_.note_range_bound(slice_end);
                                if (refill_stamps) {
                                    if (pair_slot_tenants_.size() < slice_end)
                                        pair_slot_tenants_.resize(slice_end, 0);
                                    for (std::size_t i = slice_begin; i < slice_end; ++i)
                                        pair_slot_tenants_[i] = refill_stamp;
                                }
                                tlab->block_base = slice_blk;
                                tlab->owner_block = owner_blk;
                                tlab->cur_id = slice_begin + 1;
                                tlab->end_id = slice_end;
                                gc_tlab_refills_total_.fetch_add(1, std::memory_order_relaxed);
                                const std::size_t id = slice_begin;
                                const std::size_t offset = id & PairHeap::kBlockMask;
                                slice_blk[offset].car = car;
                                slice_blk[offset].cdr = cdr;
                                if (owner_blk != nullptr)
                                    owner_blk[offset].store(owner_id, std::memory_order_relaxed);
                                if (pace_shared)
                                    ++tlab->pending_shared_allocs;
                                ++tlab->pending_tlab_hits;
                                if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
                                    inc_gc_note_pair_reuse(id);
                                if (req_frame != nullptr) {
                                    req_frame->push_slot(req_frame->pairs_head, id);
                                    req_frame->note_alloc(sizeof(Pair));
                                }
                                aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Pair,
                                                             sizeof(Pair));
                                return id;
                            }
                        }
                    }
                }
            }
        }
    }

    std::scoped_lock lock(alloc_storage_lock_);
    // Issue #5761: a fiber-private frame is long-lived; its mints still pace
    // the shared collector (env frames and other untagged garbage need it).
    if (pace_shared) {
        ++file_heap_allocs_since_reclaim_;
        file_heap_bytes_since_reclaim_.fetch_add(sizeof(Pair), std::memory_order_relaxed);
    }
    aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Pair, sizeof(Pair));
    auto finish_pair_owner = [&](std::size_t id) {
        if (sticky_eval_enabled()) [[unlikely]]
            sticky_pair_young_blocks_.mark_dirty(id);
        pairs_.set_owner(id, owner_id);
        if (req_frame) {
            req_frame->push_slot(req_frame->pairs_head, id);
            req_frame->note_alloc(sizeof(Pair));
        }
    };
    while (!pair_reuse_freelist_.empty()) {
        const auto id = pair_reuse_freelist_.back();
        pair_reuse_freelist_.pop_back();
        if (id >= pairs_.size())
            continue;
        pairs_.clear_slot_freelist(id);
        (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{car, cdr});
        if (id < g_pair_slots.size() && g_pair_slots[id]) {
            g_pair_slots[id]->car = car.val;
            g_pair_slots[id]->cdr = cdr.val;
        }
        clear_pair_workspace_bit(id);
        note_inrange_pair_mint(id);
        if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
            inc_gc_note_pair_reuse(id);
        finish_pair_owner(id);
        return id;
    }
    if (check_quota && !prim_heap_quota_allow(PrimHeapDim::Pairs, pairs_.size() + 1))
        return kFileHeapMintDenied;
    const auto id = pairs_.size();
    const std::size_t old_cap = pairs_.capacity();
    if (id == old_cap) {
        const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
        const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
        pairs_.push_back({car, cdr});
        aura::gc_trace::record_grow_if_over_1ms("pairs", "mint_pair", t0_us, w0_ms, old_cap,
                                                pairs_.capacity());
    } else {
        pairs_.push_back({car, cdr});
    }
    pairs_.clear_slot_freelist(id);
    clear_pair_workspace_bit(id);
    note_inrange_pair_mint(id);
    if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
        inc_gc_note_pair_reuse(id);
    finish_pair_owner(id);
    return id;
}

std::optional<types::EvalValue> Evaluator::mint_pair_run(std::span<const types::EvalValue> items,
                                                         types::EvalValue tail, bool check_quota) {
    const std::size_t n = items.size();
    if (n == 0)
        return tail;
    std::scoped_lock lock(alloc_storage_lock_);
    auto* req_frame = aura::req_arena::current_frame();
    if (req_frame == nullptr || req_frame->fiber_private) {
        file_heap_allocs_since_reclaim_ += n;
        file_heap_bytes_since_reclaim_.fetch_add(sizeof(Pair) * n, std::memory_order_relaxed);
    }
    aura::perf_obs::record_alloc_n(aura::perf_obs::AllocType::Pair, sizeof(Pair), n);
    auto finish_pair_owner = [&](std::size_t id) {
        if (sticky_eval_enabled()) [[unlikely]]
            sticky_pair_young_blocks_.mark_dirty(id);
        pairs_.set_owner(id, req_frame ? req_frame->id : 0);
        if (req_frame) {
            req_frame->push_slot(req_frame->pairs_head, id);
            req_frame->note_alloc(sizeof(Pair));
        }
    };
    types::EvalValue out = tail;
    std::size_t i = n;
    // Freelist first, exactly as mint_pair takes it for each pair.
    while (i > 0 && !pair_reuse_freelist_.empty()) {
        const auto id = pair_reuse_freelist_.back();
        pair_reuse_freelist_.pop_back();
        if (id >= pairs_.size())
            continue;
        pairs_.clear_slot_freelist(id);
        const types::EvalValue car = items[i - 1];
        (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{car, out});
        if (id < g_pair_slots.size() && g_pair_slots[id]) {
            g_pair_slots[id]->car = car.val;
            g_pair_slots[id]->cdr = out.val;
        }
        clear_pair_workspace_bit(id);
        note_inrange_pair_mint(id);
        if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
            inc_gc_note_pair_reuse(id);
        finish_pair_owner(id);
        out = types::make_pair(id);
        --i;
    }
    if (i == 0)
        return out;
    // The rest grow pairs_. The quota is monotonic in the size, so one
    // probe at the final size admits the whole run; otherwise probe per
    // pair like mint_pair and stop at the first refusal.
    const bool whole_ok =
        !check_quota || prim_heap_quota_allow(PrimHeapDim::Pairs, pairs_.size() + i);
    const std::size_t need = pairs_.size() + i;
    if (whole_ok && pairs_.capacity() < need) {
        const std::size_t old_cap = pairs_.capacity();
        const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
        const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
        pairs_.reserve(need);
        aura::gc_trace::record_grow_if_over_1ms("pairs", "mint_pair_run", t0_us, w0_ms, old_cap,
                                                pairs_.capacity());
    }
    if (whole_ok) {
        const bool stamps = tenant_stamps_observable();
        if (stamps && pair_slot_tenants_.size() < need)
            pair_slot_tenants_.resize(need, 0);
        const auto stamp = capability_tenant_id_ + 1;
        for (; i > 0; --i) {
            const auto id = pairs_.size();
            pairs_.push_back({items[i - 1], out});
            pairs_.clear_slot_freelist(id);
            pair_workspace_reachable_.clear(id);
            if (sticky_eval_enabled()) [[unlikely]]
                sticky_pair_young_blocks_.mark_dirty(id);
            if (stamps)
                pair_slot_tenants_[id] = stamp;
            pairs_.set_owner(id, req_frame ? req_frame->id : 0);
            if (req_frame) {
                req_frame->push_slot(req_frame->pairs_head, id);
                req_frame->note_alloc(sizeof(Pair));
            }
            out = types::make_pair(id);
        }
        return out;
    }
    for (; i > 0; --i) {
        if (!prim_heap_quota_allow(PrimHeapDim::Pairs, pairs_.size() + 1))
            return std::nullopt;
        const auto id = pairs_.size();
        const std::size_t old_cap = pairs_.capacity();
        if (id == old_cap) {
            const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
            const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
            pairs_.push_back({items[i - 1], out});
            aura::gc_trace::record_grow_if_over_1ms("pairs", "mint_pair_run", t0_us, w0_ms, old_cap,
                                                    pairs_.capacity());
        } else {
            pairs_.push_back({items[i - 1], out});
        }
        pairs_.clear_slot_freelist(id);
        clear_pair_workspace_bit(id);
        note_inrange_pair_mint(id);
        finish_pair_owner(id);
        out = types::make_pair(id);
    }
    return out;
}

std::optional<std::vector<types::EvalValue>>
Evaluator::mint_pairs_shallow(std::span<const types::EvalValue> cars,
                              std::span<const types::EvalValue> cdrs) {
    if (cars.size() != cdrs.size())
        return std::nullopt;
    std::vector<types::EvalValue> out;
    out.reserve(cars.size());
    if (cars.empty())
        return out;
    std::scoped_lock lock(alloc_storage_lock_);
    auto* req_frame = aura::req_arena::current_frame();
    if (req_frame == nullptr || req_frame->fiber_private) {
        file_heap_allocs_since_reclaim_ += cars.size();
        file_heap_bytes_since_reclaim_.fetch_add(sizeof(Pair) * cars.size(),
                                                 std::memory_order_relaxed);
    }
    aura::perf_obs::record_alloc_n(aura::perf_obs::AllocType::Pair, sizeof(Pair), cars.size());
    const std::size_t need = pairs_.size() + cars.size();
    if (pairs_.capacity() < need) {
        const std::size_t old_cap = pairs_.capacity();
        const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
        const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
        pairs_.reserve(need);
        aura::gc_trace::record_grow_if_over_1ms("pairs", "mint_pairs_shallow", t0_us, w0_ms,
                                                old_cap, pairs_.capacity());
    }
    const bool stamps = tenant_stamps_observable();
    if (stamps && pair_slot_tenants_.size() < need)
        pair_slot_tenants_.resize(need, 0);
    const auto stamp = capability_tenant_id_ + 1;
    for (std::size_t i = 0; i < cars.size(); ++i) {
        const auto id = pairs_.size();
        pairs_.push_back({cars[i], cdrs[i]});
        pairs_.clear_slot_freelist(id);
        pair_workspace_reachable_.clear(id);
        if (sticky_eval_enabled()) [[unlikely]]
            sticky_pair_young_blocks_.mark_dirty(id);
        if (stamps)
            pair_slot_tenants_[id] = stamp;
        pairs_.set_owner(id, req_frame ? req_frame->id : 0);
        if (req_frame) {
            req_frame->push_slot(req_frame->pairs_head, id);
            req_frame->note_alloc(sizeof(Pair));
        }
        out.push_back(types::make_pair(id));
    }
    return out;
}

std::size_t Evaluator::mint_vector(std::vector<types::EvalValue> elems, bool check_quota) {
    std::scoped_lock lock(alloc_storage_lock_);
    note_sticky_young_vec_alloc();
    auto* req_frame = aura::req_arena::current_frame();
    const std::uint64_t vec_bytes =
        sizeof(std::vector<types::EvalValue>) + elems.size() * sizeof(types::EvalValue);
    // Issue #5761: a fiber-private frame is long-lived; its mints still pace
    // the shared collector (env frames and other untagged garbage need it).
    if (req_frame == nullptr || req_frame->fiber_private) {
        ++file_heap_allocs_since_reclaim_;
        file_heap_bytes_since_reclaim_.fetch_add(vec_bytes, std::memory_order_relaxed);
    }
    // Issue #5737: classify vector layout (NoPointers iff every element is a non-pointer imm).
    std::uint8_t vlayout = static_cast<std::uint8_t>(GcObjLayout::NoPointers);
    for (const auto& el : elems) {
        if (!gc_raw_is_no_pointer_imm(el.val)) {
            vlayout = static_cast<std::uint8_t>(GcObjLayout::Mixed);
            break;
        }
    }
    aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Vector, vec_bytes);
    auto finish_vec_owner = [&](std::size_t id) {
        if (vector_layout_.size() <= id)
            vector_layout_.resize(id + 1, static_cast<std::uint8_t>(GcObjLayout::Mixed));
        vector_layout_[id] = vlayout;
        if (vector_arena_owner_.size() <= id)
            vector_arena_owner_.resize(id + 1, 0);
        if (req_frame) {
            vector_arena_owner_[id] = req_frame->id;
            req_frame->push_slot(req_frame->vectors_head, id);
            req_frame->note_alloc(vec_bytes);
        } else {
            vector_arena_owner_[id] = 0;
        }
    };
    while (!vector_reuse_freelist_.empty()) {
        const auto id = vector_reuse_freelist_.back();
        vector_reuse_freelist_.pop_back();
        if (id >= vector_heap_.size())
            continue;
        if (id < vector_on_freelist_.size())
            vector_on_freelist_[id] = 0;
        vector_slot(VectorSlotId::from_size(id)).assign(elems.begin(), elems.end());
        clear_vector_workspace_bit(id);
        note_inrange_vector_mint(id);
        if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
            inc_gc_note_vec_reuse(id);
        finish_vec_owner(id);
        return id;
    }
    if (check_quota && !prim_heap_quota_allow(PrimHeapDim::Vectors, vector_heap_.size() + 1))
        return kFileHeapMintDenied;
    const auto id = vector_heap_.size();
    const std::size_t old_cap = vector_heap_.capacity();
    if (id == old_cap) {
        const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
        const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
        vector_heap_.emplace_back(elems.begin(), elems.end());
        aura::gc_trace::record_grow_if_over_1ms("vectors", "mint_vector", t0_us, w0_ms, old_cap,
                                                vector_heap_.capacity());
    } else {
        vector_heap_.emplace_back(elems.begin(), elems.end());
    }
    if (vector_on_freelist_.size() < vector_heap_.size())
        vector_on_freelist_.resize(vector_heap_.size(), 0);
    clear_vector_workspace_bit(id);
    note_inrange_vector_mint(id);
    finish_vec_owner(id);
    return id;
}

std::optional<types::EvalValue> Evaluator::mint_pair_rows(std::span<const types::EvalValue> cells,
                                                          std::size_t ncols, bool check_quota) {
    if (cells.empty() || ncols == 0)
        return types::make_void();
    const std::size_t nrows = cells.size() / ncols;
    const std::size_t total = nrows * ncols + nrows;
    std::scoped_lock lock(alloc_storage_lock_);
    // The quota is monotonic in the size. mint_pair reuses a freed pair
    // without a probe and probes size + 1 per append, so one probe at the
    // size the appends reach admits the batch exactly when the pair-by-pair
    // loop would. Stale freelist entries are skipped the same way mint1
    // skips them.
    std::size_t reusable = 0;
    for (auto it = pair_reuse_freelist_.rbegin();
         it != pair_reuse_freelist_.rend() && reusable < total; ++it) {
        if (*it < pairs_.size())
            ++reusable;
    }
    const std::size_t appended = total - reusable;
    if (check_quota && appended != 0 &&
        !prim_heap_quota_allow(PrimHeapDim::Pairs, pairs_.size() + appended))
        return std::nullopt;
    auto* req_frame = aura::req_arena::current_frame();
    if (req_frame == nullptr || req_frame->fiber_private) {
        file_heap_allocs_since_reclaim_ += total;
        file_heap_bytes_since_reclaim_.fetch_add(sizeof(Pair) * total, std::memory_order_relaxed);
    }
    aura::perf_obs::record_alloc_n(aura::perf_obs::AllocType::Pair, sizeof(Pair), total);
    const std::size_t need = pairs_.size() + appended;
    if (pairs_.capacity() < need) {
        const std::size_t old_cap = pairs_.capacity();
        const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
        const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
        pairs_.reserve(need);
        aura::gc_trace::record_grow_if_over_1ms("pairs", "mint_pair_rows", t0_us, w0_ms, old_cap,
                                                pairs_.capacity());
    }
    // Issue #5856: claim the append tail in ONE PairHeap lock instead of a
    // lock per pair. The guard holds the block lock across the fill and
    // publishes only at commit(), so no reader or marker sees a half-built
    // pair and no concurrent writer can take the range.
    std::optional<PairHeap::BulkAppend> bulk;
    if (appended != 0)
        bulk.emplace(pairs_.begin_bulk(appended));
    const std::size_t bulk_start = bulk ? bulk->begin() : 0;
    const std::size_t bulk_count = bulk ? bulk->size() : 0;
    std::size_t bulk_next = 0;
    Pair* bulk_entries = nullptr;
    std::size_t bulk_block_base = 0;
    const bool stamps = tenant_stamps_observable();
    if (stamps && pair_slot_tenants_.size() < need)
        pair_slot_tenants_.resize(need, 0);
    const auto stamp = capability_tenant_id_ + 1;
    const bool inc = inc_gc_active_.load(std::memory_order_relaxed);
    const std::uint64_t arena_id =
        req_frame != nullptr ? static_cast<std::uint64_t>(req_frame->id) : 0;
    // Issue #5856: the bulk tail is a fresh, unpublished range owned by one
    // request frame. Clear its GC bitmaps and stamp owners/stamps in one
    // pass instead of per pair.
    if (bulk_count != 0) {
        // Issue #5856 stage 11: the bulk range is the fresh tail above
        // pairs_.size(); blocks are zero-initialized and every shrink path
        // clears the dropped tail (trim_pair_tail_after_reclaim,
        // panic restore, gc-heap). Clearing it again per batch cost ~225
        // Ir/row on the 10k x 8 pg benchmark.
        pairs_.set_range(bulk_start, bulk_count, arena_id);
        if (sticky_eval_enabled()) [[unlikely]] {
            const std::size_t blk_beg = bulk_start >> 12;
            const std::size_t blk_end = (bulk_start + bulk_count - 1) >> 12;
            for (std::size_t blk = blk_beg; blk <= blk_end; ++blk)
                sticky_pair_young_blocks_.mark_dirty(blk << 12);
        }
        if (stamps)
            std::fill_n(pair_slot_tenants_.begin() + static_cast<std::ptrdiff_t>(bulk_start),
                        bulk_count, stamp);
    }
    std::vector<std::size_t> reused; // freed pairs taken while a cycle runs
    // Issue #5856 stage 11: no valid reuse slot and the whole batch fits the
    // fresh tail. Fill the rows directly instead of calling mint1 per pair:
    // no freelist probe, no finish() call, no per-pair bulk cursor check.
    if (reusable == 0 && bulk && bulk_count == total) {
        if (!pair_reuse_freelist_.empty())
            pair_reuse_freelist_.clear(); // every entry was stale
        std::size_t next = 0;
        std::size_t block_base = ~std::size_t{0};
        Pair* entries = nullptr;
        auto fill = [&](types::EvalValue car, types::EvalValue cdr) -> types::EvalValue {
            const std::size_t id = bulk_start + next++;
            if (entries == nullptr || id - block_base >= PairHeap::kBlockSize) {
                block_base = id & ~(PairHeap::kBlockSize - 1);
                entries = bulk->entries_at(id);
            }
            if (entries != nullptr)
                entries[id & PairHeap::kBlockMask] = Pair{car, cdr};
            else
                (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{car, cdr});
            return types::make_pair(id);
        };
        types::EvalValue out = types::make_void();
        for (std::size_t r = nrows; r-- > 0;) {
            types::EvalValue row = types::make_void();
            const std::size_t base = r * ncols;
            for (std::size_t c = ncols; c-- > 0;)
                row = fill(cells[base + c], row);
            out = fill(row, out);
        }
        if (req_frame != nullptr) {
            req_frame->push_slot_range(req_frame->pairs_head, bulk_start, bulk_count);
            req_frame->note_alloc_n(sizeof(Pair), bulk_count);
        }
        bulk->commit();
        inc_gc_note_pair_reuse_n(reused); // empty
        return out;
    }
    // what mint_pair does for one pair, with the gates read once (they
    // cannot change while alloc_storage_lock_ is held)
    auto finish = [&](std::size_t id, bool bulk_slot) {
        if (!bulk_slot) {
            if (sticky_eval_enabled()) [[unlikely]]
                sticky_pair_young_blocks_.mark_dirty(id);
            pair_workspace_reachable_.clear(id);
            pairs_.set_owner(id, arena_id);
            if (stamps)
                pair_slot_tenants_[id] = stamp;
        }
        if (!bulk_slot && req_frame != nullptr) {
            req_frame->push_slot(req_frame->pairs_head, id);
            req_frame->note_alloc(sizeof(Pair));
        }
    };
    auto mint1 = [&](types::EvalValue car, types::EvalValue cdr) -> types::EvalValue {
        while (!pair_reuse_freelist_.empty()) {
            const auto id = pair_reuse_freelist_.back();
            pair_reuse_freelist_.pop_back();
            if (id >= pairs_.size())
                continue;
            pairs_.clear_slot_freelist(id);
            (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{car, cdr});
            if (id < g_pair_slots.size() && g_pair_slots[id]) {
                g_pair_slots[id]->car = car.val;
                g_pair_slots[id]->cdr = cdr.val;
            }
            if (inc) [[unlikely]]
                reused.push_back(id);
            finish(id, false);
            return types::make_pair(id);
        }
        std::size_t id = 0;
        if (bulk_next < bulk_count) {
            id = bulk_start + bulk_next++;
            if (bulk_entries == nullptr || id - bulk_block_base >= PairHeap::kBlockSize) {
                bulk_block_base = id & ~(PairHeap::kBlockSize - 1);
                bulk_entries = bulk->entries_at(id);
            }
            if (bulk_entries != nullptr)
                bulk_entries[id & PairHeap::kBlockMask] = Pair{car, cdr};
            else
                (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{car, cdr});
            finish(id, true);
            return types::make_pair(id);
        }
        id = pairs_.size();
        pairs_.push_back({car, cdr});
        pairs_.clear_slot_freelist(id);
        finish(id, false);
        return types::make_pair(id);
    };
    types::EvalValue out = types::make_void();
    for (std::size_t r = nrows; r-- > 0;) {
        types::EvalValue row = types::make_void();
        for (std::size_t c = ncols; c-- > 0;)
            row = mint1(cells[r * ncols + c], row);
        out = mint1(row, out);
    }
    if (bulk_count != 0 && req_frame != nullptr) {
        req_frame->push_slot_range(req_frame->pairs_head, bulk_start, bulk_count);
        req_frame->note_alloc_n(sizeof(Pair), bulk_count);
    }
    if (bulk)
        bulk->commit();               // one release publishes the batch
    inc_gc_note_pair_reuse_n(reused); // still under alloc_storage_lock_
    return out;
}

bool Evaluator::mint_vectors_bulk(std::span<const std::span<const types::EvalValue>> items,
                                  std::span<std::size_t> ids, bool check_quota) {
    if (items.empty())
        return true;
    std::scoped_lock lock(alloc_storage_lock_);
    note_sticky_young_vec_alloc();
    const std::size_t n = items.size();
    if (check_quota && !prim_heap_quota_allow(PrimHeapDim::Vectors, vector_heap_.size() + n))
        return false;
    auto* req_frame = aura::req_arena::current_frame();
    std::uint64_t bytes = 0;
    for (const auto& it : items)
        bytes += sizeof(std::vector<types::EvalValue>) + it.size() * sizeof(types::EvalValue);
    if (req_frame == nullptr || req_frame->fiber_private) {
        file_heap_allocs_since_reclaim_ += n;
        file_heap_bytes_since_reclaim_.fetch_add(bytes, std::memory_order_relaxed);
    }
    aura::perf_obs::record_alloc_n(aura::perf_obs::AllocType::Vector,
                                   bytes / static_cast<std::uint64_t>(n), n);
    const std::size_t need = vector_heap_.size() + n;
    if (vector_heap_.capacity() < need) {
        const std::size_t old_cap = vector_heap_.capacity();
        const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
        const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
        vector_heap_.reserve(std::max(need, old_cap * 2));
        aura::gc_trace::record_grow_if_over_1ms("vectors", "mint_vectors_bulk", t0_us, w0_ms,
                                                old_cap, vector_heap_.capacity());
    }
    if (vector_on_freelist_.size() < need)
        vector_on_freelist_.resize(need, 0);
    if (vector_workspace_reachable_.size() < need)
        vector_workspace_reachable_.resize(need, 0);
    if (vector_layout_.size() < need)
        vector_layout_.resize(need, static_cast<std::uint8_t>(GcObjLayout::Mixed));
    if (vector_arena_owner_.size() < need)
        vector_arena_owner_.resize(need, 0);
    const bool stamps = tenant_stamps_observable();
    if (stamps && vector_slot_tenants_.size() < need)
        vector_slot_tenants_.resize(need, 0);
    const auto stamp = capability_tenant_id_ + 1;
    const bool inc = inc_gc_active_.load(std::memory_order_relaxed);
    const std::uint64_t arena_id =
        req_frame != nullptr ? static_cast<std::uint64_t>(req_frame->id) : 0;
    // Issue #5856: the common fresh batch has no reuse candidates. Claim the
    // whole tail and batch the side-table writes/roots instead of running
    // the per-vector bookkeeping n times.
    if (vector_reuse_freelist_.empty()) {
        const std::size_t start = vector_heap_.size();
        const std::size_t end = start + n;
        // Issue #5856 stage 11: construct each SmallVector in place from the
        // batch instead of default-constructing the tail with resize() and
        // then overwriting it with assign().
        vector_heap_.reserve(end);
        std::fill(vector_on_freelist_.begin() + static_cast<std::ptrdiff_t>(start),
                  vector_on_freelist_.begin() + static_cast<std::ptrdiff_t>(end), 0);
        std::fill(vector_workspace_reachable_.begin() + static_cast<std::ptrdiff_t>(start),
                  vector_workspace_reachable_.begin() + static_cast<std::ptrdiff_t>(end), 0);
        if (stamps)
            std::fill(vector_slot_tenants_.begin() + static_cast<std::ptrdiff_t>(start),
                      vector_slot_tenants_.begin() + static_cast<std::ptrdiff_t>(end), stamp);
        std::fill(vector_arena_owner_.begin() + static_cast<std::ptrdiff_t>(start),
                  vector_arena_owner_.begin() + static_cast<std::ptrdiff_t>(end), arena_id);
        std::uint64_t frame_bytes = 0;
        for (std::size_t k = 0; k < n; ++k) {
            const auto elems = items[k];
            auto vlayout = static_cast<std::uint8_t>(GcObjLayout::NoPointers);
            for (const auto& el : elems) {
                if (!gc_raw_is_no_pointer_imm(el.val)) {
                    vlayout = static_cast<std::uint8_t>(GcObjLayout::Mixed);
                    break;
                }
            }
            const std::size_t id = start + k;
            vector_heap_.emplace_back(elems.begin(), elems.end());
            vector_layout_[id] = vlayout;
            ids[k] = id;
            frame_bytes += sizeof(EvalVector) + elems.size() * sizeof(types::EvalValue);
        }
        if (req_frame != nullptr) {
            req_frame->push_slot_range(req_frame->vectors_head, start, n);
            req_frame->note_alloc_n(frame_bytes, n);
        }
        return true;
    }
    for (std::size_t k = 0; k < n; ++k) {
        const auto elems = items[k];
        // Issue #5737: NoPointers iff every element is a non-pointer imm.
        auto vlayout = static_cast<std::uint8_t>(GcObjLayout::NoPointers);
        for (const auto& el : elems) {
            if (!gc_raw_is_no_pointer_imm(el.val)) {
                vlayout = static_cast<std::uint8_t>(GcObjLayout::Mixed);
                break;
            }
        }
        std::size_t id = 0;
        bool reused = false;
        while (!vector_reuse_freelist_.empty()) {
            id = vector_reuse_freelist_.back();
            vector_reuse_freelist_.pop_back();
            if (id >= vector_heap_.size())
                continue;
            vector_slot(VectorSlotId::from_size(id)).assign(elems.begin(), elems.end());
            if (inc) [[unlikely]]
                inc_gc_note_vec_reuse(id);
            reused = true;
            break;
        }
        if (!reused) {
            id = vector_heap_.size();
            vector_heap_.emplace_back(elems.begin(), elems.end());
        }
        vector_on_freelist_[id] = 0;
        vector_workspace_reachable_[id] = 0;
        if (stamps)
            vector_slot_tenants_[id] = stamp;
        vector_layout_[id] = vlayout;
        vector_arena_owner_[id] = arena_id;
        if (req_frame != nullptr) {
            const std::uint64_t vb =
                sizeof(std::vector<types::EvalValue>) + elems.size() * sizeof(types::EvalValue);
            req_frame->push_slot(req_frame->vectors_head, id);
            req_frame->note_alloc(vb);
        }
        ids[k] = id;
    }
    return true;
}

std::size_t Evaluator::mint_vector_fill(std::size_t n, types::EvalValue init, bool check_quota) {
    std::scoped_lock lock(alloc_storage_lock_);
    note_sticky_young_vec_alloc();
    auto* req_frame = aura::req_arena::current_frame();
    const std::uint64_t vec_bytes =
        sizeof(std::vector<types::EvalValue>) + n * sizeof(types::EvalValue);
    // Issue #5761: a fiber-private frame is long-lived; its mints still pace
    // the shared collector (env frames and other untagged garbage need it).
    if (req_frame == nullptr || req_frame->fiber_private) {
        ++file_heap_allocs_since_reclaim_;
        file_heap_bytes_since_reclaim_.fetch_add(vec_bytes, std::memory_order_relaxed);
    }
    // Issue #5737: O(1) layout classification for uniform fill vectors.
    const std::uint8_t vlayout = gc_raw_is_no_pointer_imm(init.val)
                                     ? static_cast<std::uint8_t>(GcObjLayout::NoPointers)
                                     : static_cast<std::uint8_t>(GcObjLayout::Mixed);
    aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Vector, vec_bytes);
    auto finish_vec_owner = [&](std::size_t id) {
        if (vector_layout_.size() <= id)
            vector_layout_.resize(id + 1, static_cast<std::uint8_t>(GcObjLayout::Mixed));
        vector_layout_[id] = vlayout;
        if (vector_arena_owner_.size() <= id)
            vector_arena_owner_.resize(id + 1, 0);
        if (req_frame) {
            vector_arena_owner_[id] = req_frame->id;
            req_frame->push_slot(req_frame->vectors_head, id);
            req_frame->note_alloc(vec_bytes);
        } else {
            vector_arena_owner_[id] = 0;
        }
    };
    while (!vector_reuse_freelist_.empty()) {
        const auto id = vector_reuse_freelist_.back();
        vector_reuse_freelist_.pop_back();
        if (id >= vector_heap_.size())
            continue;
        if (id < vector_on_freelist_.size())
            vector_on_freelist_[id] = 0;
        vector_slot(VectorSlotId::from_size(id)).assign(n, init);
        clear_vector_workspace_bit(id);
        note_inrange_vector_mint(id);
        if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
            inc_gc_note_vec_reuse(id);
        finish_vec_owner(id);
        return id;
    }
    if (check_quota && !prim_heap_quota_allow(PrimHeapDim::Vectors, vector_heap_.size() + 1))
        return kFileHeapMintDenied;
    const auto id = vector_heap_.size();
    const std::size_t old_cap = vector_heap_.capacity();
    if (id == old_cap) {
        const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
        const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
        vector_heap_.emplace_back(n, init);
        aura::gc_trace::record_grow_if_over_1ms("vectors", "mint_vector_fill", t0_us, w0_ms,
                                                old_cap, vector_heap_.capacity());
    } else {
        vector_heap_.emplace_back(n, init);
    }
    if (vector_on_freelist_.size() < vector_heap_.size())
        vector_on_freelist_.resize(vector_heap_.size(), 0);
    clear_vector_workspace_bit(id);
    note_inrange_vector_mint(id);
    finish_vec_owner(id);
    return id;
}

types::EvalValue Evaluator::mint_csv_table(std::string_view text) {
    // RFC 4180, bytes not code points. A quote is special only at the start
    // of a field; "" inside quotes is one quote; CR, LF and CRLF end a
    // record outside quotes; a trailing terminator does not add an empty
    // record. Empty input is ().
    if (text.empty())
        return make_void();

    std::vector<std::size_t> sids;
    std::vector<std::uint32_t> row_ends;
    sids.reserve(text.size() / 2 + 1);
    row_ends.reserve(text.size() / 8 + 1);

    std::scoped_lock lock(alloc_storage_lock_);
    std::string cur;
    bool in_q = false;
    bool row = false;
    const auto push_field = [&]() {
        // Unique slot, not indexed: string-fill! mutates a slot in place,
        // so sharing one "a" across the column would alias (#5543).
        sids.push_back(static_cast<std::size_t>(string_heap_.mint_locked_bulk(std::move(cur))));
        cur.clear();
    };
    const auto end_record = [&]() {
        push_field();
        row_ends.push_back(static_cast<std::uint32_t>(sids.size()));
        in_q = false;
        row = false;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (in_q && c == '"') {
            if (i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) == '"') {
                cur.push_back('"');
                ++i;
                row = true;
            } else {
                in_q = false;
            }
        } else if (in_q) {
            cur.push_back(static_cast<char>(c));
        } else if (c == '"') {
            if (cur.empty()) {
                in_q = true;
                row = true;
            } else {
                cur.push_back('"');
            }
        } else if (c == ',') {
            push_field();
            row = true;
        } else if (c == '\n' || c == '\r') {
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
                ++i;
            end_record();
        } else {
            cur.push_back(static_cast<char>(c));
            row = true;
        }
    }
    if (row) {
        push_field();
        row_ends.push_back(static_cast<std::uint32_t>(sids.size()));
    }
    if (row_ends.empty())
        return make_void();

    std::uint32_t prev_end = 0;
    for (const auto end : row_ends) {
        if (end < prev_end || static_cast<std::size_t>(end) > sids.size())
            return make_void();
        prev_end = end;
    }

    // Issue #6006: register every bulk-minted string with the incremental
    // GC / request-arena owners unconditionally; tenant stamps are gated
    // inside note_inrange_string_mints.
    if (!sids.empty())
        note_sticky_young_string_alloc();
    note_inrange_string_mints(sids);

    const auto npairs = sids.size() + row_ends.size();
    if (pairs_.size() > std::numeric_limits<std::size_t>::max() - npairs)
        return make_void();
    const auto need = pairs_.size() + npairs;
    if (pairs_.capacity() < need)
        pairs_.reserve(need);
    file_heap_allocs_since_reclaim_.fetch_add(static_cast<std::uint32_t>(npairs),
                                              std::memory_order_relaxed);

    // Same slot rules as mint_pair, without taking the lock again.
    auto cons = [this](types::EvalValue car, types::EvalValue cdr) -> types::EvalValue {
        while (!pair_reuse_freelist_.empty()) {
            const auto id = pair_reuse_freelist_.back();
            pair_reuse_freelist_.pop_back();
            if (id >= pairs_.size())
                continue;
            pairs_.clear_slot_freelist(id);
            (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{car, cdr});
            if (id < g_pair_slots.size() && g_pair_slots[id]) {
                g_pair_slots[id]->car = car.val;
                g_pair_slots[id]->cdr = cdr.val;
            }
            clear_pair_workspace_bit(id);
            note_inrange_pair_mint(id);
            // Issue #6007: a reused arena-freed pair is live again mid-cycle;
            // mark it seen and shade its new car/cdr (SATB) like mint_pair.
            if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
                inc_gc_note_pair_reuse(id);
            if (sticky_eval_enabled()) [[unlikely]]
                sticky_pair_young_blocks_.mark_dirty(id);
            return make_pair(static_cast<std::uint64_t>(id));
        }
        const auto id = pairs_.size();
        pairs_.push_back({car, cdr});
        pairs_.clear_slot_freelist(id);
        clear_pair_workspace_bit(id);
        note_inrange_pair_mint(id);
        if (sticky_eval_enabled()) [[unlikely]]
            sticky_pair_young_blocks_.mark_dirty(id);
        return make_pair(static_cast<std::uint64_t>(id));
    };

    types::EvalValue result = make_void();
    for (std::size_t r = row_ends.size(); r-- > 0;) {
        const auto begin = r == 0 ? std::uint32_t{0} : row_ends[r - 1];
        const auto end = row_ends[r];
        types::EvalValue rowv = make_void();
        for (std::uint32_t i = end; i-- > begin;)
            rowv = cons(make_string(static_cast<std::uint64_t>(sids[i])), rowv);
        result = cons(rowv, result);
    }
    return result;
}

extern "C" std::size_t aura_jit_closure_env_snapshot(std::uint64_t cid,
                                                     std::int64_t** out_ptr) noexcept
    __attribute__((weak));

// ── Issue #5714: Request-level arena enter / escape promotion / bulk exit ──

aura::req_arena::RequestArenaFrame* Evaluator::enter_request_arena() noexcept {
    return aura::req_arena::push_frame();
}

aura::req_arena::RequestArenaFrame* Evaluator::enter_fiber_private_heap() noexcept {
    if (!aura::req_arena::fiber_private_heap_enabled())
        return nullptr;
    auto* frame = aura::req_arena::push_frame();
    if (frame != nullptr) {
        frame->fiber_private = true;
        frame->graduate_window = aura::req_arena::fiber_private_window();
        g_active_fiber_private_frames.fetch_add(1, std::memory_order_relaxed);
    }
    return frame;
}

// Issue #5761: graduation is a promotion without the walk. Every object in
// the frame's slot lists that still carries this frame's tag becomes an
// ordinary shared-heap object; the shared collector already marks through
// arena-owned objects, so nothing reachable loses its mark, and what is
// unreachable is now swept by the periodic GC instead of being held as live
// until the fiber exits. The allocation window is charged with the count so
// that GC sees the new shared objects.
std::uint64_t Evaluator::graduate_fiber_private_heap(aura::req_arena::RequestArenaFrame* frame) {
    if (frame == nullptr || !frame->fiber_private)
        return 0;
    const std::uint64_t fid = frame->id;
    std::uint64_t objs = 0;
    auto clear_tags = [fid, &objs](const aura::req_arena::SlotChunk* head,
                                   std::vector<std::uint64_t>& owner) {
        for (const auto* c = head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto id = static_cast<std::size_t>(c->ids[i]);
                if (id < owner.size() && owner[id] == fid) {
                    owner[id] = 0;
                    ++objs;
                }
            }
        }
    };
    {
        // Lock order: hash_tables_mtx_ before alloc_storage_lock_.
        std::scoped_lock hlock(hash_tables_mtx_);
        std::scoped_lock lock(alloc_storage_lock_);
        for (const auto* c = frame->pairs_head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto id = static_cast<std::size_t>(c->ids[i]);
                if (pairs_.owner_at(id) == fid) {
                    pairs_.set_owner(id, 0);
                    ++objs;
                }
            }
        }
        clear_tags(frame->vectors_head, vector_arena_owner_);
        for (const auto* c = frame->cells_head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto id = static_cast<std::size_t>(c->ids[i]);
                if (cells_.owner_at(id) == fid) {
                    cells_.set_owner(id, 0);
                    ++objs;
                }
            }
        }
        clear_tags(frame->strings_head, string_arena_owner_);
        clear_tags(frame->hashes_head, hash_arena_owner_);
        frame->cell_tlab_clear();
    }
    std::uint64_t closures = 0;
    for (const auto* c = frame->closures_head; c != nullptr; c = c->prev) {
        for (std::uint32_t i = 0; i < c->count; ++i) {
            const auto cid = static_cast<ClosureId>(c->ids[i]);
            auto& shard = closures_shards_[closures_shard_index(cid)];
            std::unique_lock<std::shared_mutex> wlock(shard.mu);
            auto it = shard.map.find(cid);
            if (it != shard.map.end() && it->second.arena_frame_id == fid) {
                it->second.arena_frame_id = 0;
                ++closures;
            }
        }
    }
    // Issue #5761: no charge here: a fiber-private mint already advanced the
    // shared allocation window when it happened (see mint_pair). However, a
    // graduated burst is a large one-time handoff: keep the next shared
    // reclaim window bounded instead of letting the previous cycle's
    // dead-slot high-water scale it up and avalanche memory growth.
    frame->finish_graduation(objs + closures);
    if (objs + closures != 0) {
        const auto cur = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
        const std::uint64_t window = cur + static_cast<std::uint64_t>(kReclaimTriggerFloor);
        const auto prev_alloc_trig = file_heap_allocs_trigger_.load(std::memory_order_relaxed);
        if (prev_alloc_trig > window) {
            file_heap_allocs_trigger_.store(window, std::memory_order_relaxed);
            const auto prev_cl_trig = tw_closure_allocs_trigger_.load(std::memory_order_relaxed);
            if (prev_cl_trig > window)
                tw_closure_allocs_trigger_.store(window, std::memory_order_relaxed);
        }
    }
    return objs + closures;
}

void Evaluator::arena_promote_value(const types::EvalValue& root, const char* site) {
    auto* frame = aura::req_arena::active_stack().raw_top();
    if (!frame)
        return;
    // Fast skip for immediates that cannot reference arena slots.
    if (types::is_int(root) || types::is_bool(root) || types::is_void(root) ||
        types::is_symbol(root) || types::is_keyword(root) || types::is_float(root) ||
        types::is_primitive(root))
        return;

    aura::req_arena::GlobalAllocGuard suppress_arena;
    const auto escape_site =
        aura::req_arena::escape_site_from_name(site ? std::string_view(site) : "other");

    std::vector<types::EvalValue> work;
    work.push_back(root);
    std::unordered_set<std::uint64_t> seen_pair;
    std::unordered_set<std::uint64_t> seen_vec;
    std::unordered_set<std::uint64_t> seen_hash;
    std::unordered_set<std::uint64_t> seen_closure;
    std::unordered_set<std::uint64_t> seen_cell;
    std::unordered_set<std::uint64_t> seen_err;
    std::unordered_set<std::uint32_t> seen_frame;

    std::uint64_t promoted_objs = 0;
    std::uint64_t promoted_bytes = 0;

    auto push_env_frame = [&](auto&& self, EnvId eid, int hops) -> void {
        if (hops > 64 || eid == NULL_ENV_ID || !is_valid_env_id(eid))
            return;
        if (!seen_frame.insert(static_cast<std::uint32_t>(eid)).second)
            return;
        std::vector<types::EvalValue> bound;
        EnvId parent = NULL_ENV_ID;
        {
            std::shared_lock<std::shared_mutex> lk(env_frame_shard_mu(env_frame_shard_index(eid)));
            if (!is_valid_env_id(eid))
                return;
            const EnvFrame& fr = env_frames_[eid];
            bound.reserve(fr.bindings_.size() + fr.bindings_symid_.size());
            for (const auto& b : fr.bindings_)
                bound.push_back(b.second);
            for (const auto& b : fr.bindings_symid_)
                bound.push_back(b.second);
            parent = fr.parent_id;
        }
        if (inc_gc_active_.load(std::memory_order_acquire) && inc_gc_ != nullptr) [[unlikely]] {
            std::scoped_lock lock(alloc_storage_lock_);
            inc_gc_note_frame_reuse(eid);
        }
        for (const auto& b : bound)
            work.push_back(b);
        self(self, parent, hops + 1);
    };

    for (std::size_t wi = 0; wi < work.size(); ++wi) {
        const auto v = work[wi];
        if (types::is_string(v)) {
            const auto sidx = static_cast<std::size_t>(types::as_string_idx(v));
            std::scoped_lock lock(alloc_storage_lock_);
            if (sidx < string_arena_owner_.size() && string_arena_owner_[sidx] != 0) {
                string_arena_owner_[sidx] = 0;
                ++promoted_objs;
                const std::size_t slen =
                    sidx < string_heap_.size() ? string_heap_.string_ref_at(sidx).size() : 0;
                promoted_bytes += sizeof(std::string) + slen;
                file_heap_allocs_since_reclaim_.fetch_add(1, std::memory_order_relaxed);
                if (inc_gc_active_.load(std::memory_order_relaxed) && inc_gc_ != nullptr)
                    [[unlikely]] {
                    if (sidx < inc_gc_->marks.marks<HeapKind::String>().size())
                        inc_gc_->marks.marks<HeapKind::String>().mark_barrier_live(sidx, Mark::Old);
                    if (sidx < inc_gc_->free_at_mark.size())
                        inc_gc_->free_at_mark[sidx] = 1;
                }
            }
            continue;
        }
        if (types::is_pair(v)) {
            const auto idx = static_cast<std::size_t>(types::as_pair_idx(v));
            if (!seen_pair.insert(idx).second)
                continue;
            types::EvalValue car = types::make_void();
            types::EvalValue cdr = types::make_void();
            bool walk_children = false;
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (pairs_.owner_at(idx) != 0) {
                    pairs_.set_owner(idx, 0);
                    if (sticky_eval_enabled()) [[unlikely]]
                        (void)sticky_pair_young_blocks_.mark_dirty(idx);
                    ++promoted_objs;
                    promoted_bytes += sizeof(Pair);
                    file_heap_allocs_since_reclaim_.fetch_add(1, std::memory_order_relaxed);
                    if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
                        inc_gc_note_pair_reuse(idx);
                }
                if (idx < pairs_.size()) {
                    car = pairs_.load_car(PairSlotId::from_size(idx));
                    cdr = pairs_.load_cdr(PairSlotId::from_size(idx));
                    walk_children = true;
                } else if (idx < g_pair_slots.size() && g_pair_slots[idx] != nullptr) {
                    car = types::EvalValue(g_pair_slots[idx]->car);
                    cdr = types::EvalValue(g_pair_slots[idx]->cdr);
                    walk_children = true;
                }
            }
            if (walk_children) {
                work.push_back(car);
                work.push_back(cdr);
            }
            continue;
        }
        if (types::is_vector(v)) {
            const auto idx = static_cast<std::size_t>(types::as_vector_idx(v));
            if (!seen_vec.insert(idx).second)
                continue;
            std::vector<types::EvalValue> elems;
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (idx < vector_arena_owner_.size() && vector_arena_owner_[idx] != 0) {
                    vector_arena_owner_[idx] = 0;
                    ++promoted_objs;
                    const std::size_t n = idx < vector_heap_.size()
                                              ? vector_slot(VectorSlotId::from_size(idx)).size()
                                              : 0;
                    promoted_bytes +=
                        sizeof(std::vector<types::EvalValue>) + n * sizeof(types::EvalValue);
                    file_heap_allocs_since_reclaim_.fetch_add(1, std::memory_order_relaxed);
                    if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
                        inc_gc_note_vec_reuse(idx);
                }
                if (idx < vector_heap_.size())
                    elems.assign(vector_slot(VectorSlotId::from_size(idx)).begin(),
                                 vector_slot(VectorSlotId::from_size(idx)).end());
            }
            for (const auto& el : elems)
                work.push_back(el);
            continue;
        }
        if (types::is_hash(v)) {
            const auto hidx = static_cast<std::size_t>(types::as_hash_idx(v));
            if (!seen_hash.insert(hidx).second)
                continue;
            std::vector<types::EvalValue> children;
            {
                std::scoped_lock hlock(hash_tables_mtx_, aura_hash_shard_mutex(hidx));
                if (hidx < hash_arena_owner_.size() && hash_arena_owner_[hidx] != 0) {
                    hash_arena_owner_[hidx] = 0;
                    ++promoted_objs;
                    std::uint64_t hbytes = 560;
                    if (hidx < g_hash_tables.size() && g_hash_tables[hidx])
                        hbytes = FlatHashTable::total_bytes(g_hash_tables[hidx]->capacity);
                    promoted_bytes += hbytes;
                    const std::uint64_t units =
                        (hbytes + kReclaimWindowUnitBytes - 1) / kReclaimWindowUnitBytes;
                    file_heap_allocs_since_reclaim_.fetch_add(
                        static_cast<std::uint32_t>(units > 0 ? units : 1),
                        std::memory_order_relaxed);
                    if (inc_gc_active_.load(std::memory_order_relaxed) && inc_gc_ != nullptr)
                        [[unlikely]] {
                        std::scoped_lock slock(alloc_storage_lock_);
                        if (hidx < inc_gc_->marks.marks<HeapKind::Hash>().size())
                            inc_gc_->marks.marks<HeapKind::Hash>().mark_barrier_live(hidx,
                                                                                     Mark::Old);
                    }
                }
                if (hidx < g_hash_tables.size() && g_hash_tables[hidx]) {
                    auto* ht = g_hash_tables[hidx];
                    const auto* meta = ht->metadata();
                    const auto* keys = ht->keys();
                    const auto* vals = ht->values();
                    children.reserve(static_cast<std::size_t>(ht->size) * 2);
                    for (std::uint64_t s = 0; s < ht->capacity; ++s) {
                        if (aura::compiler::hash::hash_slot_is_live(meta[s])) {
                            children.push_back(types::EvalValue(keys[s]));
                            children.push_back(types::EvalValue(vals[s]));
                        }
                    }
                }
            }
            for (const auto& c : children)
                work.push_back(c);
            continue;
        }
        if (types::is_cell(v)) {
            const auto ci = static_cast<std::size_t>(types::as_cell_id(v));
            if (!seen_cell.insert(ci).second)
                continue;
            types::EvalValue inner = types::make_void();
            bool have = false;
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (cells_.owner_at(ci) != 0) {
                    cells_.set_owner(ci, 0);
                    ++promoted_objs;
                    promoted_bytes += sizeof(types::EvalValue);
                    file_heap_allocs_since_reclaim_.fetch_add(1, std::memory_order_relaxed);
                    if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]]
                        inc_gc_note_cell_reuse(ci);
                }
                if (ci < cells_.size()) {
                    inner = cells_.load_slot(CellSlotId::from_size(ci));
                    have = true;
                }
            }
            if (have)
                work.push_back(inner);
            continue;
        }
        if (types::is_error(v)) {
            // Issue #5761: an error the body returns (a cancel condition, a
            // guard refusal) owns a message string minted in this frame. The
            // error slot itself is not arena-tracked, so follow it and promote
            // the payload instead of letting the bulk release clear the string.
            const auto eidx = static_cast<std::size_t>(types::as_error_idx(v));
            if (!seen_err.insert(eidx).second)
                continue;
            types::EvalValue inner = types::make_void();
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (eidx < error_values_.size())
                    inner = error_values_[eidx];
            }
            work.push_back(inner);
            continue;
        }
        if (types::is_closure(v)) {
            const auto cid = types::as_closure_id(v);
            if (types::is_ffi_closure_id(cid) || !seen_closure.insert(cid).second)
                continue;
            EnvId cap_id = NULL_ENV_ID;
            bool found_tw = false;
            {
                std::unique_lock<std::shared_mutex> wlock(
                    closures_shards_[closures_shard_index(cid)].mu);
                auto& cmap = closures_shards_[closures_shard_index(cid)].map;
                auto it = cmap.find(cid);
                if (it != cmap.end()) {
                    found_tw = true;
                    if (it->second.arena_frame_id != 0) {
                        it->second.arena_frame_id = 0;
                        ++promoted_objs;
                        promoted_bytes += 96;
                        tw_closure_allocs_.fetch_add(1, std::memory_order_relaxed);
                    }
                    cap_id = it->second.env_id;
                }
            }
            if (found_tw && inc_gc_active_.load(std::memory_order_acquire) && inc_gc_ != nullptr)
                [[unlikely]] {
                std::scoped_lock lock(alloc_storage_lock_);
                inc_gc_->live_tw.insert(cid);
            }
            if (cap_id != NULL_ENV_ID)
                push_env_frame(push_env_frame, cap_id, 0);
            if (!found_tw && aura_jit_closure_env_snapshot != nullptr) {
                std::int64_t* env_ptr = nullptr;
                const std::size_t n = aura_jit_closure_env_snapshot(cid, &env_ptr);
                if (env_ptr != nullptr) {
                    for (std::size_t ei = 0; ei < n; ++ei)
                        work.push_back(types::EvalValue(env_ptr[ei]));
                }
            }
            continue;
        }
    }

    if (promoted_objs > 0)
        frame->note_promote(escape_site, promoted_objs, promoted_bytes);
}

types::EvalValue Evaluator::exit_request_arena(aura::req_arena::RequestArenaFrame* frame,
                                               types::EvalValue result) {
    if (!frame)
        return result;
    if (frame->fiber_private)
        g_active_fiber_private_frames.fetch_sub(1, std::memory_order_relaxed);
    const std::uint64_t fid = frame->id;
    const bool do_poison = aura::req_arena::poison_enabled();

    // 1. Promote return value out of this arena before releasing dead slots.
    const std::uint64_t t0_us = aura::perf_obs::now_steady_us();
    arena_promote_value(result, "return");
    const std::uint64_t promote_dur_us = aura::perf_obs::now_steady_us() - t0_us;

    // 2. Bulk-reclaim all remaining unpromoted slots owned by `fid`.
    std::uint64_t reclaimed = 0;
    std::vector<std::size_t> dead_strings;

    {
        std::scoped_lock lock(alloc_storage_lock_);
        const auto voidv = types::make_void();
        IncGcState* sticky_st =
            (sticky_eval_enabled() && inc_gc_ != nullptr) ? inc_gc_.get() : nullptr;
        const bool clear_sticky_idle = sticky_st != nullptr && sticky_st->sticky_valid &&
                                       !inc_gc_active_.load(std::memory_order_acquire);
        if (sticky_st != nullptr && sticky_st->sticky_valid && !clear_sticky_idle)
            sticky_st->sticky_valid = false; // mid-cycle arena pop: next cycle runs Full

        // Pairs
        for (auto* c = frame->pairs_head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto id = static_cast<std::size_t>(c->ids[i]);
                if (pairs_.owner_at(id) == fid) {
                    pairs_.set_owner(id, 0);
                    if (clear_sticky_idle && id < sticky_st->marks.marks<HeapKind::Pair>().size() &&
                        sticky_st->marks.marks<HeapKind::Pair>().is_live(id)) {
                        sticky_st->marks.marks<HeapKind::Pair>().clear_in_sweep(id,
                                                                                GcMarkStage::Idle);
                        if (sticky_st->sticky_old_pairs > 0)
                            --sticky_st->sticky_old_pairs;
                    }
                    if (id < pairs_.size()) {
                        (void)pairs_.store_slot(PairSlotId::from_size(id), Pair{voidv, voidv});
                        if (id < g_pair_slots.size() && g_pair_slots[id]) {
                            g_pair_slots[id]->car = voidv.val;
                            g_pair_slots[id]->cdr = voidv.val;
                        }
                        if (inc_gc_active_.load(std::memory_order_relaxed) && inc_gc_ != nullptr)
                            [[unlikely]] {
                            if (id < inc_gc_->marks.marks<HeapKind::Pair>().size())
                                inc_gc_->marks.marks<HeapKind::Pair>().clear_in_sweep(
                                    id, GcMarkStage::Sweeping);
                            if (id < inc_gc_->pair_free_at_mark.size())
                                inc_gc_->pair_free_at_mark[id] = 1;
                        }
                        if (!pairs_.slot_on_freelist(id)) {
                            pairs_.set_slot_freelist(id);
                            pair_reuse_freelist_.push_back(id);
                            ++reclaimed;
                        }
                    }
                }
            }
        }

        // Vectors
        for (auto* c = frame->vectors_head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto id = static_cast<std::size_t>(c->ids[i]);
                if (id < vector_arena_owner_.size() && vector_arena_owner_[id] == fid) {
                    vector_arena_owner_[id] = 0;
                    if (clear_sticky_idle && id < sticky_st->marks.marks<HeapKind::Vector>().size())
                        sticky_st->marks.marks<HeapKind::Vector>().clear_in_sweep(
                            id, GcMarkStage::Idle);
                    if (id < vector_heap_.size()) {
                        vector_slot(VectorSlotId::from_size(id)).clear();
                        if (vector_on_freelist_.size() <= id)
                            vector_on_freelist_.resize(id + 1, 0);
                        if (inc_gc_active_.load(std::memory_order_relaxed) && inc_gc_ != nullptr)
                            [[unlikely]] {
                            if (id < inc_gc_->marks.marks<HeapKind::Vector>().size())
                                inc_gc_->marks.marks<HeapKind::Vector>().clear_in_sweep(
                                    id, GcMarkStage::Sweeping);
                            if (id < inc_gc_->vec_free_at_mark.size())
                                inc_gc_->vec_free_at_mark[id] = 1;
                        }
                        if (!vector_on_freelist_[id]) {
                            vector_on_freelist_[id] = 1;
                            vector_reuse_freelist_.push_back(id);
                            ++reclaimed;
                        }
                    }
                }
            }
        }

        // Cells
        for (auto* c = frame->cells_head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto id = static_cast<std::size_t>(c->ids[i]);
                if (cells_.owner_at(id) == fid) {
                    cells_.set_owner(id, 0);
                    if (clear_sticky_idle && id < sticky_st->marks.marks<HeapKind::Cell>().size())
                        sticky_st->marks.marks<HeapKind::Cell>().clear_in_sweep(id,
                                                                                GcMarkStage::Idle);
                    if (id < cells_.size()) {
                        (void)cells_.store_slot(CellSlotId::from_size(id), voidv);
                        if (inc_gc_active_.load(std::memory_order_relaxed) && inc_gc_ != nullptr)
                            [[unlikely]] {
                            if (id < inc_gc_->marks.marks<HeapKind::Cell>().size())
                                inc_gc_->marks.marks<HeapKind::Cell>().clear_in_sweep(
                                    id, GcMarkStage::Sweeping);
                            if (id < inc_gc_->cell_free_at_mark.size())
                                inc_gc_->cell_free_at_mark[id] = 1;
                        }
                        if (!cells_.slot_on_freelist(id)) {
                            cells_.set_slot_freelist(id);
                            cell_reuse_eval_.push_back(id);
                            ++reclaimed;
                        }
                    }
                }
            }
        }

        // Collect dead string slot ids while clearing string_arena_owner_.
        for (auto* c = frame->strings_head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto id = static_cast<std::size_t>(c->ids[i]);
                if (id != 0 && id < string_arena_owner_.size() && string_arena_owner_[id] == fid) {
                    string_arena_owner_[id] = 0;
                    if (clear_sticky_idle && id < sticky_st->marks.marks<HeapKind::String>().size())
                        sticky_st->marks.marks<HeapKind::String>().clear_in_sweep(
                            id, GcMarkStage::Idle);
                    dead_strings.push_back(id);
                    if (id < string_slot_tenants_.size())
                        string_slot_tenants_[id] = 0;
                }
            }
        }
        if (inc_gc_active_.load(std::memory_order_relaxed) && inc_gc_ != nullptr) [[unlikely]] {
            // Protect slots released by arena pop mid-cycle if re-minted before sweep.
            for (const std::size_t sid : dead_strings) {
                if (sid < inc_gc_->marks.marks<HeapKind::String>().size())
                    inc_gc_->marks.marks<HeapKind::String>().clear_in_sweep(sid,
                                                                            GcMarkStage::Sweeping);
                if (sid < inc_gc_->free_at_mark.size())
                    inc_gc_->free_at_mark[sid] = 1;
            }
        }
        if (!dead_strings.empty()) {
            reclaimed += string_heap_.release_arena_slots(dead_strings, do_poison);
        }
    }

    // Hash tables (lock order: hash_tables_mtx_ before alloc_storage_lock_)
    if (frame->hashes_head != nullptr) {
        std::scoped_lock hlock(hash_tables_mtx_);
        std::scoped_lock lock(alloc_storage_lock_);
        for (auto* c = frame->hashes_head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto hidx = static_cast<std::size_t>(c->ids[i]);
                if (hidx < hash_arena_owner_.size() && hash_arena_owner_[hidx] == fid) {
                    hash_arena_owner_[hidx] = 0;
                    if (sticky_eval_enabled() && inc_gc_ != nullptr && inc_gc_->sticky_valid &&
                        !inc_gc_active_.load(std::memory_order_acquire) &&
                        hidx < inc_gc_->marks.marks<HeapKind::Hash>().size()) {
                        inc_gc_->marks.marks<HeapKind::Hash>().clear_in_sweep(hidx,
                                                                              GcMarkStage::Idle);
                    }
                    if (hidx < g_hash_tables.size() && g_hash_tables[hidx] != nullptr) {
                        {
                            std::scoped_lock shard_lock(aura_hash_shard_mutex(hidx));
                            auto* ht = g_hash_tables[hidx];
                            g_hash_tables[hidx] = nullptr;
                            if (ht != nullptr) {
                                if (do_poison) {
                                    std::memset(ht->metadata(), aura::req_arena::kPoisonByte,
                                                static_cast<std::size_t>(ht->capacity));
                                }
                                FlatHashTable::destroy(ht);
                            }
                        }
                        if (hash_on_freelist_.size() <= hidx)
                            hash_on_freelist_.resize(hidx + 1, 0);
                        if (inc_gc_active_.load(std::memory_order_relaxed) && inc_gc_ != nullptr)
                            [[unlikely]] {
                            if (hidx < inc_gc_->marks.marks<HeapKind::Hash>().size())
                                inc_gc_->marks.marks<HeapKind::Hash>().clear_in_sweep(
                                    hidx, GcMarkStage::Sweeping);
                            if (hidx < inc_gc_->hash_at_mark.size())
                                inc_gc_->hash_at_mark[hidx] = nullptr;
                        }
                        if (!hash_on_freelist_[hidx]) {
                            hash_on_freelist_[hidx] = 1;
                            hash_reuse_freelist_.push_back(hidx);
                            ++hash_tables_released_;
                            ++reclaimed;
                        }
                    }
                }
            }
        }
    }

    // Closures (each shard locked independently)
    if (frame->closures_head != nullptr) {
        bool erased_any = false;
        std::vector<ClosureId> dead_closures;
        for (auto* c = frame->closures_head; c != nullptr; c = c->prev) {
            for (std::uint32_t i = 0; i < c->count; ++i) {
                const auto cid = static_cast<ClosureId>(c->ids[i]);
                auto& shard = closures_shards_[closures_shard_index(cid)];
                std::unique_lock<std::shared_mutex> wlock(shard.mu);
                auto it = shard.map.find(cid);
                if (it != shard.map.end() && it->second.arena_frame_id == fid) {
                    invalidate_closure_lifetime(it->second);
                    shard.map.erase(it);
                    dead_closures.push_back(cid);
                    erased_any = true;
                    ++reclaimed;
                }
            }
        }
        if (!dead_closures.empty())
            forget_tw_closure_owners(dead_closures);
        if (erased_any) {
            bump_closures_apply_epoch();
            drop_apply_closure_tls();
        }
    }

    // Issue #6021: frame objects can be reused; drop any unused cell-batch
    // coordinates after the cells cleanup above returned their ids.
    frame->cell_tlab_clear();
    // 3. Record stats, high-promotion diagnostics, poison bump chunks, pop frame.
    aura::req_arena::finish_and_pop_frame(frame, reclaimed, promote_dur_us);
    return result;
}

// Issue #6107: startup-phase persistent bump arena lifecycle.
void Evaluator::begin_startup_phase() {
    startup_phase_active_.store(true, std::memory_order_release);
    startup_phase_promoted_.store(false, std::memory_order_release);
    startup_phase_touched_.store(true, std::memory_order_release);
    startup_arena_.begin_phase();
    ::aura::core::begin_startup_phase();
}

void Evaluator::end_startup_phase() {
    startup_phase_active_.store(false, std::memory_order_release);
    if (::aura::core::startup_phase_active())
        ::aura::core::end_startup_phase();
    promote_startup_phase_();
}

[[nodiscard]] bool Evaluator::in_startup_phase() const noexcept {
    return startup_phase_active_.load(std::memory_order_acquire) ||
           ::aura::core::startup_phase_active();
}

[[nodiscard]] bool Evaluator::startup_phase_promoted() const noexcept {
    return startup_phase_promoted_.load(std::memory_order_acquire);
}

[[nodiscard]] std::uint64_t Evaluator::startup_gc_trigger_count() const noexcept {
    return startup_gc_trigger_count_.load(std::memory_order_acquire);
}

[[nodiscard]] std::uint64_t Evaluator::startup_promoted_slabs() const noexcept {
    return startup_promoted_slabs_.load(std::memory_order_acquire);
}

[[nodiscard]] std::uint64_t Evaluator::startup_arena_used_bytes() const noexcept {
    return startup_arena_.used_bytes();
}

[[nodiscard]] std::size_t Evaluator::startup_module_record_count() const noexcept {
    return startup_module_records_.size();
}

void Evaluator::note_startup_module_loaded(const std::string& key, std::size_t source_bytes,
                                           const void* module_arena, const void* module_env,
                                           std::size_t pair_begin, std::size_t pair_end,
                                           std::size_t cell_begin, std::size_t cell_end,
                                           std::size_t string_begin, std::size_t string_end,
                                           std::size_t vector_begin, std::size_t vector_end) {
    if (!in_startup_phase())
        return;
    auto* record = startup_arena_.create<aura::core::StartupModuleRecord>();
    if (record == nullptr)
        return;
    record->module_epoch = arena_group_ ? arena_group_->module_epoch_id(key) : 0;
    record->source_bytes = source_bytes;
    record->module_arena = module_arena;
    record->module_env = module_env;
    record->pair_begin = pair_begin;
    record->pair_end = pair_end;
    record->cell_begin = cell_begin;
    record->cell_end = cell_end;
    record->string_begin = string_begin;
    record->string_end = string_end;
    record->vector_begin = vector_begin;
    record->vector_end = vector_end;
    startup_module_records_[key] = record;
    startup_phase_touched_.store(true, std::memory_order_release);
}

void Evaluator::retire_startup_module(const std::string& key) {
    const auto found = startup_module_records_.find(key);
    if (found == startup_module_records_.end())
        return;
    if (found->second != nullptr) {
        found->second->retired = true;
        startup_arena_.note_retired(sizeof(aura::core::StartupModuleRecord));
    }
    startup_module_records_.erase(found);
}

void Evaluator::promote_startup_phase_() {
    if (!startup_phase_touched_.load(std::memory_order_acquire) ||
        startup_phase_promoted_.exchange(true, std::memory_order_acq_rel))
        return;
    startup_arena_.seal_and_promote();
    const auto pair_slabs = pairs_.mark_persistent_slabs_below(pairs_.size());
    const auto cell_slabs = cells_.mark_persistent_slabs_below(cells_.size());
    startup_promoted_slabs_.store(pair_slabs + cell_slabs, std::memory_order_release);
    if (arena_group_)
        (void)arena_group_->promote_startup_epochs();
    tw_closure_allocs_.store(0, std::memory_order_relaxed);
    reset_file_heap_allocs_since_reclaim();
}

} // namespace aura::compiler
