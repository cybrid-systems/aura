// evaluator_primitives_memory.cpp — P0 step 19: coverage / gc / arena / dirty / memory-pressure
// aura.compiler.evaluator module partition; registered via evaluator_ctor.cpp.

module;
#include "core/scale_constants.hh"
#include <atomic> // Issue #4717: atomic_ref coverage counters

#include "runtime_shared.h"
#include "security_capabilities.h" // Issue #4428: kEffectMutate on the value-path consult
#include "messaging_bridge.h"
#include "hash_meta.h"
#include "basis_points.h" // Issue #905: basis-point rate helpers // FNV constants (#901)
#include "observability_metrics.h"
#include "render_telemetry.hh"
#include "core/arena_auto_policy_stats.h"
#include "core/densify_consistency_report.h" // Issue #2935 recovery counters
#include "compiler/typed_mutation_audit.h"   // Issue #4449: production_defaults_active gate
#include "compiler/ir_inflight_roots.hh"     // Issue #4816: (gc-heap) sweeps via the IR driver
#include "compiler/evo_log.hh"               // #5662 P1-2: bounded evo trace stats
#include <limits>
#include <vector>
#include <cstdio>
#include <malloc.h>
#include <sys/resource.h>

#include "core/alloc_account.hh"
#include "core/escape_analysis.hh" // Issue #5735: allocation-site escape feedback & arena bypass
#include "core/request_arena.hh"   // Issue #5714: with-request-arena primitive
#include "serve/metrics.h"

module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.core.arena;
import aura.core.type;
import aura.core.lifetime_pin; // Issue #2363: general-object pin adopt keys on production surface
import aura.compiler.root_remap_pass; // Issue #2339 / #2267: RootRemap auto-register keys
import aura.compiler.value;
import aura.compiler.service;

extern "C" std::uint64_t aura_pair_storage_bytes() noexcept;
// Issue #5561: (gc-heap) reads host slots even when the sweep stands down.
extern "C" void aura_host_gc_visit_slots(void (*cb)(std::int64_t*, void*), void*);
extern "C" std::size_t aura_escape_move_gate_entry_count() noexcept;

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;

// Issue #4812: fiber body on this thread (evaluator_primitives_messaging.cpp).
std::int64_t fiber_body_id() noexcept;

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

// Issue #3173: sink fine-grained arena: algorithm knobs off the public
// PrimRegistrar. Bodies stay (boundary pause + IR/arena hooks) so the
// incremental compact/defrag pipeline is unchanged; Agents use
// compact / compact-with-policy / request-defrag / set-auto-compact-
// threshold, not live-compact vs defrag-now vs sticky-densify.
// Must NOT be spelled add("…") — SlimSurface / query:primitives-meta
// scan add() only. Coverage linters look for sink_arena_prim("name".
template <typename F> void sink_arena_prim(std::string_view name, F&& fn) {
    (void)name;
    (void)fn;
}

// Issue #4449: production-face gate for the destructive reset prims.
// (gc) resets the arena and nulls workspace/current flat; (gc-heap)'s
// direct-clear fallback bulk-clears string/pairs/cells/errors/vector/
// opaque heaps, destroys every FlatHashTable, and nulls workspace —
// with no root / MutationBoundary / PanicCheckpoint / pin / defer
// consultation. On the production face (Restricted + production
// defaults) every live binding (top-level defines, closure captures,
// FFI opaque slots) dangles: silent wrong reads or pmr OOB + SIGABRT
// (repro 3/3). Fail-closed: typed deny, zero side effects. Soft /
// sandbox=off keeps the benchmark-reset behavior unchanged. Free
// function (not a capture) so prim bodies hold no stack lambda
// reference past register_memory_primitives returns.
// Issue #4816: explicit-collection counters for (gc-heap-stats).
static std::atomic<std::uint64_t> g_gc_heap_requests{0};
static std::atomic<std::uint64_t> g_gc_heap_collected{0};
static std::atomic<std::uint64_t> g_gc_heap_deferred{0};
static std::atomic<std::uint64_t> g_gc_heap_resets{0};

// Issue #4816: string-keyed stats hash (same layout as
// evaluator_primitives_stdlib_review.cpp build_kv_hash).
static types::EvalValue
build_kv_hash_a(Evaluator& ev, std::span<const std::pair<std::string, types::EvalValue>> kv) {
    std::size_t ncap = ::aura::scale::kBits64;
    while (ncap < kv.size() * 2 + 8)
        ncap *= 2;
    auto* ht = FlatHashTable::create(ncap);
    if (!ht)
        return types::make_void();
    auto meta = ht->metadata();
    auto keys = ht->keys();
    auto vals = ht->values();
    const auto hcap = ht->capacity;
    for (const auto& [k, v] : kv) {
        std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
        for (char c : k)
            h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
        const auto fp = ::aura::compiler::hash::fingerprint(h);
        const auto kidx = static_cast<std::uint64_t>(ev.push_string_heap(k));
        bool inserted = false;
        for (std::size_t at = 0; at < hcap; ++at) {
            const auto idx = ((h >> 1) + at) & (hcap - 1);
            if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                meta[idx] = fp;
                keys[idx] = types::make_string(kidx).val;
                vals[idx] = v.val;
                ht->size++;
                inserted = true;
                break;
            }
        }
        if (!inserted) {
            FlatHashTable::destroy(ht);
            return types::make_void();
        }
    }
    // Issue #5658: publish through the evaluator's hash free list. A raw
    // append never sets hash_owned_ or the evaluator tenant, so the
    // file-heap reclaim could not release a (gc-heap-stats) result and
    // every stats:get leaked one table block. mint_hash_table stamps the
    // owner and charges the table's bytes to the reclaim window.
    std::scoped_lock lock(ev.hash_tables_mutex(), ev.alloc_storage_lock_);
    const std::size_t hidx = ev.mint_hash_table(ht);
    return types::make_hash(hidx);
}

static std::optional<types::EvalValue> production_gc_reset_deny(Evaluator& ev,
                                                                std::string_view prim) {
    const bool sandboxed = ev.sandbox_mode() || ev.effect_sandbox_mode() != 0;
    if (!(sandboxed || aura::compiler::typed_audit::production_defaults_active()))
        return std::nullopt;
    const std::string msg =
        std::string(prim) +
        ": denied on the production face — destructive heap reset is unavailable "
        "(Issue #4449; Soft / sandbox=off keeps it)";
    const auto cidx = ev.push_string_heap(msg);
    const auto eidx =
        primitives_detail::push_error_cause(ev.error_values_, types::make_string(cidx));
    return types::make_error(eidx);
}


// Issue #3269: the shared compact-idle gate. It lives on RegSplitParts
// because it reads the evaluator mutation-boundary state; the functor below
// keeps the primitive call shape (with_arena_compact_idle([&] { ... })).
// Issue #3269: close check-then-act TOCTOU on arena compact/defrag.
// TLS any_active_mutation_boundary skips same-fiber compact-under-Guard
// (workspace unique is non-recursive). Otherwise unique-lock workspace
// so in-flight Guards drain and new Guards cannot enter during compact.
// Uncontended unique is one atomic (quiet path zero extra vs racing).
// Re-check mutation_boundary_held_ after the lock; non-zero raced
// counter means exclusive was missed (should stay 0).
template <typename F> EvalValue RegSplitParts::with_arena_compact_idle(Evaluator& ev, F&& body) {
    if (ev.any_active_mutation_boundary()) {
        ev.compaction_paused_by_boundary_.fetch_add(1, std::memory_order_relaxed);
        return make_int(0);
    }
    Evaluator::WorkspaceUniqueIfNeeded compact_hold(ev);
    (void)compact_hold;
    if (ev.mutation_boundary_held()) {
        ev.compaction_boundary_raced_after_check_.fetch_add(1, std::memory_order_relaxed);
        return make_int(0);
    }
    return body();
}

struct ArenaCompactIdle {
    Evaluator& ev;
    template <typename F> EvalValue operator()(F&& body) const {
        return RegSplitParts::with_arena_compact_idle(ev, static_cast<F&&>(body));
    }
};

void RegSplitParts::register_memory_coverage_gc_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    // ── coverage-report — 编译器路径覆盖率 ──────────────────
    ObservabilityPrims::register_stats_impl(
        "coverage-report", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            std::string result = "#(coverage";
            for (int i = 0; i < ::aura::scale::kBits16; i++) {
                if (std::atomic_ref<std::uint64_t>(ev.coverage_counters_[i])
                        .load(std::memory_order_relaxed) > 0) {
                    std::string name;
                    switch (i) {
                        case 0:
                            name = "parser";
                            break;
                        case 1:
                            name = "typecheck";
                            break;
                        case 2:
                            name = "eval";
                            break;
                        case 3:
                            name = "jit";
                            break;
                        case 4:
                            name = "macro";
                            break;
                        case 5:
                            name = "edsl-set-code";
                            break;
                        case 6:
                            name = "edsl-query";
                            break;
                        case 7:
                            name = "edsl-mutate";
                            break;
                        case 8:
                            name = "ffi";
                            break;
                        default:
                            name = "reserved-" + std::to_string(i);
                            break;
                    }
                    result +=
                        " " + name + ":" +
                        std::to_string(std::atomic_ref<std::uint64_t>(ev.coverage_counters_[i])
                                           .load(std::memory_order_relaxed));
                }
            }
            result += ")";
            auto sidx = ev.string_heap_.mint(result);
            return types::make_string(sidx);
        });

    // (gc) — Reset arena to reclaim memory between benchmark tasks
    // Saves current source, resets arena, re-parses source into fresh arena.
    add("gc", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
        // Issue #4449: fail-closed on the production face — arena reset +
        // workspace null dangle every live binding there. Typed deny,
        // zero side effects; Soft / sandbox=off unchanged.
        if (auto deny = production_gc_reset_deny(ev, "gc"))
            return *deny;
        // Save current source
        std::string saved_src;
        if (ev.workspace_flat_ && ev.workspace_flat_->root != aura::ast::NULL_NODE) {
            auto src_fn = ev.primitives_.lookup("current-source");
            if (src_fn) {
                auto src = (*src_fn)({});
                if (types::is_string(src)) {
                    auto sidx = types::as_string_idx(src);
                    if (sidx < ev.string_heap_.size())
                        saved_src = ev.string_at(sidx);
                }
            }
        }

        // Reset arena (invalidates all arena-allocated state)
        // (ASAN fix #107 leak) delete the old index.
        // Issue #1991 (B-010): take unique_lock(module_mtx_) before
        // clearing module state. Concurrent load_module_file writes to
        // modules_, module_cache_, module_arena_ptrs_, module_names_
        // (evaluator_module_loader.cpp:277-280) — without the lock the
        // clear races with the writer and may leave the cache half-cleared
        // or invalidate a pointer mid-write.
        // Issue #1993 (D-001): also take unique_lock(workspace_mtx_)
        // for the workspace_flat_ / workspace_pool_ pointer nulls —
        // workspace_flat_ is mutated by set_workspace_flat (#1729 holds
        // exclusive workspace_mtx_) and read via WorkspaceFlatPin
        // (#1898 shared_lock); without the lock, an in-flight reader
        // sees the old pointer after the field is nulled, then
        // dereferences it → use-after-free across primitive boundaries.
        // Acquire both atomically via std::lock to avoid deadlock if a
        // future caller reverses the order.
        {
            std::unique_lock<std::shared_mutex> module_lock(ev.module_mtx_, std::defer_lock);
            std::unique_lock<std::shared_mutex> workspace_lock(ev.workspace_mtx_, std::defer_lock);
            std::lock(module_lock, workspace_lock);
            destroy_defuse_index();
            ev.modules_.clear();
            ev.module_cache_.clear();
            ev.export_listed_envs_.clear(); // Issue #5822: those module envs are gone
            ev.current_flat_.store(nullptr, std::memory_order_relaxed);
            ev.current_pool_.store(nullptr, std::memory_order_relaxed);
            ev.workspace_flat_ = nullptr;
            ev.workspace_pool_ = nullptr;
        }
        if (aura::messaging::g_reset_arena && ev.compiler_service_) {
            aura::messaging::g_reset_arena(ev.compiler_service_);
        }

        // Re-parse saved source into fresh arena
        if (!saved_src.empty()) {
            auto set_fn = ev.primitives_.lookup("set-code");
            if (set_fn) {
                auto si = ev.string_heap_.mint(saved_src);
                (*set_fn)({types::make_string(si)});
            }
        }

        return types::make_bool(!saved_src.empty());
    });
}

void RegSplitParts::register_memory_heap_reset_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    // (gc-heap-reset!) — Issue #4816: the destructive heap reset that
    // (gc-heap) used to be without a live collector (--load / stdin). It
    // clears every heap vector plus module / workspace state, so every live
    // binding dangles afterwards; callers that relied on "gc-heap empties
    // the heaps" (#2486 cells:0, benchmark resets) call this by name or as
    // (gc-heap :reset). Production face: fail-closed (#4449). Inside a
    // fiber: refused (#4812). (gc-heap) itself is a real collection now.
    auto gc_heap_reset_impl = [&ev, destroy_defuse_index]() -> EvalValue {
        // Issue #4449: the direct-clear reset is fail-closed on the
        // production face (bulk heap clear dangles live bindings).
        if (auto deny = production_gc_reset_deny(ev, "gc-heap-reset!"))
            return *deny;
        // Issue #4812: inside a fiber (a parallel-intend task on its
        // scheduler, or a fiber:spawn body on the CLI thread backend) the
        // caller still holds indices into the heaps the direct clear tears
        // down (batch result hash, AuraShared values, the joiner's env
        // frames), and the thread-backend body races the main thread on
        // them. Resuming after the clear dereferenced them (SIGSEGV).
        // Refuse with a typed error and no side effects; a top-level form
        // under --load keeps the Soft reset.
        if (Evaluator::get_current_fiber() != nullptr || fiber_body_id() != 0) {
            const auto cidx = ev.push_string_heap(
                "gc-heap-reset!: destructive heap reset refused inside a fiber (use "
                "(gc-heap) for a real collection; Issue #4812 / #4816)");
            const auto eidx =
                primitives_detail::push_error_cause(ev.error_values_, types::make_string(cidx));
            return types::make_error(eidx);
        }
        g_gc_heap_resets.fetch_add(1, std::memory_order_relaxed);
        // Destructive clear (was the --load / stdin fallback of gc-heap).
        // Issue #1993 (D-001): hold heap_mutex_ + module_mtx_ +
        // workspace_mtx_ atomically (std::lock with defer_lock) for
        // the entire direct-clear body. The previous code only held
        // heap_mutex_ inside an inner scope, leaving the module +
        // workspace state reachable to concurrent readers:
        //   - load_module_file writes modules_ / module_cache_ under
        //     module_mtx_ — without holding module_mtx_ here the clear
        //     races the writer (sibling of B-010 / #1991)
        //   - set_workspace_flat writes workspace_flat_ under
        //     workspace_mtx_ — without holding workspace_mtx_ here, an
        //     in-flight WorkspaceFlatPin reader (shared_lock on
        //     workspace_mtx_, #1898) sees the old pointer after the
        //     field is nulled → use-after-free across primitive
        //     boundaries (sibling of F-004 / #1994)
        // std::lock() with defer_lock avoids deadlock if future
        // multi-lock sites reverse the order.
        // Issue #4597: finalizers run after these locks drop. The vector
        // outlives the lock scope.
        std::vector<std::pair<void*, void*>> native_fins;
        {
            std::unique_lock<std::mutex> heap_lock(ev.heap_mutex(), std::defer_lock);
            std::unique_lock<std::shared_mutex> module_lock(ev.module_mtx_, std::defer_lock);
            std::unique_lock<std::shared_mutex> workspace_lock(ev.workspace_mtx_, std::defer_lock);
            std::lock(heap_lock, module_lock, workspace_lock);
            // Clear ev.short_str_cache_ BEFORE ev.string_heap_ so cached EvalValues
            // referencing old indices aren't returned after the heap shrinks.
            // Without this, the next LiteralString eval returns a stale
            // cached String EvalValue pointing past the end of ev.string_heap_,
            // and ev.string_at(idx) is UB (segfault on .data() access).
            ev.short_str_cache_.clear();
            ev.clear_sym_intern(); // Issue #3457: heap indices die with string_heap_
            ev.string_heap_.clear();
            ev.string_heap_.shrink_to_fit();
            ev.string_slot_tenants_.clear(); // Issue #4428
            ev.string_slot_tenants_.shrink_to_fit();
            ev.drain_all_pair_tlabs_locked();
            ev.pairs_.clear();
            ev.pairs_.shrink_to_fit();
            ev.pair_reuse_freelist_.clear();
            ev.pairs_.clear_all_freelist();
            ev.pair_workspace_reachable_.clear_all();
            (void)ev.pair_workspace_reachable_.release_unused_tail_blocks(0);
            ev.pairs_.clear_owners();
            ev.pair_slot_tenants_.clear(); // Issue #4298
            ev.pair_slot_tenants_.shrink_to_fit();
            // Issue #2486: cells_ was skipped — gc-stats reports cells:N but
            // gc-heap left stale cell slots, so a "stronger reset" was a lie
            // and (cell) ids could alias post-gc garbage. Clear with the other
            // heap vectors; cell_id indices are invalid after gc-heap (same
            // contract as string/pair indices).
            ev.cells_.clear();
            ev.cells_.shrink_to_fit();
            ev.truncate_cell_nil_marks(0); // Issue #4789
            ev.error_values_.clear();
            ev.error_kind_marks_.clear(); // Issue #4909
            ev.error_values_.shrink_to_fit();
            {
                // Issue #4831: the registry teardown is a publish-path peer.
                // An agent body on a worker thread mints into g_hash_tables
                // under alloc_storage_lock_ (build_orch_hash, the query/hash
                // prims); destroying + clearing the vector unlocked raced
                // that push (double free / UAF). One critical section under
                // the same lock, and the #4093 tenant stamps die with the
                // tables they describe.
                std::scoped_lock hlock(ev.hash_tables_mutex());
                std::scoped_lock<std::recursive_mutex> hash_registry(ev.alloc_storage_lock_);
                for (auto* fht : g_hash_tables)
                    FlatHashTable::destroy(fht);
                g_hash_tables.clear();
                g_hash_tables.shrink_to_fit();
                g_hash_tenants.clear();
                g_hash_tenants.shrink_to_fit();
            }
            ev.vector_heap_.clear();
            ev.vector_heap_.shrink_to_fit();
            ev.vector_slot_tenants_.clear(); // Issue #4298
            ev.vector_slot_tenants_.shrink_to_fit();
            {
                // Issue #4386: module is already held. alloc inside that block.
                std::scoped_lock<std::recursive_mutex> opq_lock(ev.alloc_storage_lock_);
                // Issue #4597: snapshot finalizers before the heap is cleared.
                // drain does not call them and does not clear oh.
                native_fins = ev.ffi_runtime_.drain_native_finalizers(ev.opaque_heap_);
                ev.opaque_heap_.clear();
                ev.opaque_heap_.shrink_to_fit();
                // Issue #4459: pairs_/cells_/vector_heap_ were just cleared.
                // A freelist id from before the clear would mint into the
                // empty buffer.
                ev.abandon_file_heap_freelists();
            }
            // gc-heap is a stronger reset than gc-temp; also clear
            // module + workspace state under the matching locks so
            // (gc-heap) is actually a "stronger reset than gc-temp"
            // (per the original comment). Without these clears the
            // doc claim was a lie — a fiber running after (gc-heap)
            // could still see stale modules_ / workspace_flat_.
            // Audit (#2486): heap vectors cleared above — string/pairs/
            // cells/err/hash/vec/opq. channels_ / closures_ are lifetime
            // tables (not bulk-cleared here; closures use gc-temp / GC).
            destroy_defuse_index();
            ev.modules_.clear();
            ev.module_cache_.clear();
            ev.export_listed_envs_.clear(); // Issue #5822: those module envs are gone
            ev.current_flat_.store(nullptr, std::memory_order_relaxed);
            ev.current_pool_.store(nullptr, std::memory_order_relaxed);
            ev.workspace_flat_ = nullptr;
            ev.workspace_pool_ = nullptr;
            // Record the eval-depth snapshot so memory-pressure won't keep
            // suggesting "gc-temp" right after a gc-heap.
            ev.last_gc_temp_eval_depth_ctx() = ev.eval_depth_ctx();
        }
        for (const auto& fp : native_fins)
            FFIRuntime::run_native_finalizer(fp.first, fp.second);
        return types::make_bool(true);
    };
    add("gc-heap-reset!",
        [gc_heap_reset_impl](const auto&) -> EvalValue { return gc_heap_reset_impl(); });

    // (gc-heap) — run a real collection; live objects survive.
    // serve-async: the scheduler's thread-safe collector (g_gc_collect).
    // Issue #4816 — --load / stdin (no collector): a safepoint collection on
    // the calling thread. The call itself is the safepoint: the caller's IR
    // frame values (call_stack_ locals/args, cells, linear slots), the
    // tree-walker frames, every registered fiber segment and the top env /
    // modules / env frames are the roots, exactly as for the periodic
    // #4459 / #4474 sweep, which this forces regardless of the allocation
    // trigger. Innermost IR driver first (its sweep also absorbs the TW
    // in-flight roots, #4481 / #4617); a pure tree-walker caller uses the TW
    // sweep. If the sweep cannot certify every running body (#4713 / #4747 /
    // #4768 stand-down) nothing is freed, the next periodic safepoint is
    // armed, and the result is #f. #t = a mark/sweep ran now. Never an error
    // inside a fiber (supersedes the #4812 refusal), never destructive.
    // (gc-heap :reset) keeps the old destructive reset (gc-heap-reset!).
    add("gc-heap", [&ev, gc_heap_reset_impl](std::span<const EvalValue> a) -> EvalValue {
        if (!a.empty() && types::is_keyword(a[0])) {
            const auto k_idx = types::as_keyword_idx(a[0]);
            const std::string_view kw =
                k_idx < ev.keyword_table_.size() ? std::string_view(ev.keyword_table_[k_idx]) : "";
            if (kw == "reset" || kw == ":reset")
                return gc_heap_reset_impl();
        }
        // Issue #5561: quiesce and load host slots before the sweep. CLI
        // fiber bodies keep the full sweep stood down; this edge is the one
        // a concurrent safepoint synchronizes on. A null callback still
        // reads every slot.
        aura_host_gc_visit_slots(nullptr, nullptr);
        if (aura::messaging::g_gc_collect) {
            // Issue #5510: do NOT hold heap_mutex() across the collect.
            // The collector's root phase takes it itself (flush_gc_roots
            // walks string_heap_/pairs_ under it), so a non-recursive lock
            // here deadlocked the calling fiber as soon as the safepoint
            // started succeeding: collect_roots waited on a mutex this same
            // thread held. The safepoint stops every fiber; non-fiber
            // mutators are serialized by flush_gc_roots / compact_sweep.
            return types::make_bool(aura::messaging::g_gc_collect());
        }
        g_gc_heap_requests.fetch_add(1, std::memory_order_relaxed);
        int swept = aura::compiler::ir_inflight::reclaim_innermost();
        if (swept < 0)
            swept = ev.reclaim_tw_unreachable_now() ? 1 : 0;
        if (swept > 0) {
            // Issue #5738: explicit (gc-heap) aggressively returns empty regions
            // and glibc free pages back to the OS so spike-and-free RSS drops promptly.
            (void)aura::region_heap::global_heap().scavenge_free_regions(/*force_all=*/true);
#if defined(__GLIBC__)
            ::malloc_trim(0);
#endif
            g_gc_heap_collected.fetch_add(1, std::memory_order_relaxed);
            return types::make_bool(true);
        }
        // Stood down: arm the next periodic safepoint (both sweeps poll
        // this counter) instead of retrying here.
        g_gc_heap_deferred.fetch_add(1, std::memory_order_relaxed);
        ev.arm_file_heap_reclaim_trigger();
        return types::make_bool(false);
    });

    // (stats:get "gc-heap-stats") — Issue #4816: hash of the explicit-collection
    // counters and the file-heap free lists (the measurable face of "garbage
    // freed"). Facade-only like every *-stats dashboard (#1439).
    ObservabilityPrims::register_stats_impl("gc-heap-stats", [&ev](const auto&) -> EvalValue {
        const auto u = [](std::uint64_t v) {
            return types::make_int(static_cast<std::int64_t>(v));
        };
        const std::pair<std::string, EvalValue> kv[] = {
            {"requests", u(g_gc_heap_requests.load(std::memory_order_relaxed))},
            {"collected", u(g_gc_heap_collected.load(std::memory_order_relaxed))},
            {"deferred", u(g_gc_heap_deferred.load(std::memory_order_relaxed))},
            {"resets", u(g_gc_heap_resets.load(std::memory_order_relaxed))},
            {"file-reclaim-runs", u(ev.file_heap_reclaim_runs_for_test())},
            {"pairs", u(ev.pairs_size())},
            {"pairs-free", u(ev.pair_heap_free_slots())},
            {"pair-arena-owned", u(ev.pair_arena_owner_count())},
            {"request-arena-depth", u(aura::req_arena::active_stack().depth)},
            {"vectors", u(ev.vector_heap_size())},
            {"vectors-free", u(ev.vector_heap_free_slots())},
            {"strings-live", u(ev.string_heap_live_size())},
            {"strings-free", u(ev.string_heap_free_slots())},
            {"name-res-buckets", u(ev.name_res_bucket_count())},
            {"name-res-bytes", u(ev.name_res_account_bytes())},
            // 2026-12-09 review: the effective cap is budget-scaled now.
            {"name-res-cap", u(ev.name_res_cap_bytes())},
            {"workspace-tree-nodes", u(ev.workspace_tree_node_count())},
            {"densify-external-root-slots", u(ev.densify_external_root_slot_count())},
            {"evo-ring-capacity", u(aura::evo::trace_stats().capacity)},
            {"evo-ring-lines", u(aura::evo::trace_stats().lines)},
            {"evo-ring-bytes", u(aura::evo::trace_stats().bytes)},
            {"evo-ring-dropped", u(aura::evo::trace_stats().dropped)},
            // Issue #4891: closure owner stamps (0 off the prod face).
            {"closure-tenant-stamps", u(ev.closure_tenant_stamp_count())},
        };
        return build_kv_hash_a(ev, kv);
    });
}

void RegSplitParts::register_memory_gc_lifecycle_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    // (gc-freeze) — Mark current closure generation as "root".
    // The while loop's predicate/body closures are created before this
    // call (in persistent arena when in_task_context_=false).
    add("gc-freeze", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
        // Issue #4580: acquire load — next_id_ is a shared atomic now
        // (registering threads draw ids concurrently).
        // Issue #4704: the (gc-freeze) generation is pinned through the
        // MONOTONE floor watermark. A pending-body release lowers only the
        // pending-body PIN, so it can never CLOBBER this raise: the old
        // read-compare-then-write restore wrote the LOWER saved watermark
        // back and unpinned the closures (gc-freeze) had pinned, so the
        // next reclaim could free a LIVE closure.
        ev.raise_gc_freeze_closure_id(ev.next_id_.load(std::memory_order_acquire));
        return types::make_bool(true);
    });

    // (gc-temp) — Reset temp arena + clear temp closures + heap vectors.
    // Safe to call between benchmark tasks. Temp closures (those with
    // owner_arena == ev.temp_arena_) are erased, their arena memory freed O(1).
    // Module functions and while-loop closures (in persistent arena) survive.
    add("gc-temp", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
        if (!ev.temp_arena_)
            return types::make_bool(false);

        // Erase closures in temp arena
        // Issue #1888: tombstone lifetime before erase (ClosureView guard).
        // Issue #1990 (B-009): take unique_lock(closures_shards_[closures_shard_index(cid)].mu)
        // before iterating. Concurrent insert (e.g. apply_closure materializing a closure from
        // another fiber) would invalidate the iterators without the lock.
        // unique_lock because we erase.
        {
            // Issue #3867: bulk erase — unique-lock ALL shards in ascending
            // index order, then walk each shard's map.
            std::vector<std::unique_lock<std::shared_mutex>> cl_locks;
            cl_locks.reserve(ev.closures_shards_.size());
            for (auto& cl_sh : ev.closures_shards_)
                cl_locks.emplace_back(cl_sh.mu);
            ev.bump_closures_apply_epoch_public(); // Issue #3832
            for (auto& cl_sh : ev.closures_shards_) {
                for (auto it = cl_sh.map.begin(); it != cl_sh.map.end();) {
                    if (it->second.owner_arena == ev.temp_arena_) {
                        invalidate_closure_lifetime(it->second);
                        it = cl_sh.map.erase(it);
                    } else
                        ++it;
                }
            }
        }

        // Issue #4933: parsed query:pattern entries live in this arena —
        // drop them before the reset frees their memory.
        ev.clear_pattern_parse_cache();
        // Reset temp arena (O(1) — frees all cl_flat/cl_pool/copy_env)
        ev.temp_arena_->reset();
        // Record the eval-depth snapshot so memory-pressure knows
        // when to suggest "gc-temp" again.
        ev.last_gc_temp_eval_depth_ctx() = ev.eval_depth_ctx();

        // Clear heap vectors.
        // NOTE: ev.pairs_ and ev.string_heap_ are NOT cleared — result lists are
        // pair-based and contain string references. gc-temp is called
        // before the caller reads results. Use gc-heap separately to
        // clear strings/pairs when results are no longer needed.
        // ev.vector_heap_, ev.opaque_heap_ are safe to clear here.
        ev.error_values_.clear();
        ev.error_kind_marks_.clear(); // Issue #4909
        ev.error_values_.shrink_to_fit();
        {
            // Issue #4831: same publish-path peer as (gc-heap) — a live
            // agent body may mint into the registry while this cleanup runs.
            std::scoped_lock hlock(ev.hash_tables_mutex());
            std::scoped_lock<std::recursive_mutex> hash_registry(ev.alloc_storage_lock_);
            for (auto* fht : g_hash_tables)
                FlatHashTable::destroy(fht);
            g_hash_tables.clear();
            g_hash_tables.shrink_to_fit();
            g_hash_tenants.clear();
            g_hash_tenants.shrink_to_fit();
        }
        ev.vector_heap_.clear();
        ev.vector_heap_.shrink_to_fit();
        ev.vector_slot_tenants_.clear(); // Issue #4298
        ev.vector_slot_tenants_.shrink_to_fit();
        std::vector<std::pair<void*, void*>> native_fins;
        {
            // Issue #4386: shard locks are already released. alloc alone.
            std::scoped_lock<std::recursive_mutex> opq_lock(ev.alloc_storage_lock_);
            // Issue #4597: same drain as gc-heap. Finalizers run after the lock.
            native_fins = ev.ffi_runtime_.drain_native_finalizers(ev.opaque_heap_);
            ev.opaque_heap_.clear();
            ev.opaque_heap_.shrink_to_fit();
            // Issue #4459: vector_heap_ was cleared above. Pair and cell
            // freelists stay; those heaps were not reset.
            ev.abandon_vector_reuse_freelist();
        }
        for (const auto& fp : native_fins)
            FFIRuntime::run_native_finalizer(fp.first, fp.second);

        return types::make_bool(true);
    });

    // (gc-stats) — Return formatted string of all heap sizes for telemetry.
    ObservabilityPrims::register_stats_impl(
        "gc-stats", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            // Issue #1990 (B-009): take shared_lock(closures_shards_[closures_shard_index(cid)].mu)
            // for the read walk. shared_lock allows concurrent readers (other primitives that only
            // read closures_) to proceed without blocking. Capture size + root_count inside the
            // lock so the format below does not race with a concurrent insert/erase.
            std::uint64_t root_count = 0;
            std::size_t closure_count = 0;
            {
                // Issue #3867: bulk read — shared-lock ALL shards in ascending
                // index order, then sum sizes + root counts across shards.
                std::vector<std::shared_lock<std::shared_mutex>> cl_locks;
                cl_locks.reserve(ev.closures_shards_.size());
                for (auto& cl_sh : ev.closures_shards_)
                    cl_locks.emplace_back(cl_sh.mu);
                for (const auto& cl_sh : ev.closures_shards_) {
                    closure_count += cl_sh.map.size();
                    for (const auto& [id, _] : cl_sh.map) {
                        if (id < ev.gc_safe_closure_id())
                            ++root_count;
                    }
                }
            }
            // Issue #5476: the heap sizes come from one lock-held
            // snapshot, not five racing size() reads.
            const auto sizes = ev.heap_sizes_snapshot();
            std::size_t hash_slots = 0;
            {
                std::scoped_lock hlock(ev.hash_tables_mutex());
                hash_slots = g_hash_tables.size();
            }
            auto result = std::format(
                "string:{}/pairs:{}/cells:{}/err:{}/hash:{}/vec:{}/opq:{}/cls:{}/root:{}",
                sizes.strings, sizes.pairs, sizes.cells, sizes.errors, hash_slots, sizes.vectors,
                sizes.opaque, closure_count, root_count);
            auto sidx = ev.string_heap_.mint(result);
            return types::make_string(sidx);
        });

    // (gc-module "path") — Free a previously-loaded module's per-module
    // arena and remove it from the module cache. Returns #t on success,
    // #f if the path wasn't loaded. The path must match exactly what was
    // passed to (import) / (require) — for stdlib modules loaded via
    // AURA_PATH, this is the resolved absolute path.
    add("gc-module", [&ev, destroy_defuse_index](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0]))
            return types::make_bool(false);
        auto sidx = types::as_string_idx(a[0]);
        if (sidx >= ev.string_heap_.size())
            return types::make_bool(false);
        return types::make_bool(ev.gc_module(ev.string_at(sidx)));
    });

    // (gc-module-count) — Number of modules currently in the module cache.
    ObservabilityPrims::register_stats_impl(
        "gc-module-count", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            return make_int(static_cast<std::int64_t>(ev.modules_.size()));
        });
}

void RegSplitParts::register_memory_type_registry_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    // (type-registry-stats) — Issue #78: TypeRegistry observability.
    // Returns a hash with current size, generation, and predefined count.
    // Use this to monitor TypeRegistry growth in long-running sessions.
    ObservabilityPrims::register_stats_impl(
        "type-registry-stats", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            if (!ev.type_registry_) {
                return make_void();
            }
            auto& treg = *static_cast<aura::core::TypeRegistry*>(ev.type_registry_);
            std::vector<std::pair<std::string, EvalValue>> kv;
            kv.push_back({"size", make_int(static_cast<std::int64_t>(treg.size()))});
            kv.push_back({"generation", make_int(static_cast<std::int64_t>(treg.generation()))});
            kv.push_back({"predefined-count", make_int(static_cast<std::int64_t>(
                                                  aura::core::TypeRegistry::kPredefinedCount))});
            kv.push_back(
                {"user-types", make_int(static_cast<std::int64_t>(
                                   treg.size() - aura::core::TypeRegistry::kPredefinedCount))});
            kv.push_back(
                {"arena-bytes-used", make_int(static_cast<std::int64_t>(treg.arena_bytes_used()))});
            kv.push_back(
                {"arena-capacity", make_int(static_cast<std::int64_t>(treg.arena_capacity()))});
            kv.push_back(
                {"arena-chunks", make_int(static_cast<std::int64_t>(treg.arena_chunk_count()))});
            kv.push_back({"intern-size", make_int(static_cast<std::int64_t>(treg.intern_size()))});
            kv.push_back(
                {"name-index-size", make_int(static_cast<std::int64_t>(treg.name_index_size()))});
            kv.push_back(
                {"reclaim-epoch", make_int(static_cast<std::int64_t>(treg.reclaim_epoch()))});
            // Build a hash with the 10 keys.
            auto* ht = FlatHashTable::create(::aura::scale::kBits32);
            if (!ht)
                return make_void();
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto cap = ht->capacity;
            for (auto& [k, v] : kv) {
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
        });


    ArenaCompactIdle with_arena_compact_idle{ev};

    // (type-registry-compact) — Issue #78: reclaim all non-predefined
    // entries. Bumps the TypeRegistry generation so any TypeId from the
    // previous generation becomes stale. Returns the number of entries
    // reclaimed.
    // Issue #4404: same idle gate as arena:compact. A live MutationBoundary
    // returns 0 and does not reset the arena, bump type_registry_gen_, or
    // invalidate the persistent checker. A compact that runs (even when
    // it reclaims 0) publishes a new pin generation.
    add("type-registry-compact",
        [&ev, destroy_defuse_index, with_arena_compact_idle](const auto&) -> EvalValue {
            if (!ev.type_registry_)
                return make_int(0);
            return with_arena_compact_idle([&] {
                auto& treg = *static_cast<aura::core::TypeRegistry*>(ev.type_registry_);
                auto reclaimed = treg.compact();
                ev.note_type_registry_content_compacted();
                return make_int(static_cast<std::int64_t>(reclaimed));
            });
        });
}

void RegSplitParts::register_memory_arena_compact_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    ArenaCompactIdle with_arena_compact_idle{ev};
    // (mutate :arena-compact) — Issue #187 (P0): conservative arena buffer
    // compaction. Reclaims the unused tail of the main arena's pmr
    // buffer by rebuilding it at used-size + 25% headroom. Returns
    // the number of bytes reclaimed. Use (arena:compact-all) to
    // compact every per-module arena above the configured threshold.
    ev.primitives().add_hidden(
        "mw:arena-compact",
        [&ev, destroy_defuse_index, with_arena_compact_idle](const auto&) -> EvalValue {
            if (!ev.arena_)
                return make_int(0);
            // Issue #264 / #3269: defer same-fiber Guard; exclusive workspace
            // serializes other fibers' Guards across compact.
            return with_arena_compact_idle(
                [&] { return make_int(static_cast<std::int64_t>(ev.arena_->compact())); });
        });
    // (arena:defrag) — Issue #300 (P1): sliding-reclaim the
    // unused tail of the arena's buffer. Same underlying
    // mechanism as compact() (no live-object move), but counted
    // as a defrag attempt via stats_.defrag_attempted_count /
    // last_defrag_saved. See ASTArena::defrag() comment for the
    // pool-backed follow-up scope.
    sink_arena_prim("arena:defrag",
                    [&ev, destroy_defuse_index, with_arena_compact_idle](const auto&) -> EvalValue {
                        if (!ev.arena_)
                            return make_int(0);
                        return with_arena_compact_idle([&] {
                            // Explicit Agent call always runs (soft-gate only applies to
                            // auto-compact #1320).
                            auto saved = static_cast<std::int64_t>(ev.arena_->defrag());
                            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                                m->arena_defrag_attempted_total.fetch_add(
                                    1, std::memory_order_relaxed);
                                m->arena_defrag_saved_bytes_total.fetch_add(
                                    static_cast<std::uint64_t>(saved > 0 ? saved : 0),
                                    std::memory_order_relaxed);
                            }
                            return make_int(saved);
                        });
                    });
    // (mutate :arena-request-defrag) — Issue #300 Phase 3 + #1397 atomic
    // CAS semantics: set the defrag_requested flag on the main
    // arena. The actual defrag runs when something observes the
    // flag and decides to act (typically the main thread or a
    // fiber coordinator at the next safe opportunity).
    //
    // Returns the request's *newly-set* signal (atomic CAS): #t
    // on the call that actually transitions the flag from false to
    // true; #f on every subsequent call until the flag is reset
    // by (arena:defrag) or (arena:request-defrag-reset). The
    // same call also still emits the one-shot "no safepoint"
    // warning if the arena has no safepoint hook installed.
    //
    // To check safepoint registration status independently
    // (which the old "observed = registered" semantics used to
    // conflate), call `(arena:safepoint-registered?)` separately.
    ev.primitives().add_hidden("mw:arena-request-defrag",
                               [&ev, destroy_defuse_index](const auto&) -> EvalValue {
                                   if (!ev.arena_)
                                       return make_bool(false);
                                   const bool observed = ev.arena_->request_defrag();
                                   return make_bool(observed);
                               });
    // (arena:safepoint-registered?) — Issue #1390: boolean
    // query for whether the GC has registered a safepoint
    // callback. Operators can call this before requesting
    // defrag to decide whether to fall back to (arena:defrag-now).
    ObservabilityPrims::register_stats_impl("arena:safepoint-registered?",
                                            [&ev](const auto&) -> EvalValue {
                                                if (!ev.arena_)
                                                    return make_bool(false);
                                                return make_bool(ev.arena_->safepoint_registered());
                                            });
    // (arena:warn-no-safepoint) — Issue #1390: returns true iff
    // the one-shot "no safepoint registered" stderr warning has
    // already fired (i.e., request_defrag() was called while no
    // safepoint was registered). Read-only side-effect: fires
    // the warning the first time it's true. Operators can poll
    // this primitive to detect the misconfiguration.
    ObservabilityPrims::register_stats_impl("arena:warn-no-safepoint",
                                            [](const auto&) -> EvalValue {
                                                bool was = aura::ast::was_no_safepoint_warned();
                                                return make_bool(was);
                                            });

    // ── Issue #1320 Phase 1: explicit live-defrag policy primitive ──
    // (arena:defrag-now) — always run defrag (even during render soft-gate
    // soft-gate is only for auto path; Agent explicit call always acts).
    sink_arena_prim("arena:defrag-now",
                    [&ev, destroy_defuse_index, with_arena_compact_idle](const auto&) -> EvalValue {
                        if (!ev.arena_)
                            return make_int(0);
                        return with_arena_compact_idle([&] {
                            auto saved = static_cast<std::int64_t>(ev.arena_->defrag());
                            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                                m->arena_defrag_now_calls.fetch_add(1, std::memory_order_relaxed);
                                m->arena_defrag_attempted_total.fetch_add(
                                    1, std::memory_order_relaxed);
                                m->arena_defrag_saved_bytes_total.fetch_add(
                                    static_cast<std::uint64_t>(saved > 0 ? saved : 0),
                                    std::memory_order_relaxed);
                            }
                            return make_int(saved);
                        });
                    });

    // Issue #1518: (arena:live-compact) — mark + freelist relocate + deopt-coord.
    // Explicit Agent call always runs (force=true). Returns live objects marked.
    sink_arena_prim("arena:live-compact",
                    [&ev, destroy_defuse_index, with_arena_compact_idle](const auto&) -> EvalValue {
                        if (!ev.arena_)
                            return make_int(0);
                        if (ev.any_active_mutation_boundary()) {
                            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                                m->arena_compact_soft_gated_boundary_total.fetch_add(
                                    1, std::memory_order_relaxed);
                        }
                        return with_arena_compact_idle([&] {
                            const auto marked =
                                static_cast<std::int64_t>(ev.arena_->live_compact(/*force=*/true));
                            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                                // Issue #3269: best-effort snapshot — process counters may
                                // advance between load and store (lag of a few increments).
                                // Refresh on the next live-compact. Not a pairing; relaxed
                                // is enough.
                                m->arena_live_relocate_total.store(
                                    aura::core::arena_policy::live_relocate_total.load(
                                        std::memory_order_relaxed),
                                    std::memory_order_relaxed);
                                m->arena_compact_deopt_triggered_total.store(
                                    aura::core::arena_policy::compact_deopt_triggered_total.load(
                                        std::memory_order_relaxed),
                                    std::memory_order_relaxed);
                                m->arena_compact_deopt_throttled_total.store(
                                    aura::core::arena_policy::compact_deopt_throttled_total.load(
                                        std::memory_order_relaxed),
                                    std::memory_order_relaxed);
                                m->arena_frag_post_compact_bp.store(
                                    aura::core::arena_policy::frag_post_compact_bp.load(
                                        std::memory_order_relaxed),
                                    std::memory_order_relaxed);
                            }
                            return make_int(marked);
                        });
                    });
}

void RegSplitParts::register_memory_densify_mutation_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #2935: (arena:recover-moving-sticky-densify [retry?])
    // Agent recovery after sticky densify-off: re-register known roots,
    // clear sticky, optionally one-shot Moving densify. Optional bool arg
    // defaults to #t (retry densify). Soft never arms sticky → observe-only
    // when sticky is 0. Returns hash with recovery outcome + schema-2935.
    // Named arena:* (not mutate:*) — densify control, no AST write; avoids
    // side-effect-security mutate: surface (#2057) and SlimSurface mutate count.
    sink_arena_prim("arena:recover-moving-sticky-densify", [&ev](const auto& a) -> EvalValue {
        bool retry = true;
        if (!a.empty() && is_bool(a[0]))
            retry = as_bool(a[0]);
        const auto r = ev.recover_moving_sticky_densify_off(retry);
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
        insert_kv("sticky-was-on", r.sticky_was_on ? 1 : 0);
        insert_kv("sticky-cleared", r.sticky_cleared ? 1 : 0);
        insert_kv("roots-registered", static_cast<std::int64_t>(r.roots_registered));
        insert_kv("densify-retried", r.densify_retried ? 1 : 0);
        insert_kv("pin-contract-held", r.pin_contract_held ? 1 : 0);
        insert_kv("incomplete-remap", r.incomplete_remap ? 1 : 0);
        insert_kv("success", r.success ? 1 : 0);
        insert_kv("sticky-cleared-via-recovery-total",
                  static_cast<std::int64_t>(aura::core::densify_consistency::
                                                moving_sticky_cleared_via_recovery_total_v_read()));
        insert_kv(
            "densify-retry-after-recovery-total",
            static_cast<std::int64_t>(aura::core::densify_consistency::
                                          moving_densify_retry_after_recovery_total_v_read()));
        insert_kv("sticky-recovery-wired", 1);
        (insert_kv("schema-2935", 2935), insert_kv("schema-sticky-recovery-wired-compat", 2935));
        (insert_kv("issue-2935",
                   aura::core::densify_consistency::kMovingStickyDensifyRecoveryIssue),
         insert_kv("signature-aura-core-densify-consistency-k-moving-sticky-densify-recovery",
                   aura::core::densify_consistency::kMovingStickyDensifyRecoveryIssue));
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

    // Issue #3906: query:arena-live-compact-stats is registered only in
    // evaluator_primitives_obs_eval.cpp (richer GOP / pin / remap keys).
    // This memory.cpp duplicate (#1518) last-write-won; catalog seed (#3603)
    // is unchanged.

    // Issue #1355: Agent/test query for lightweight checkpoint stats.
    ObservabilityPrims::register_stats_impl(
        "query:mutation-lightweight-stats", [&ev](const auto&) -> EvalValue {
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            auto load = [](const std::atomic<std::uint64_t>& a) {
                return static_cast<std::int64_t>(a.load(std::memory_order_relaxed));
            };
            std::int64_t total = 0, commit = 0, rollback = 0, records = 0, depth = 0, active = 0;
            if (ev.workspace_flat_) {
                total = static_cast<std::int64_t>(ev.workspace_flat_->lightweight_total());
                commit = static_cast<std::int64_t>(ev.workspace_flat_->lightweight_commit_total());
                rollback =
                    static_cast<std::int64_t>(ev.workspace_flat_->lightweight_rollback_total());
                records =
                    static_cast<std::int64_t>(ev.workspace_flat_->lightweight_records_total());
                depth = static_cast<std::int64_t>(ev.workspace_flat_->render_lightweight_depth());
                active = ev.workspace_flat_->render_lightweight_active() ? 1 : 0;
            } else if (m) {
                total = load(m->mutation_lightweight_total);
                commit = load(m->mutation_lightweight_commit_total);
                rollback = load(m->mutation_lightweight_rollback_total);
            }
            auto sidx = ev.string_heap_.mint(std::format(
                "total={} commit={} rollback={} records={} depth={} active={} frame_commit={} "
                "schema=1355",
                total, commit, rollback, records, depth, active,
                m ? load(m->mutation_lightweight_frame_commit_total) : 0));
            return types::make_string(sidx);
        });

    // Issue #1355: int probes for Agent/tests.
    ObservabilityPrims::register_stats_impl(
        "mutation-lightweight-total", [&ev](const auto&) -> EvalValue {
            if (!ev.workspace_flat_)
                return make_int(0);
            return make_int(static_cast<std::int64_t>(ev.workspace_flat_->lightweight_total()));
        });
    // Issue #5144: metrics-face only. The Agent reads these through
    // (engine:metrics "mutation-lightweight-commit") — no public slot.
    ObservabilityPrims::register_stats_impl(
        "mutation-lightweight-commit", [&ev](const auto&) -> EvalValue {
            if (!ev.workspace_flat_)
                return make_int(0);
            return make_int(
                static_cast<std::int64_t>(ev.workspace_flat_->lightweight_commit_total()));
        });
    ObservabilityPrims::register_stats_impl(
        "mutation-lightweight-rollback", [&ev](const auto&) -> EvalValue {
            if (!ev.workspace_flat_)
                return make_int(0);
            return make_int(
                static_cast<std::int64_t>(ev.workspace_flat_->lightweight_rollback_total()));
        });
    ObservabilityPrims::register_stats_impl(
        "mutation-lightweight-records", [&ev](const auto&) -> EvalValue {
            if (!ev.workspace_flat_)
                return make_int(0);
            return make_int(
                static_cast<std::int64_t>(ev.workspace_flat_->lightweight_records_total()));
        });
    ObservabilityPrims::register_stats_impl("mutation-log-size", [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_flat_)
            return make_int(0);
        return make_int(static_cast<std::int64_t>(ev.workspace_flat_->mutation_count()));
    });
}

void RegSplitParts::register_memory_dispatch_stats_primitives(PrimRegistrar add, Evaluator& ev) {
    // ── Issue #1356: HotTierTable dispatch stats ──
    ObservabilityPrims::register_stats_impl(
        "query:prim-dispatch-stats", [&ev](const auto&) -> EvalValue {
            auto& p = ev.primitives();
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            const auto hot_sz = static_cast<std::int64_t>(p.hot_table_size());
            const auto hits = static_cast<std::int64_t>(p.hot_dispatch_hits());
            const auto hits_r = static_cast<std::int64_t>(p.hot_dispatch_hits_render());
            const auto cold = static_cast<std::int64_t>(p.cold_dispatch_fallback());
            if (m) {
                m->prim_hot_table_size.store(static_cast<std::uint64_t>(hot_sz),
                                             std::memory_order_relaxed);
                m->prim_hot_dispatch_hits.store(static_cast<std::uint64_t>(hits),
                                                std::memory_order_relaxed);
                m->prim_hot_dispatch_hits_render.store(static_cast<std::uint64_t>(hits_r),
                                                       std::memory_order_relaxed);
                m->prim_cold_dispatch_fallback.store(static_cast<std::uint64_t>(cold),
                                                     std::memory_order_relaxed);
            }
            auto sidx = ev.string_heap_.mint(std::format(
                "hot_table_size={} hot_dispatch_hits={} hot_dispatch_hits_render={} "
                "cold_dispatch_fallback={} hot_meta_count={} schema=1356",
                hot_sz, hits, hits_r, cold, static_cast<std::int64_t>(p.hot_meta_count())));
            return types::make_string(sidx);
        });
    ObservabilityPrims::register_stats_impl("prim-hot-table-size", [&ev](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(ev.primitives().hot_table_size()));
    });
    add("prim-hot-dispatch-hits", [&ev](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(ev.primitives().hot_dispatch_hits()));
    });
    add("prim-cold-dispatch-fallback", [&ev](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(ev.primitives().cold_dispatch_fallback()));
    });

    // ── Issue #1357: render prim latency + frame time histogram ──
    ObservabilityPrims::register_stats_impl(
        "query:render-prim-call-stats", [&ev](const auto&) -> EvalValue {
            namespace rt = aura::compiler::render_telemetry;
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            if (m)
                m->render_obs_query_hits.fetch_add(1, std::memory_order_relaxed);
            // Compact string of tracked hot prims with calls/mean/min/max.
            std::string out = "schema=1357 active=1 ";
            std::uint64_t tracked_calls = 0;
            for (std::size_t i = 0; i < rt::kTrackedRenderPrimCount; ++i) {
                const auto& s = rt::tracked_prim_stats(i);
                const auto c = s.call_count.load(std::memory_order_relaxed);
                if (c == 0)
                    continue;
                tracked_calls += c;
                const auto tot = s.total_ns.load(std::memory_order_relaxed);
                const auto mean = tot / c;
                auto mn = s.min_ns.load(std::memory_order_relaxed);
                if (mn == std::numeric_limits<std::uint64_t>::max())
                    mn = 0;
                const auto mx = s.max_ns.load(std::memory_order_relaxed);
                out += std::format("{}:calls={} mean_ns={} min_ns={} max_ns={} ",
                                   rt::kTrackedRenderPrims[i], c, mean, mn, mx);
            }
            // Also surface slot-table hits for this Evaluator.
            std::uint64_t slot_calls = 0;
            for (const auto& s : ev.prim_latency_table()) {
                if (s)
                    slot_calls += s->call_count.load(std::memory_order_relaxed);
            }
            out += std::format("tracked_calls={} slot_table_calls={} samples={}", tracked_calls,
                               slot_calls, m ? m->render_prim_latency_samples.load() : 0);
            auto sidx = ev.string_heap_.mint(std::move(out));
            return types::make_string(sidx);
        });

    ObservabilityPrims::register_stats_impl(
        "query:render-frame-time-histogram", [&ev](const auto&) -> EvalValue {
            namespace rt = aura::compiler::render_telemetry;
            auto& ft = rt::global_frame_time_stats();
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            if (m)
                m->render_obs_query_hits.fetch_add(1, std::memory_order_relaxed);
            const auto frames = ft.total_frames.load(std::memory_order_relaxed);
            const auto tot = ft.total_ns.load(std::memory_order_relaxed);
            const auto mean = frames ? tot / frames : 0;
            auto mn = ft.min_ns.load(std::memory_order_relaxed);
            if (mn == std::numeric_limits<std::uint64_t>::max())
                mn = 0;
            const auto mx = ft.max_ns.load(std::memory_order_relaxed);
            std::string buckets;
            for (int i = 0; i < rt::kFrameTimeBuckets; ++i) {
                if (i)
                    buckets += ',';
                buckets += std::to_string(
                    ft.bucket_counts[static_cast<std::size_t>(i)].load(std::memory_order_relaxed));
            }
            // Frames under 16ms (buckets 0..8 cover 0-16ms)
            std::uint64_t under_16 = 0;
            for (int i = 0; i <= 8; ++i)
                under_16 +=
                    ft.bucket_counts[static_cast<std::size_t>(i)].load(std::memory_order_relaxed);
            auto sidx = ev.string_heap_.mint(std::format(
                "schema=1357 total_frames={} mean_frame_ns={} min_ns={} max_ns={} under_16ms={} "
                "buckets=[{}] labels=0-1,1-2,2-4,4-6,6-8,8-10,10-12,12-14,14-16,16-20,20-33,>33ms",
                frames, mean, mn, mx, under_16, buckets));
            return types::make_string(sidx);
        });

    // Int probes for tests
    ObservabilityPrims::register_stats_impl(
        "render-prim-latency-samples", [&ev](const auto&) -> EvalValue {
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            const auto global =
                aura::compiler::render_telemetry::g_render_prim_latency_samples.load(
                    std::memory_order_relaxed);
            if (m)
                m->render_prim_latency_samples.store(global, std::memory_order_relaxed);
            return make_int(static_cast<std::int64_t>(global));
        });
    ObservabilityPrims::register_stats_impl(
        "render-frame-time-samples", [](const auto&) -> EvalValue {
            auto& ft = aura::compiler::render_telemetry::global_frame_time_stats();
            return make_int(
                static_cast<std::int64_t>(ft.total_frames.load(std::memory_order_relaxed)));
        });
}

void RegSplitParts::register_memory_arena_policy_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    ArenaCompactIdle with_arena_compact_idle{ev};
    // (arena:defrag-requested?) — query the defrag request flag.
    // Returns #t if a defrag was requested and not yet acted on,
    // #f otherwise. Foundation for fiber-coordinated defrag —
    // the fiber safepoint can read this and yield if set.
    ObservabilityPrims::register_stats_impl("arena:defrag-requested?",
                                            [&ev, destroy_defuse_index](const auto&) -> EvalValue {
                                                if (!ev.arena_)
                                                    return make_bool(false);
                                                return make_bool(ev.arena_->defrag_requested());
                                            });
    sink_arena_prim("arena:compact-all",
                    [&ev, destroy_defuse_index, with_arena_compact_idle](const auto&) -> EvalValue {
                        if (!ev.arena_group_)
                            return make_int(0);
                        return with_arena_compact_idle([&] {
                            return make_int(
                                static_cast<std::int64_t>(ev.arena_group_->auto_compact()));
                        });
                    });
    // (arena:adaptive-compact [name]) — Issue #335: adaptive
    // variant of compact-all that uses the per-module
    // savings-EMA to lower the trigger threshold when
    // recent compactions were productive. name is
    // optional; when provided, only that module is
    // compacted. When omitted, all modules are checked
    // individually. Returns total bytes reclaimed.
    sink_arena_prim(
        "arena:adaptive-compact",
        [&ev, destroy_defuse_index, with_arena_compact_idle](const auto& a) -> EvalValue {
            if (!ev.arena_group_)
                return make_int(0);
            if (a.size() == 1 && is_string(a[0])) {
                auto idx = as_string_idx(a[0]);
                if (idx >= ev.string_heap_.size())
                    return make_int(0);
            }
            return with_arena_compact_idle([&] {
                if (a.size() == 1 && is_string(a[0])) {
                    auto idx = as_string_idx(a[0]);
                    const auto& name = ev.string_at(idx);
                    return make_int(
                        static_cast<std::int64_t>(ev.arena_group_->adaptive_compact(name)));
                }
                return make_int(static_cast<std::int64_t>(ev.arena_group_->adaptive_compact_all()));
            });
        });
    // (mutate :arena-compact-with-policy name policy) — Issue #430:
    // manual policy override. policy is one of:
    //   "force" — always compact (no threshold check)
    //   "auto"  — consult adaptive threshold (default
    //             behavior of arena:adaptive-compact)
    //   "skip"  — never compact (bumps skip counter
    //             so observability can see the manual skip)
    // Returns bytes reclaimed. Use "force" sparingly —
    // compaction is O(capacity) and can stall the
    // worker thread. The intended use case is a
    // memory-pressure watchdog that has decided the
    // adaptive threshold is too lax for the current
    // workload.
    ev.primitives().add_hidden(
        "mw:arena-compact-with-policy",
        [&ev, destroy_defuse_index, with_arena_compact_idle](const auto& a) -> EvalValue {
            if (!ev.arena_group_)
                return make_int(0);
            if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
                return make_void(); // bad-arg signal; same shape as other primitives in this file
            auto nidx = as_string_idx(a[0]);
            auto pidx = as_string_idx(a[1]);
            if (nidx >= ev.string_heap_.size() || pidx >= ev.string_heap_.size())
                return make_int(0);
            const auto& name = ev.string_at(nidx);
            const auto& policy = ev.string_at(pidx);
            aura::ast::ArenaGroup::CompactPolicy p = aura::ast::ArenaGroup::CompactPolicy::Skip;
            if (policy == "force")
                p = aura::ast::ArenaGroup::CompactPolicy::Force;
            else if (policy == "auto")
                p = aura::ast::ArenaGroup::CompactPolicy::Auto;
            else if (policy == "skip")
                p = aura::ast::ArenaGroup::CompactPolicy::Skip;
            else
                return make_void(); // unknown policy → no-op (no arena state change)
            return with_arena_compact_idle([&] {
                return make_int(
                    static_cast<std::int64_t>(ev.arena_group_->compact_with_policy(name, p)));
            });
        });
    // (arena:should-auto-compact? name) — Issue #335: cheap
    // O(1) probe that returns #t when the per-module
    // fragmentation ratio is at or above the adaptive
    // threshold. Used by the memory_pressure sampling
    // loop to decide whether to compact before the
    // critical threshold.
    sink_arena_prim("arena:should-auto-compact?",
                    [&ev, destroy_defuse_index](const auto& a) -> EvalValue {
                        if (a.empty() || !is_string(a[0]) || !ev.arena_group_)
                            return make_bool(false);
                        auto idx = as_string_idx(a[0]);
                        if (idx >= ev.string_heap_.size())
                            return make_bool(false);
                        const auto& name = ev.string_at(idx);
                        return make_bool(ev.arena_group_->should_auto_compact(name));
                    });
    // (arena:adaptive-stats) — Issue #335: returns the
    // adaptive-compact counters as a 2-tuple
    // (trigger-count . skip-count). Stats-only.
    ObservabilityPrims::register_stats_impl(
        "arena:adaptive-stats", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            if (!ev.arena_group_)
                return make_pair(ev.pairs_.size()); // empty pair
            const auto trig = ev.arena_group_->auto_compact_trigger_count();
            const auto skip = ev.arena_group_->auto_compact_skip_count();
            // Issues #1072 / #1488: return (trigger . skip) as ints only —
            // never string_heap_.push_back discarded intermediates (pollution
            // on long-running observability poll loops).
            auto car_idx = ev.pairs_.size();
            ev.pairs_.push_back({make_int(static_cast<std::int64_t>(trig)),
                                 make_int(static_cast<std::int64_t>(skip))});
            return make_pair(car_idx);
        });
    sink_arena_prim("arena:shrink-to-fit", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
        if (!ev.arena_)
            return make_void();
        ev.arena_->shrink_to_fit();
        return make_void();
    });
    // (arena:set-compact-threshold pct) — Issue #187: configure the
    // fragmentation ratio at which (arena:compact-all) triggers a
    // compact. pct is 0-95 (clamped). 50 = default.
    sink_arena_prim(
        "arena:set-compact-threshold", [&ev, destroy_defuse_index](const auto& a) -> EvalValue {
            if (a.empty() || !is_int(a[0]) || !ev.arena_group_)
                return make_void();
            ev.arena_group_->set_compact_threshold(static_cast<double>(as_int(a[0])) / 100.0);
            return make_void();
        });
    // (arena:estimate) — Issue #187: bytes that could be reclaimed
    // by a (mutate :arena-compact). Cheap O(1) check, no side effects.
    ObservabilityPrims::register_stats_impl(
        "arena:estimate", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            if (!ev.arena_)
                return make_int(0);
            return make_int(static_cast<std::int64_t>(ev.arena_->compact_estimate()));
        });
}

void RegSplitParts::register_memory_defrag_stats_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    // (arena:defrag-stats) — Issue #300 (P1): live-object
    // defragmentation observability. Returns a 5-tuple:
    //   (compaction-count
    //    defrag-attempted-count      ; # of defrag() calls (0 in foundation)
    //    fragmentation-bp           ; (cap-used)/cap in basis points 0-10000
    //    wasted-bytes               ; alignment padding total
    //    compact-estimate-bytes)    ; upper bound on what compact() can save
    // All ints. Sum across arena_group_ if available, else main arena.
    // Issue #300 foundation: defrag-attempted-count is always 0; the
    // field exists so follow-up commits (B/C) can increment without
    // changing the primitive's contract.
    ObservabilityPrims::register_stats_impl(
        "arena:defrag-stats", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            std::size_t compact_count = 0;
            std::size_t defrag_count = 0;
            std::size_t wasted = 0;
            std::size_t cap = 0;
            std::size_t used = 0;
            std::size_t compact_est = 0;
            // Sum across the main arena (ev.arena_) AND any per-module
            // arenas (ev.arena_group_). Issue #300 foundation: the
            // (arena:defrag) primitive operates on ev.arena_, so we
            // must include its stats in the read path for the
            // defrag_attempted_count to reflect the increment.
            if (ev.arena_) {
                auto s = ev.arena_->stats();
                compact_count += s.compaction_count;
                defrag_count += s.defrag_attempted_count;
                wasted += s.wasted;
                cap += s.capacity;
                used += s.used;
                compact_est += ev.arena_->compact_estimate();
            }
            if (ev.arena_group_) {
                auto per_module = ev.arena_group_->module_stats();
                for (auto& [name, s] : per_module) {
                    (void)name;
                    compact_count += s.compaction_count;
                    defrag_count += s.defrag_attempted_count;
                    wasted += s.wasted;
                    cap += s.capacity;
                    used += s.used;
                }
                for (auto& [name, s] : per_module) {
                    (void)s;
                    compact_est += ev.arena_group_->module_arena(name).compact_estimate();
                }
            }
            std::int64_t frag_bp = ::aura::compiler::basis_points(cap - used, cap);
            // Build 5-tuple via (e1 . (e2 . (e3 . (e4 . e5)))) pattern,
            // matching the issue body contract. Cell order:
            //   e1=compaction-count, e2=defrag-attempted-count,
            //   e3=fragmentation-bp, e4=wasted-bytes,
            //   e5=compact-estimate-bytes (terminal int).
            auto p4 = ev.pairs_.size();
            ev.pairs_.push_back({make_int(static_cast<std::int64_t>(wasted)),
                                 make_int(static_cast<std::int64_t>(compact_est))});
            auto p3 = ev.pairs_.size();
            ev.pairs_.push_back({make_int(frag_bp), make_pair(p4)});
            auto p2 = ev.pairs_.size();
            ev.pairs_.push_back({make_int(static_cast<std::int64_t>(defrag_count)), make_pair(p3)});
            auto p1 = ev.pairs_.size();
            ev.pairs_.push_back(
                {make_int(static_cast<std::int64_t>(compact_count)), make_pair(p2)});
            return make_pair(p1);
        });
    // (arena:stats-json) — Issue #187: JSON snapshot of all managed
    // arenas (capacity, used, fragmentation, compaction count). For
    // dashboards and auto-tuners. Returns the JSON as a string.
    ObservabilityPrims::register_stats_impl(
        "arena:stats-json", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            std::string out;
            if (ev.arena_group_) {
                out = ev.arena_group_->stats_json();
            } else if (ev.arena_) {
                // Single-arena fallback: emit a one-entry JSON manually.
                auto s = ev.arena_->stats();
                out = std::format("{{\"arenas\":[{{\"name\":\"main\",\"used\":{},\"capacity\":{},"
                                  "\"peak_used\":{},\"allocs\":{},\"compaction_count\":{},"
                                  "\"last_compaction_saved\":{},\"total_compaction_saved\":{},"
                                  "\"fragmentation_ratio\":{:.3f},"
                                  "\"defrag_attempted_count\":{},\"last_defrag_saved\":{}}}],"
                                  "\"compact_threshold\":0.5}}",
                                  s.used, s.capacity, s.peak_used, s.allocation_count,
                                  s.compaction_count, s.last_compaction_saved,
                                  s.total_compaction_saved, s.fragmentation_ratio(),
                                  s.defrag_attempted_count, s.last_defrag_saved);
            } else {
                out = "{\"arenas\":[]}";
            }
            auto sidx = ev.string_heap_.mint(out);
            return types::make_string(sidx);
        });
}

namespace {

    struct OsRss {
        std::uint64_t rss = 0;
        std::uint64_t anon = 0;
        std::uint64_t minflt = 0;
    };

    [[nodiscard]] OsRss read_os_rss() noexcept {
        OsRss out;
        if (FILE* f = std::fopen("/proc/self/smaps_rollup", "r")) {
            char buf[256];
            while (std::fgets(buf, sizeof buf, f) != nullptr) {
                unsigned long kb = 0;
                if (std::sscanf(buf, "Rss: %lu", &kb) == 1)
                    out.rss = static_cast<std::uint64_t>(kb) * ::aura::scale::kOneK;
                else if (std::sscanf(buf, "Anonymous: %lu", &kb) == 1)
                    out.anon = static_cast<std::uint64_t>(kb) * ::aura::scale::kOneK;
            }
            std::fclose(f);
        }
        rusage ru{};
        if (::getrusage(RUSAGE_SELF, &ru) == 0)
            out.minflt = static_cast<std::uint64_t>(ru.ru_minflt);
        return out;
    }

    [[nodiscard]] double waste_ratio(std::uint64_t capacity, std::uint64_t used) noexcept {
        if (capacity == 0 || used >= capacity)
            return 0;
        return static_cast<double>(capacity - used) / static_cast<double>(capacity);
    }

    void append_sub(std::string& out, const char* name, std::uint64_t capacity, std::uint64_t used,
                    std::uint64_t upstream, std::uint64_t alloc_calls, std::uint64_t live,
                    bool first) {
        if (!first)
            out.push_back(',');
        out += std::format("\"{}\":{{\"capacity\":{},\"used\":{},\"upstream_bytes\":{},"
                           "\"alloc_calls\":{},\"live_objects\":{},\"waste_ratio\":{:.6f}}}",
                           name, capacity, used, upstream, alloc_calls, live,
                           waste_ratio(capacity, used));
    }

    // Issue #6039: the cell heap is an append-only slot pool. Keep used bytes
    // as the allocated-slot high-water, report live_objects as reusable-pool
    // live slots, and expose the high-water slot count separately.
    void append_cells_sub(std::string& out, const char* name, std::uint64_t capacity,
                          std::uint64_t used, std::uint64_t live, std::uint64_t high_water,
                          bool first) {
        if (!first)
            out.push_back(',');
        const std::uint64_t free_slots = high_water > live ? high_water - live : 0;
        out += std::format("\"{}\":{{\"capacity\":{},\"used\":{},\"upstream_bytes\":0,"
                           "\"alloc_calls\":0,\"live_objects\":{},\"high_water_objects\":{},"
                           "\"free_slots\":{},\"waste_ratio\":{:.6f}}}",
                           name, capacity, used, live, high_water, free_slots,
                           waste_ratio(capacity, used));
    }

    // Issue #5636: one JSON object. capacity_bytes is the sum of the three
    // rollup buckets (process_image, ast_arena, runtime_heap), which partition
    // RSS. The other subsystems are the breakdown inside runtime_heap.
    [[nodiscard]] std::string alloc_stats_json(Evaluator& ev) {
        const OsRss os = read_os_rss();
        const auto arenas = aura::ast::live_arena_account();
        std::uint64_t ast_resident = arenas.resident;
        const std::uint64_t rss_anon = os.anon;
        if (ast_resident > rss_anon)
            ast_resident = rss_anon;
        const std::uint64_t rss_file = os.rss >= rss_anon ? os.rss - rss_anon : 0;
        const std::uint64_t runtime_heap = rss_anon - ast_resident;

        std::uint64_t upstream = 0;
        if (auto* svc = static_cast<CompilerService*>(ev.compiler_service()))
            upstream = svc->arena_upstream_bytes_total();

        const auto pair_vec = static_cast<std::uint64_t>(ev.pairs().capacity()) * sizeof(Pair);
        const std::uint64_t pair_bytes = pair_vec + aura_pair_storage_bytes();
        const std::uint64_t pair_used =
            static_cast<std::uint64_t>(ev.pairs().size()) * sizeof(Pair);

        const std::uint64_t cell_cap = ev.cells().account_bytes();
        const auto [cell_slots, cell_live] = ev.cell_counts();
        const std::uint64_t cell_used = static_cast<std::uint64_t>(cell_slots) * 8;
        const auto [env_slots, env_live] = ev.env_frame_counts();

        const std::uint64_t string_bytes = ev.string_heap_mut().account_bytes();
        const std::uint64_t string_live = static_cast<std::uint64_t>(ev.string_heap_size());

        const auto flat_n = aura::core::alloc_account::flat_nodes().load();
        const std::uint64_t flat_bytes = flat_n * ::aura::scale::kOneTwentyEight;

        const auto pcv = aura::core::alloc_account::pcv_bytes().load();
        const auto ir_n = aura::core::alloc_account::ir_insns().load();
        const std::uint64_t ir_bytes = ir_n * ::aura::scale::kFortyEight;

        const auto fiber_b = aura::core::alloc_account::fiber_bytes().load();
        const auto fiber_live = static_cast<std::uint64_t>(std::max<std::int64_t>(
            aura::serve::metrics::per_fiber_stack_pool_stats().live_stacks.load(
                std::memory_order_relaxed),
            0));

        const std::uint64_t name_bytes = ev.name_res_account_bytes();

        // Issue #5667: root-flat growth surface. Node slots can stay stable
        // while the tag/arity bucket array or dirty columns ratchet up, so
        // report both the lifecycle counts and the index capacity.
        std::uint64_t flat_total_nodes = 0;
        std::uint64_t flat_live_nodes = 0;
        std::uint64_t flat_free_slots = 0;
        std::uint64_t tag_arity_buckets = 0;
        std::uint64_t tag_arity_keys = 0;
        if (auto* root_flat = ev.workspace_flat()) {
            const auto lifecycle = root_flat->node_lifecycle_stats();
            flat_total_nodes = static_cast<std::uint64_t>(lifecycle.total_slots);
            flat_live_nodes = static_cast<std::uint64_t>(lifecycle.live_nodes);
            flat_free_slots = static_cast<std::uint64_t>(lifecycle.free_slots);
            tag_arity_buckets =
                static_cast<std::uint64_t>(root_flat->tag_arity_index_bucket_count());
            tag_arity_keys = static_cast<std::uint64_t>(root_flat->tag_arity_index_size());
        }

        const std::uint64_t heap_used = pair_used + cell_used + string_bytes + flat_bytes + pcv +
                                        ir_bytes + fiber_b + name_bytes;
        const std::uint64_t capacity = rss_file + ast_resident + runtime_heap;
        const std::uint64_t used = arenas.used + heap_used + rss_file;

        std::string out;
        out.reserve(1400);
        const auto mi = mallinfo2();
        std::size_t hash_slots = 0;
        {
            std::scoped_lock hlock(ev.hash_tables_mutex());
            hash_slots = g_hash_tables.size();
        }
        out += std::format(
            "{{\"switch_snaps\":{},\"env_frames\":{},\"env_frames_live\":{},"
            "\"env_frames_high_water\":{},\"closures\":{},\"pair_arena_owned\":{},"
            "\"pairs_free\":{},\"req_arena_depth\":{},\"hash_tables\":{},\"hash_"
            "free\":{},"
            "\"escape_gate_entries\":{},\"malloc_live_bytes\":{},\"malloc_mmap_bytes\":{},"
            "\"malloc_total_live_bytes\":{},\"malloc_free_bytes\":{},"
            "\"flat_total_nodes\":{},\"flat_live_nodes\":{},\"flat_free_slots\":{},"
            "\"tag_arity_buckets\":{},\"tag_arity_keys\":{},"
            "\"rss_bytes\":{},\"minor_faults\":{},\"capacity_bytes\":{},"
            "\"used_bytes\":{},\"waste_ratio\":{:.6f},\"subsystems\":{{",
            ev.switch_define_snap_count(), env_slots, env_live, env_slots, ev.closures_size(),
            static_cast<unsigned long long>(ev.pair_arena_owner_count()),
            static_cast<unsigned long long>(ev.pair_heap_free_slots()),
            static_cast<unsigned long long>(aura::req_arena::active_stack().depth),
            static_cast<unsigned long long>(hash_slots),
            static_cast<unsigned long long>(ev.hash_table_free_slots()),
            static_cast<unsigned long long>(aura_escape_move_gate_entry_count()), mi.uordblks,
            mi.hblkhd, mi.uordblks + mi.hblkhd, mi.fordblks, flat_total_nodes, flat_live_nodes,
            flat_free_slots, tag_arity_buckets, tag_arity_keys, os.rss, os.minflt, capacity, used,
            waste_ratio(capacity, used));
        append_sub(out, "process_image", rss_file, rss_file, 0, 0, 0, true);
        append_sub(out, "ast_arena", ast_resident, arenas.used, upstream, arenas.alloc_calls,
                   arenas.arenas, false);
        append_sub(out, "runtime_heap", runtime_heap, heap_used, 0, 0, 0, false);
        append_sub(out, "flat_ast_columns", flat_bytes, flat_bytes, 0, flat_n, flat_n, false);
        append_sub(out, "pcv_heap", pcv, pcv, 0, 0, 0, false);
        append_sub(out, "ir_soa_slab", ir_bytes, ir_bytes, 0, ir_n, ir_n, false);
        append_sub(out, "runtime_pairs", pair_bytes, pair_used, 0, 0, ev.pairs().size(), false);
        append_cells_sub(out, "runtime_cells", cell_cap, cell_used, cell_live, cell_slots, false);
        append_sub(out, "string_heap", string_bytes, string_bytes, 0, 0, string_live, false);
        append_sub(out, "fiber_nursery", fiber_b, fiber_b, 0, 0, fiber_live, false);
        append_sub(out, "name_res_by_node", name_bytes, name_bytes, 0, 0,
                   ev.name_res_bucket_count(), false);
        if (auto* treg = static_cast<aura::core::TypeRegistry*>(ev.type_registry_ptr())) {
            const std::uint64_t treg_used = static_cast<std::uint64_t>(treg->arena_bytes_used());
            const std::uint64_t treg_cap = static_cast<std::uint64_t>(treg->arena_capacity());
            append_sub(out, "type_registry", treg_cap, treg_used, 0, 0,
                       static_cast<std::uint64_t>(treg->size()), false);
        }
        out += "}}";
        return out;
    }

} // namespace

std::string alloc_stats_json_for_trace(Evaluator& ev) {
    return alloc_stats_json(ev);
}

void register_alloc_stats(Evaluator& ev) {
    ObservabilityPrims::register_stats_impl("engine:alloc-stats", [&ev](const auto&) -> EvalValue {
        const auto out = alloc_stats_json(ev);
        auto sidx = ev.string_heap_mut().mint(out);
        return types::make_string(sidx);
    });
}

void RegSplitParts::register_memory_string_pool_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    // (mutate :string-pool-compact) — Issue #187 (P0): rehash the workspace's
    // StringPool to the smallest power-of-2 capacity that still
    // holds all live entries. Reclaims hash_tbl_ memory. Returns
    // bytes reclaimed. SymIds are stable (buf_ is monotonic).
    ev.primitives().add_hidden(
        "mw:string-pool-compact", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            if (!ev.workspace_pool_ && !ev.canonical_pool())
                return make_int(0);
            auto* pool = ev.workspace_pool_ ? ev.workspace_pool_ : ev.canonical_pool();
            return make_int(static_cast<std::int64_t>(pool->compact()));
        });
    // (string-pool:stats) — Issue #187: StringPool observability.
    // Returns hash {entries, capacity, load-factor, data-size,
    // hash-bytes, fragmentation}.
    // (Built inline using the same hash-build pattern as
    //  gc-arena-info above.)
    ObservabilityPrims::register_stats_impl(
        "string-pool:stats", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            if (!ev.workspace_pool_ && !ev.canonical_pool())
                return make_void();
            auto* pool = ev.workspace_pool_ ? ev.workspace_pool_ : ev.canonical_pool();
            std::size_t entries = pool->entry_count();
            std::size_t cap = pool->hash_capacity();
            double lf = pool->load_factor();
            std::size_t ds = pool->data_size();
            std::size_t hb = pool->hash_table_bytes();
            double frag = pool->buf_fragmentation();

            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                auto* ht = FlatHashTable::create(8);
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
                    auto kidx = ev.string_heap_.mint(k);
                    EvalValue key_ev = make_string(kidx);
                    bool inserted = false;
                    for (std::size_t at = 0; at < hcap; ++at) {
                        auto idx = ((h >> 1) + at) & (hcap - 1);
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
            };
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"entries", make_int(static_cast<std::int64_t>(entries))},
                {"capacity", make_int(static_cast<std::int64_t>(cap))},
                {"load-factor", make_float(lf)},
                {"data-size", make_int(static_cast<std::int64_t>(ds))},
                {"hash-bytes", make_int(static_cast<std::int64_t>(hb))},
                {"fragmentation", make_float(frag)},
            };
            return build_hash(kv);
        });
}

void RegSplitParts::register_memory_dirty_primitives(PrimRegistrar add, Evaluator& ev,
                                                     std::function<void()> destroy_defuse_index) {
    // (query :reasons node-id) — Issue #188: return the per-node
    // dirty-reason bitmask. Useful for the type checker to decide
    // which targeted re-analysis pass to run, and for diagnostics
    // to surface "why is this node dirty". Bit values:
    //   0x01 = general (re-infer), 0x02 = constraint, 0x04 = occurrence,
    //   0x08 = ownership, 0x10 = coercion, 0x20 = struct, 0x40 = defuse,
    //   0x80 = ppa-hint. Returns 0 for clean nodes or out-of-range ids.
    // Multi-arg (node-id) — public add(); not zero-arity stats.
    ev.primitives().add_hidden(
        "qr:reasons", [&ev, destroy_defuse_index](const auto& a) -> EvalValue {
            if (a.empty() || !is_int(a[0]))
                return make_int(0);
            if (!ev.workspace_flat_)
                return make_int(0);
            auto id = static_cast<aura::ast::NodeId>(as_int(a[0]));
            return make_int(static_cast<std::int64_t>(ev.workspace_flat_->dirty_reasons(id)));
        });
    // (query :ppa-reasons node-id) — Issue #277: return the per-node
    // PPA dirty bitmask from the orthogonal ppa_dirty_ column.
    //   0x01 = timing, 0x02 = power, 0x04 = area, 0x08 = backend-hint.
    ev.primitives().add_hidden(
        "qr:ppa-reasons", [&ev, destroy_defuse_index](const auto& a) -> EvalValue {
            if (a.empty() || !is_int(a[0]))
                return make_int(0);
            if (!ev.workspace_flat_)
                return make_int(0);
            auto id = static_cast<aura::ast::NodeId>(as_int(a[0]));
            return make_int(static_cast<std::int64_t>(ev.workspace_flat_->ppa_dirty_reasons(id)));
        });
    // (dirty:counts) — Issue #188/#262/#277: aggregate per-reason dirty counts
    // across the workspace. Returns hash with integer fields:
    //   general, constraint, occurrence, ownership, coercion,
    //   struct, defuse, ppa-hint, timing, power, area, backend-hint, total
    //   (total is the number of dirty nodes, not the sum of bits).
    // Built inline using the same hash-build pattern as gc-arena-info.
    ObservabilityPrims::register_stats_impl(
        "dirty:counts", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
            if (!ev.workspace_flat_)
                return make_void();
            std::size_t gen = 0, con = 0, occ = 0, own = 0, coe = 0;
            std::size_t str = 0, def = 0, ppa = 0, total = 0;
            std::size_t timing = 0, power = 0, area = 0, backend_hint = 0;
            const auto& dirty = ev.workspace_flat_->dirty_column();
            const auto& ppa_dirty = ev.workspace_flat_->ppa_dirty_column();
            const auto n = std::max(dirty.size(), ppa_dirty.size());
            for (std::size_t i = 0; i < n; ++i) {
                auto b = i < dirty.size() ? dirty[i] : 0;
                auto pb = i < ppa_dirty.size() ? ppa_dirty[i] : 0;
                if (b == 0 && pb == 0)
                    continue;
                ++total;
                if (b & 0x01)
                    ++gen;
                if (b & 0x02)
                    ++con;
                if (b & 0x04)
                    ++occ;
                if (b & 0x08)
                    ++own;
                if (b & 0x10)
                    ++coe;
                if (b & ::aura::scale::kMask20)
                    ++str;
                if (b & 0x40)
                    ++def;
                // Issue #277 follow-up: ppa-hint aggregate counts nodes
                // that have ANY bit set in the orthogonal ppa_dirty_ column,
                // not the dirty_ mirror (kPpaHintDirty = 0x80). The mirror
                // gets wiped by type-checker cleanup (clear_dirty(id))
                // in infer_flat_partial, which would under-count ppa-hint
                // for already-re-inferred nodes. Counting directly from
                // ppa_dirty_ gives the right value regardless of cleanup
                // state. The timing/power/area/backend-hint fields below
                // already use this pattern.
                if (pb != 0)
                    ++ppa;
                if (pb & 0x01)
                    ++timing;
                if (pb & 0x02)
                    ++power;
                if (pb & 0x04)
                    ++area;
                if (pb & 0x08)
                    ++backend_hint;
            }
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                // Issue #277: 13 fields — need capacity > 13 (power of 2).
                auto* ht = FlatHashTable::create(::aura::scale::kBits16);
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
                    auto kidx = ev.string_heap_.mint(k);
                    EvalValue key_ev = make_string(kidx);
                    bool inserted = false;
                    for (std::size_t at = 0; at < hcap; ++at) {
                        auto idx = ((h >> 1) + at) & (hcap - 1);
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
            };
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"general", make_int(static_cast<std::int64_t>(gen))},
                {"constraint", make_int(static_cast<std::int64_t>(con))},
                {"occurrence", make_int(static_cast<std::int64_t>(occ))},
                {"ownership", make_int(static_cast<std::int64_t>(own))},
                {"coercion", make_int(static_cast<std::int64_t>(coe))},
                {"struct", make_int(static_cast<std::int64_t>(str))},
                {"defuse", make_int(static_cast<std::int64_t>(def))},
                {"ppa-hint", make_int(static_cast<std::int64_t>(ppa))},
                {"timing", make_int(static_cast<std::int64_t>(timing))},
                {"power", make_int(static_cast<std::int64_t>(power))},
                {"area", make_int(static_cast<std::int64_t>(area))},
                {"backend-hint", make_int(static_cast<std::int64_t>(backend_hint))},
                {"total", make_int(static_cast<std::int64_t>(total))},
            };
            return build_hash(kv);
        });
}

void RegSplitParts::register_memory_dirty_summary_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    // Issue #278 follow-up #2: (dirty:summary reason-mask) —
    // return a compact per-reason summary of dirty nodes, where
    // reason-mask is a bitmask of the reason bits the caller
    // cares about (1=general, 2=constraint, 4=occurrence, etc.,
    // matching the bits in dirty:counts). Returns a hash with
    // one key per reason that has at least one matching node.
    //
    // Use case: AI agent asking "what's currently dirty and
    // why?" — gets a compact summary without having to
    // iterate all dirty nodes. Pass 0 to get all reasons
    // (default).
    ObservabilityPrims::register_stats_impl(
        "dirty:summary", [&ev, destroy_defuse_index](std::span<const EvalValue> a) -> EvalValue {
            if (!ev.workspace_flat_)
                return make_void();
            std::uint32_t mask = 0;
            if (a.size() >= 1 && is_int(a[0])) {
                mask = static_cast<std::uint32_t>(as_int(a[0]));
            }
            if (mask == 0)
                mask = 0xFFFF; // default: all reasons
            // Accumulate the unique reason bits present in the
            // workspace, plus a count of nodes per reason. This
            // gives a compact per-reason summary without the full
            // node-id list (which can be 100s of entries).
            std::uint32_t present_bits = 0;
            std::size_t total = 0;
            std::size_t gen = 0, con = 0, occ = 0, own = 0, coe = 0;
            std::size_t str = 0, def = 0, ppa = 0;
            const auto& dirty = ev.workspace_flat_->dirty_column();
            const auto& ppa_dirty = ev.workspace_flat_->ppa_dirty_column();
            const auto n = std::max(dirty.size(), ppa_dirty.size());
            for (std::size_t i = 0; i < n; ++i) {
                auto b = i < dirty.size() ? dirty[i] : 0;
                auto pb = i < ppa_dirty.size() ? ppa_dirty[i] : 0;
                if (b == 0 && pb == 0)
                    continue;
                ++total;
                if (b & 0x01) {
                    present_bits |= 0x01;
                    ++gen;
                }
                if (b & 0x02) {
                    present_bits |= 0x02;
                    ++con;
                }
                if (b & 0x04) {
                    present_bits |= 0x04;
                    ++occ;
                }
                if (b & 0x08) {
                    present_bits |= 0x08;
                    ++own;
                }
                if (b & 0x10) {
                    present_bits |= 0x10;
                    ++coe;
                }
                if (b & ::aura::scale::kMask20) {
                    present_bits |= ::aura::scale::kMask20;
                    ++str;
                }
                if (b & 0x40) {
                    present_bits |= 0x40;
                    ++def;
                }
                if (b & ::aura::scale::kHighBit80) {
                    present_bits |= ::aura::scale::kHighBit80;
                    ++ppa;
                }
            }
            // Build the result hash.
            auto* ht = FlatHashTable::create(8);
            if (!ht)
                return make_void();
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"present-bits", make_int(static_cast<std::int64_t>(present_bits))},
                {"requested-mask", make_int(static_cast<std::int64_t>(mask))},
                {"total", make_int(static_cast<std::int64_t>(total))},
            };
            // Add per-reason counts only for reasons the caller
            // requested (mask) AND which are present.
            if ((mask & 0x01) && (present_bits & 0x01))
                kv.push_back({"general", make_int(static_cast<std::int64_t>(gen))});
            if ((mask & 0x02) && (present_bits & 0x02))
                kv.push_back({"constraint", make_int(static_cast<std::int64_t>(con))});
            if ((mask & 0x04) && (present_bits & 0x04))
                kv.push_back({"occurrence", make_int(static_cast<std::int64_t>(occ))});
            if ((mask & 0x08) && (present_bits & 0x08))
                kv.push_back({"ownership", make_int(static_cast<std::int64_t>(own))});
            if ((mask & 0x10) && (present_bits & 0x10))
                kv.push_back({"coercion", make_int(static_cast<std::int64_t>(coe))});
            if ((mask & ::aura::scale::kMask20) && (present_bits & ::aura::scale::kMask20))
                kv.push_back({"struct", make_int(static_cast<std::int64_t>(str))});
            if ((mask & 0x40) && (present_bits & 0x40))
                kv.push_back({"defuse", make_int(static_cast<std::int64_t>(def))});
            if ((mask & ::aura::scale::kHighBit80) && (present_bits & ::aura::scale::kHighBit80))
                kv.push_back({"ppa-hint", make_int(static_cast<std::int64_t>(ppa))});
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
                    auto idx = ((h >> 1) + at) & (hcap - 1);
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

void RegSplitParts::register_memory_pressure_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {
    // (memory-pressure) — Assess overall memory pressure and suggest actions.
    //
    //   Returns hash:
    //     {
    //       level: "low" | "medium" | "high" | "critical",
    //       used-pct: 87,                  ; overall usage %
    //       total-used: 12.5,              ; MB
    //       total-capacity: 16.0,          ; MB
    //       top-arena: "json.aura",        ; highest-pct arena name (or "" if none)
    //       top-pct: 92,                   ; top arena's pct (or 0)
    //       suggestions: ["gc-module json.aura", "gc-temp"]  ; vector of strings
    //     }
    //
    //   Thresholds (percent of arena capacity used):
    //     low      < 60
    //     medium   60-79
    //     high     80-94
    //     critical >= 95
    //
    //   Suggestions: for each arena with used-pct >= 80, add "gc-module <name>".
    //   If no gc-temp has been called in the last 100 evaluations, also
    //   add "gc-temp".
    //
    //   Tie-breaking for top-arena: highest used-pct, then largest used
    //   bytes, then name (lexicographic) for determinism.
    add("memory-pressure", [&ev, destroy_defuse_index](const auto&) -> EvalValue {
        // Snapshot arena state.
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

        // Determine level from overall used-pct.
        const char* level = "low";
        if (overall >= 95)
            level = "critical";
        else if (overall >= ::aura::scale::kEighty)
            level = "high";
        else if (overall >= 60)
            level = "medium";

        // Find top-arena (highest used-pct, then largest used, then name asc).
        // An empty initial name is smaller than every real name, so a
        // tie at pct=0 used=0 used to select nobody. Take the first arena,
        // then apply the three keys.
        std::string top_name;
        int top_pct = 0;
        double top_used = 0.0;
        bool have_top = false;
        for (auto& s : snaps) {
            const bool better = !have_top || s.pct > top_pct ||
                                (s.pct == top_pct && s.used > top_used) ||
                                (s.pct == top_pct && s.used == top_used && s.name < top_name);
            if (!better)
                continue;
            have_top = true;
            top_name = s.name;
            top_pct = s.pct;
            top_used = s.used;
        }

        // Build suggestions: for each arena with used-pct >= 80, add a
        // "gc-module <name>" hint. If no recent gc-temp call (within the
        // last 100 evaluations), also add "gc-temp".
        std::vector<EvalValue> suggestions;
        for (auto& s : snaps) {
            if (s.pct >= ::aura::scale::kEighty) {
                auto sidx = ev.string_heap_.mint("gc-module " + s.name);
                suggestions.push_back(make_string(sidx));
            }
        }
        if (ev.eval_depth_ctx() - ev.last_gc_temp_eval_depth_ctx() >
            ev.memory_policy_.recent_gc_temp_window) {
            auto sidx = ev.string_heap_.mint("gc-temp");
            suggestions.push_back(make_string(sidx));
        }

        // Build the result hash. Inline Swiss-table construction (same
        // shape as gc-arena-info's build_hash, 8-slot capacity).
        auto* ht = FlatHashTable::create(8);
        if (!ht)
            return make_void();
        auto meta = ht->metadata();
        auto keys = ht->keys();
        auto vals = ht->values();
        auto cap = ht->capacity;
        // Helper: insert a (string-key, EvalValue) pair into the hash.
        // String values are interned in ev.string_heap_ first.
        auto hput = [&](const std::string& k, const EvalValue& v) -> bool {
            std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
            for (char c : k)
                h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
            const auto fp = ::aura::compiler::hash::fingerprint(h);
            auto kidx = ev.string_heap_.mint(k);
            EvalValue key_ev = make_string(kidx);
            for (std::size_t at = 0; at < cap; ++at) {
                auto idx = ((h >> 1) + at) & (cap - 1);
                if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                    meta[idx] = fp;
                    keys[idx] = key_ev.val;
                    vals[idx] = v.val;
                    ht->size++;
                    return true;
                }
            }
            return false;
        };

        // String values: intern the level and top_name, then build String EvalValues.
        auto level_idx = ev.string_heap_.mint(level);
        auto top_name_idx = ev.string_heap_.mint(top_name);

        // Suggestions vector
        auto sugg_vidx = ev.vector_heap_.size();
        ev.vector_heap_.emplace_back(suggestions.begin(), suggestions.end());

        bool ok = true;
        ok = ok && hput("level", make_string(level_idx));
        ok = ok && hput("used-pct", make_int(overall));
        ok = ok && hput("total-used", make_float(total_used));
        ok = ok && hput("total-capacity", make_float(total_cap));
        ok = ok && hput("top-arena", make_string(top_name_idx));
        ok = ok && hput("top-pct", make_int(top_pct));
        ok = ok && hput("suggestions", make_vector(sugg_vidx));
        if (!ok) {
            FlatHashTable::destroy(ht);
            return make_void();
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

void RegSplitParts::register_memory_arena_threshold_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #623: production-harden arena auto-compact threshold.
    //
    // (arena:auto-compact-threshold) — read the current
    // fragmentation-ratio threshold below which auto-compact
    // does NOT trigger. Default 0.50 in the C++ side
    // (ArenaGroup::compact_threshold_); settable via the
    // primitive below. Returns -1 if no arena group is loaded,
    // else the threshold * 100 (integer percentage 0..95).
    //
    // (mutate :set-auto-compact-threshold ratio) — write the
    // threshold. ratio is a percentage 0..95; out-of-range args
    // are clamped to the valid range by the C++ side
    // (std::clamp). Returns the previous value (also 0..95).
    // Bumps arena_auto_compact_threshold_set_total on every
    // call. The Agent's memory-pressure watchdog can tune this
    // at runtime to make auto-compact more aggressive under
    // sustained churn, more lax when fragmentation is stable.
    //
    // P0 ships these 2 primitives + 1 counter. The bigger
    // #623 work (auto-trigger wiring on allocate, basic live
    // defrag for small tiers, SoA dirty wiring) was already
    // done by #604 (fiber/GC coord) + #685 (alloc-path
    // policy counters) + #300 (defrag foundation). The
    // threshold-tunables are the production-harden layer on
    // top of the existing observability surface.
    sink_arena_prim("arena:auto-compact-threshold", [&ev](const auto&) -> EvalValue {
        if (!ev.arena_group_)
            return make_int(-1);
        const double cur = ev.arena_group_->compact_threshold();
        return make_int(static_cast<std::int64_t>(cur * 100.0));
    });
    ev.primitives().add_hidden(
        "mw:set-auto-compact-threshold", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (!ev.arena_group_)
                return make_int(-1);
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->arena_auto_compact_threshold_set_total.fetch_add(1, std::memory_order_relaxed);
            const double prev = ev.arena_group_->compact_threshold();
            // Default to no-op return of previous value (reads-only mode).
            if (a.empty() || !is_int(a[0]))
                return make_int(static_cast<std::int64_t>(prev * 100.0));
            const std::int64_t requested = as_int(a[0]);
            // Clamp 0..95 internally, same as the C++ std::clamp in
            // set_compact_threshold. Negative → 0, > 95 → 95.
            std::int64_t clamped = requested;
            if (clamped < 0)
                clamped = 0;
            else if (clamped > 95)
                clamped = 95;
            ev.arena_group_->set_compact_threshold(static_cast<double>(clamped) / 100.0);
            return make_int(static_cast<std::int64_t>(prev * 100.0));
        });
}

void RegSplitParts::register_memory_closure_free_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #1361 / #1665: free closure by id.
    // - int id → JIT runtime table (aura_free_closure + g_closure_freed)
    // - Closure value → tree-walker Evaluator::closures_ erase (#1665
    //   durable free so scan_live_closures never iterates dead slots)
    ev.primitives().add_hidden("mw:closure-free", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return make_bool(false);
        if (is_int(a[0])) {
            // Issue #4036 / #5097: (mutate :closure-free n) reaches this prim
            // through the verb dispatcher, which calls the body directly and
            // so no longer runs the dispatch choke that used to deny
            // closure:free! and leave its deny row. Keep the Mutate choke on
            // the int path, under the JIT audit name the isolation consult
            // and the #4036 ring assertion both use.
            if (!ev.require_effect(aura::compiler::security::kEffectMutate, "closure:free", 0,
                                   ev.capability_tenant_id()))
                return make_bool(false);
            // Issue #4036: isolation-checked free with the calling
            // Evaluator's principal + face — the same capability_tenant_id_
            // require_effect just allowed the Mutate effect with. Deny →
            // bool false, slot untouched (zero free).
            const int rc = aura_free_closure_checked(as_int(a[0]), ev.capability_tenant_id(),
                                                     static_cast<int>(ev.effect_sandbox_mode()));
            return make_bool(rc == 0);
        }
        // Issue #1665: erase TW map entry (was no-op; left dead slots in scan).
        // Issue #4428: a closure value skipped the owner compare the int path
        // already does through aura_free_closure_checked. Prod face refuses a
        // foreign mint and leaves the map entry in place. Soft/Off does not
        // read the stamp. Dispatch remains the only Mutate choke.
        if (is_closure(a[0])) {
            const auto cid = static_cast<ClosureId>(as_closure_id(a[0]));
            if (!ev.tw_closure_tenant_allows(cid, aura::compiler::security::kEffectMutate,
                                             "mw:closure-free"))
                return make_bool(false);
            (void)ev.erase_active_closure(cid);
            return make_bool(true);
        }
        return make_bool(false);
    });

    // Issue #1361 probes: (closure:free-stats) → hash of free/reuse/live/slots
    ObservabilityPrims::register_stats_impl("closure:free-stats", [&ev](const auto&) -> EvalValue {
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
        put("free-total", static_cast<std::int64_t>(aura_closure_free_total()));
        put("reuse-total", static_cast<std::int64_t>(aura_closure_reuse_total()));
        put("live", static_cast<std::int64_t>(aura_closure_live_count()));
        put("slots", static_cast<std::int64_t>(aura_closure_slot_count()));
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

void register_memory_primitives(PrimRegistrar add, Evaluator& ev,
                                std::function<void()> destroy_defuse_index) {
    RegSplitParts::register_memory_coverage_gc_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_heap_reset_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_gc_lifecycle_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_type_registry_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_arena_compact_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_densify_mutation_primitives(add, ev);
    RegSplitParts::register_memory_dispatch_stats_primitives(add, ev);
    RegSplitParts::register_memory_arena_policy_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_defrag_stats_primitives(add, ev, destroy_defuse_index);
    register_alloc_stats(ev);
    RegSplitParts::register_memory_string_pool_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_dirty_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_dirty_summary_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_pressure_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_memory_arena_threshold_primitives(add, ev);
    RegSplitParts::register_memory_closure_free_primitives(add, ev);

    // Issue #5714: (with-request-arena thunk) — run a 0-arg thunk inside a
    // request-level bump arena; promote escaping values & return value on
    // write barriers / exit, and bulk-release all remaining dead allocations
    // without triggering global STW mark/sweep.
    add("with-request-arena", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_closure(a[0])) {
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "with-request-arena: expected a 0-argument thunk closure",
                                        ev.primitive_error_counter_ptr());
        }
        const auto cid = types::as_closure_id(a[0]);
        std::uint64_t site_key = 0;
        {
            auto& sh = ev.closures_shards_[Evaluator::closures_shard_index(cid)];
            std::shared_lock<std::shared_mutex> lk(sh.mu);
            if (auto it = sh.map.find(cid); it != sh.map.end()) {
                site_key = aura::escape::hash_site_key(
                    "with-request-arena", static_cast<std::uint32_t>(it->second.body_id));
            }
        }
        if (site_key != 0 && aura::escape::global_state().should_bypass_arena(site_key)) {
            // Issue #5735 R9: site feedback identified this thunk as always-escaping /
            // long-lived; allocate directly in the shared heap without entering arena.
            aura::escape::global_state().record_site_alloc(
                site_key, "with-request-arena", aura::escape::EscapeTier::Escape, 0, true);
            if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
                aura::req_arena::current_frame() != nullptr) {
                ev.arena_promote_value(a[0], "arena-bypass");
            }
            aura::req_arena::GlobalAllocGuard bypass_guard;
            auto res = ev.apply_closure(cid, {});
            return res ? *res : types::make_void();
        }
        aura::escape::ScopedAllocSite site_scope(site_key, "with-request-arena");
        auto* frame = ev.enter_request_arena();
        tl_arena_push(&g_tl_arena);
        auto res = ev.apply_closure(cid, {});
        EvalValue out = res ? *res : types::make_void();
        out = ev.exit_request_arena(frame, out);
        tl_arena_pop(&g_tl_arena);
        return out;
    });
}


} // namespace aura::compiler::primitives_detail

void aura::compiler::Evaluator::alloc_trace_dump() noexcept {
    try {
        const char* env = std::getenv("AURA_ALLOC_TRACE");
        if (env == nullptr || env[0] == '\0' || env[0] == '0')
            return;
        const std::string json = primitives_detail::alloc_stats_json_for_trace(*this);
        std::fwrite(json.data(), 1, json.size(), stderr);
        std::fputc('\n', stderr);
    } catch (...) {
        // [SILENCE-PRIM-#5636] ~CompilerService calls this. A stats failure
        // must not escape the destructor.
    }
}
