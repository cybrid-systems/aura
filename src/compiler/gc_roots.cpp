// gc_roots.cpp — Issue #6138: GC root collection module partition.
//
// Owns the Evaluator root-set enumeration (flush_gc_roots / gc_root_count)
// and the compiler-managed closure/env root export. RootProvider traversal
// itself lives in gc_roots.hh (RootProviderRegistry, zero virtual/std::function).
//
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

#include "compiler/gc_roots.hh"

namespace aura::compiler {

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
    if (auto* svc = compiler_service_.load(std::memory_order_relaxed);
        compiler_gc_roots_fn_ && svc) {
        compiler_gc_roots_fn_(svc, root_set_out);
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

} // namespace aura::compiler
