// evaluator_fiber_mutation.cpp — P1-l: per-fiber mutation stack + boundary hooks
// aura.compiler.evaluator module partition.
//
// Hot-Update MVP scope (Issue #1943): MutationBoundaryGuard enforces
// depth==0 for the **outermost** guard during function-body replacement
// (in-scope). Nested-guard concurrent re-lower paths are **deferred** —
// see docs/hot-update.md and #1931 / #1950 / #1953 for the systemic
// MutationBoundaryGuard enforcement work that remains open.
module;
#include "core/scale_constants.hh"
#include "compiler/lock_order_audit.h"
#include "messaging_bridge.h"
#include <array>
#include "core/atomic_fence_port.h"
#include "serve/fiber.h"
#include "serve/metrics.h"
#include "observability_metrics.h"
#include "orch/agent_spawn.h" // #2010: g_orch_module_stats for mailbox BP mirror
#include "core/gc_hooks.h"
#include "core/fiber_context.hh"  // Issue #6197: fiber-local yield hook stack
#include "core/resource_quota.hh" // Issue #3668: quota TLS rebind on resume
#include "core/provenance_tracker.hh"
#include "core/sandbox.hh"                   // #2056: is_strict for cross-tenant ensure
#include "compiler/hot_update_registry.hh"   // Issue #2162: aura_hot_update_has_deferred_reemit
#include "compiler/aot_hot_update_health.hh" // Issue #2543: orch hot-update health throttle tick
#include "compiler/ownership_escape_lowering_gate.h" // Issue #2507: clear escape gate on steal
#include "compiler/ownership_rebind.h" // Issue #2695: unified OwnershipEnv rebind API post-steal
#include "compiler/mutation_boundary_shared_exit.h" // Issue #2600: shared exit helper (soft + full Guard)
#include "compiler/mutation_hold_budget.h" // Issue #2720/#2726: holder degrade counters + reject_enabled
#include "compiler/typed_mutation_audit.h" // Issue #2710: production_defaults_active on steal Ok clear
#include "orch/security_schedule_gate.h"      // Issue #3251: body try_acquire schedule-gate class
#include "core/layout_stamp.hh"               // Issue #2519: full 8-field LayoutStamp equality
#include "core/lifetime_consistency_proof.hh" // Issue #2888: unified proof header
#include "core/densify_consistency_report.h" // Issue #3308: g_moving_post_moving_stale_total on steal-complete re-consult
#include "core/flatast_restamp.hh"     // Issue #3019: unified restamp counters
#include "core/security_event_wal.hh"  // Issue #2839: IsolationDeny SE on fiber principal mismatch
#include "serve/multi_fiber_mailbox.h" // Issue #3111: revalidate_held_ref_after_steal
#include "core/workspace_epoch.hh"     // Issue #2839: Mutation epoch mid for SE
#include "core/capability_model.hh"    // Issue #3048: session grant steal/abort revoke
#include <algorithm>                   // Issue #2189: remove_if for pin table invalidate
#include "core/cpp26_contract_stats.h"
#include <chrono>
#include <cstdio>            // Issue #2956: hard-abort fprintf
#include <cstdlib>           // Issue #2956: hard-abort std::abort
#include <memory>            // Issue #1880: unique_ptr for soft-path sentinel
#include <optional>          // Issue #2555: optional TransactionGuard for orch agent body
#include "hash_meta.h"       // FNV constants (#901)
#include "core/ownership.hh" // #4936 immortal<T>
#include "core/runtime_config.hh"
#include "core/allocator_reclaim.hh" // Issue #6242: prod preset FailOnStale
module aura.compiler.evaluator;
import std;
import aura.core.lifetime_pin;     // Issue #2888: unified proof pin axis
import aura.core.arena;            // Issue #3479 / #4286: bind_temporary_moving_live_ptr_any_arena
import aura.compiler.value;        // Issue #3479: is_closure / is_cell on EnvFrame bindings
import aura.compiler.type_checker; // Issue #2910: rehydrate + CS goal freeze on steal stamp
extern "C" {
bool aura_aot_probe_checkpoint_version(std::uint64_t defuse_version, std::uint64_t bridge_epoch,
                                       std::uint64_t table_epoch);
std::uint64_t aura_aot_func_table_epoch(void);
void aura_aot_record_deopt_on_steal();
// Issue #1631: force JIT/active-closure walk on post-steal bridge_epoch drift.
std::size_t aura_jit_walk_active_closures(std::uint64_t current_bridge_epoch);
// Issue #2726: per-Fiber pending hold-budget cancel setter (cross-fiber
// path of force-degrade). Defined in src/serve/fiber.cpp (strong def
// always linked when fibers are used). Returns 1 when the holder was
// found and the pending flag was set, 0 when the holder is gone
// (registry miss → no-op). Soft / sandbox=off / production-not-active
// gating is the caller's responsibility (mutation_hold_budget_
// reject_enabled() inside aura_evaluator_force_degrade_outermost_holder
// below — same gate as #2701/#2720/#2724 reject_enabled).
extern int aura_fiber_request_hold_budget_cancel(std::uint64_t fiber_id) noexcept;
// Issue #3223: victim-worker inbody poll nudge (strong in fiber.cpp).
extern int aura_fiber_request_urgent_inbody_poll(std::uint64_t fiber_id) noexcept;
// Issue #2726: read-only diagnostic peek for tests + observability.
// Returns 1 if the flag is currently set on the holder, 0 otherwise.
extern int aura_fiber_peek_hold_budget_cancel(std::uint64_t fiber_id) noexcept;
// Issue #3048: holder session-mid lookup for cross-fiber force-degrade.
extern std::uint64_t aura_fiber_session_mid(std::uint64_t fiber_id) noexcept;
extern void aura_fiber_clear_session_mid(std::uint64_t fiber_id) noexcept;
// Issue #3260: file-level C-API mirrors of #1908 per-eval counters.
extern void aura_bump_macro_provenance_repin_on_steal_total(std::uint64_t n);
extern void aura_bump_hygiene_violation_prevented_on_boundary_total(std::uint64_t n);
// Issue #4721 / #4853: this-fiber REAL (non-soft) mutation boundary probe.
extern int aura_evaluator_mutation_boundary_this_fiber_real() noexcept;
}
namespace aura::compiler {
// Issue #2519: reconstruct LayoutStamp from fiber resume fence fields.
// Uses full 8-field operator== for freshness (not legacy core-6).
[[nodiscard]] inline aura::core::LayoutStamp
layout_stamp_from_fiber_resume(const aura::serve::Fiber& f) noexcept {
    return aura::core::LayoutStamp(f.resume_arena_id(), f.resume_arena_gen(),
                                   static_cast<std::uint16_t>(f.resume_flat_gen() & 0xFFFFu),
                                   f.resume_mutation_epoch(), f.resume_env_gen(), f.resume_defuse(),
                                   f.resume_shape_version(), f.resume_ir_soa_generation());
}
namespace fiber_stack_pool_detail {
    using MutationVec = Evaluator::MutationCheckpoint;
    using YieldVec = Evaluator::YieldBoundaryCheckpoint;
    inline auto& pool_stats() {
        return aura::serve::metrics::per_fiber_stack_pool_stats();
    }
    // Issue #652 / #707: bounded scheduler-local vector pool for per-fiber stacks.
    template <typename T> class BoundedVectorPool {
    public:
        static constexpr std::size_t kInitialCapacity = 12;
        static constexpr std::size_t kGrowthThreshold = 32;
        static constexpr std::size_t kMaxStackDepth = 64;
        static constexpr std::size_t kMaxPooled = 128;
        T* acquire() {
            pool_stats().live_stacks.fetch_add(1, std::memory_order_relaxed);
            {
                std::scoped_lock lock(mutex_);
                if (!pool_.empty()) {
                    // The caller owns the stack until release().
                    T* v = pool_.back().release();
                    pool_.pop_back();
                    pool_stats().pool_hits.fetch_add(1, std::memory_order_relaxed);
                    pool_stats().churn_reductions.fetch_add(1, std::memory_order_relaxed);
                    v->clear();
                    maybe_shrink(*v);
                    return v;
                }
            }
            pool_stats().lazy_allocs.fetch_add(1, std::memory_order_relaxed);
            auto fresh = std::make_unique<T>();
            fresh->reserve(kInitialCapacity);
            return fresh.release();
        }
        void release(T* v) {
            if (!v)
                return;
            std::unique_ptr<T> owned{v};
            pool_stats().live_stacks.fetch_sub(1, std::memory_order_relaxed);
            owned->clear();
            maybe_shrink(*owned);
            std::scoped_lock lock(mutex_);
            if (pool_.size() < kMaxPooled)
                pool_.push_back(std::move(owned));
        }
        void track_depth(std::size_t depth) {
            if (depth > kMaxStackDepth)
                pool_stats().growth_warnings.fetch_add(1, std::memory_order_relaxed);
            auto& max_d = pool_stats().max_depth;
            std::uint64_t cur = max_d.load(std::memory_order_relaxed);
            const std::uint64_t capped = std::min(depth, kMaxStackDepth);
            while (capped > cur &&
                   !max_d.compare_exchange_weak(cur, capped, std::memory_order_relaxed,
                                                std::memory_order_relaxed)) {
            }
        }

    private:
        void maybe_shrink(T& v) {
            if (v.capacity() > kGrowthThreshold) {
                v.shrink_to_fit();
                pool_stats().growth_warnings.fetch_add(1, std::memory_order_relaxed);
            }
        }
        std::mutex mutex_;
        std::vector<std::unique_ptr<T>> pool_;
    };
    BoundedVectorPool<std::vector<MutationVec>> g_mutation_pool;
    BoundedVectorPool<std::vector<YieldVec>> g_yield_pool;
    using MutationStackVec = std::vector<MutationVec>;
    using YieldStackVec = std::vector<YieldVec>;
    MutationStackVec* acquire_mutation_stack() {
        return g_mutation_pool.acquire();
    }
    YieldStackVec* acquire_yield_stack() {
        return g_yield_pool.acquire();
    }
    void release_mutation_stack(void* p) {
        g_mutation_pool.release(static_cast<MutationStackVec*>(p));
    }
    void release_yield_stack(void* p) {
        g_yield_pool.release(static_cast<YieldStackVec*>(p));
    }
    MutationStackVec& mutation_stack_from_ptr(void* p) {
        return *static_cast<MutationStackVec*>(p);
    }
    YieldStackVec& yield_stack_from_ptr(void* p) {
        return *static_cast<YieldStackVec*>(p);
    }
    // Issue #1992: CAS-init pattern for concurrent
    // ensure_mutation_stack_ptr. Plain read-then-write
    // (the previous behavior) was a data race: under
    // work-stealing handoff two workers could both see
    // `p == nullptr`, both allocate, both write — last-
    // writer wins, one pointer leaks, and the fiber
    // could resume on a stack another fiber still
    // references (use-after-free across fibers). The
    // compare_exchange_weak pairs allocate-then-publish:
    // if the CAS fails we release our allocation back
    // to the pool and use the winner's pointer.
    MutationStackVec* ensure_mutation_stack_ptr(aura::serve::Fiber* fiber) {
        void* p = fiber->mutation_stack_ptr();
        if (p == nullptr) {
            MutationStackVec* fresh = acquire_mutation_stack();
            void* expected = nullptr;
            if (fiber->compare_exchange_mutation_stack_ptr(expected, fresh)) {
                p = fresh;
            } else {
                // Lost the race — another thread won the
                // CAS. Release our allocation back to the
                // pool (no leak) and use the winner's ptr.
                release_mutation_stack(fresh);
                p = fiber->mutation_stack_ptr();
            }
        }
        return static_cast<MutationStackVec*>(p);
    }
    YieldStackVec* ensure_yield_stack_ptr(aura::serve::Fiber* fiber) {
        void* p = fiber->yield_checkpoint_ptr();
        if (p == nullptr) {
            YieldStackVec* fresh = acquire_yield_stack();
            void* expected = nullptr;
            if (fiber->compare_exchange_yield_checkpoint_ptr(expected, fresh)) {
                p = fresh;
            } else {
                release_yield_stack(fresh);
                p = fiber->yield_checkpoint_ptr();
            }
        }
        return static_cast<YieldStackVec*>(p);
    }
    // Issue #1404 (Option 1): restamp_yield_checkpoint_top used to
    // "detect-and-overwrite" — bump size_mismatches_caught, then
    // silently rewrite `top.*` to the new state. The continuation
    // then ran with the new state regardless of the drift. Each of
    // the 4 fields indicates a real anomaly:
    //   - mutation_stack_depth / boundary_depth drift → stack inconsistent
    //   - defuse_version drift → mutation epoch advanced during hold
    //   - thread_id drift → fiber migrated threads (worker pool steal)
    //
    // Now: on mismatch, bump the counter (for diagnostics) and RETURN
    // `true` without restamping. The caller is expected to surface an
    // merr via the trampoline (fiber-local error channel) so the
    // fiber aborts / deadlocks gracefully instead of running on a
    // silent state overwrite. On no mismatch, restamp as before and
    // return false.
    //
    // Returns: true if a mismatch was detected (caller should fail-loud);
    //          false if the checkpoint was successfully restamped.
    bool restamp_yield_checkpoint_top(Evaluator* ev, aura::serve::Fiber* fiber) {
        if (!ev || !fiber)
            return false;
        void* yp = fiber->yield_checkpoint_ptr();
        if (yp == nullptr)
            return false;
        auto& ystack = yield_stack_from_ptr(yp);
        if (ystack.empty())
            return false;
        void* mp = fiber->mutation_stack_ptr();
        const std::size_t mdepth = mp ? mutation_stack_from_ptr(mp).size() : 0;
        const std::size_t bdepth = Evaluator::mutation_boundary_depth();
        const std::uint64_t ver = ev->defuse_version_snapshot();
        auto& top = ystack.back();
        const bool mismatch = top.mutation_stack_depth != mdepth || top.boundary_depth != bdepth ||
                              top.defuse_version != ver ||
                              top.thread_id != std::this_thread::get_id();
        if (mismatch) {
            // Fail-loud: counter bumps for diagnostics, but the recorded
            // checkpoint top is preserved (NOT overwritten) so the caller
            // can surface an merr pointing at the drift.
            pool_stats().size_mismatches_caught.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        top.mutation_stack_depth = mdepth;
        top.boundary_depth = bdepth;
        top.defuse_version = ver;
        top.thread_id = std::this_thread::get_id();
        pool_stats().restamps.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
} // namespace fiber_stack_pool_detail
// Issue #177: per-fiber MutationCheckpoint stack. The
// declaration is in Evaluator (evaluator.ixx); the
// definition is here so the thread_local variable is in
// exactly one TU. Each fiber has its own stack (thread_local
// + the fibers are cooperative-scheduled on threads, so
// they share the thread's thread_local; the stack is
// per-fiber via the yield/enter mechanism — the fiber's
// Issue #213 Cycle 3: per-fiber state. The mutation
// stack now lives on the Fiber itself (fiber.h's
// `mutation_stack_` field), so a fiber that migrates
// between threads brings its stack with it. The
// `g_main_thread_stack` is a thread_local fallback for
// main-thread eval (no fiber active). The accessor
// `active_mutation_stack()` in evaluator.ixx routes
// between the two.
thread_local std::vector<aura::compiler::Evaluator::MutationCheckpoint>
    aura::compiler::Evaluator::g_main_thread_stack;
thread_local std::vector<aura::compiler::Evaluator::YieldBoundaryCheckpoint>
    aura::compiler::Evaluator::g_main_thread_yield_checkpoints;
thread_local void* aura::compiler::Evaluator::g_current_fiber_void;
// Issue #4714 Row 2: the test pin for the production mint door (one entity).
thread_local std::uint64_t aura::compiler::Evaluator::tls_fiber_mint_override_ = 0;
// Issue #4854: per-fiber string slab release at body exit. A scheduler
// body that minted a string claimed a slab batch (512+ shared slots the
// reclaim skips while claimed) keyed by its fiber id; only fiber:spawn's
// completion ever closed one, so each orch agent / scope / serve body
// leaked its batch and its table entry. The current Fiber runs this hook
// on its own stack right after the body returns.
namespace {
    std::mutex& fiber_slab_owner_mu() noexcept {
        static ::aura::core::immortal<std::mutex>
            m; // never destroyed: fibers may exit during static teardown
        return *m;
    }
    std::unordered_set<const void*>& fiber_slab_owner_live() noexcept {
        static ::aura::core::immortal<std::unordered_set<const void*>> s;
        return *s;
    }
    void fiber_slab_body_exit_hook(void* ctx, std::uint64_t fiber_id) noexcept {
        // Held across the drop so ~Evaluator cannot run concurrently with it.
        // Lock order: owner mutex -> slab table -> string heap; the owner mutex
        // is otherwise only taken by the ctor/dtor (outside both).
        std::scoped_lock<std::mutex> g(fiber_slab_owner_mu());
        if (fiber_slab_owner_live().count(ctx) == 0)
            return;
        try {
            static_cast<aura::compiler::Evaluator*>(ctx)->drop_fiber_slab(fiber_id);
        } catch (...) {
            // [SILENCE-PRIM-#4854] Allocation failure in the tail release: the slots stay claimed
            // (the pre-#4854 behaviour), never an escape from the trampoline.
        }
    }
} // namespace
void aura::compiler::Evaluator::arm_fiber_slab_body_exit(std::uint64_t fiber_id) noexcept {
    auto* f = aura::serve::g_current_fiber;
    if (f == nullptr || f->id() != fiber_id)
        return;
    f->add_body_exit_hook(&fiber_slab_body_exit_hook, static_cast<void*>(this));
}
void aura::compiler::Evaluator::fiber_slab_owner_register() noexcept {
    try {
        std::scoped_lock<std::mutex> g(fiber_slab_owner_mu());
        fiber_slab_owner_live().insert(static_cast<const void*>(this));
    } catch (...) {
        // [SILENCE-PRIM-#4854] OOM: unregistered owners are never touched by
        // the body-exit hook, so the slab stays claimed (pre-#4854 shape).
    }
}
void aura::compiler::Evaluator::fiber_slab_owner_unregister() noexcept {
    std::scoped_lock<std::mutex> g(fiber_slab_owner_mu());
    fiber_slab_owner_live().erase(static_cast<const void*>(this));
}
// Issue #6228: per-fiber string nursery release at body exit. Same shape as
// #4854 slab release — mint created a FiberStringArena keyed by fiber id,
// channel send publish_and_drop's when values escape, and body exit must
// drop the residual so closed-loop RSS does not retain peak nursery.
namespace {
    std::mutex& fiber_string_owner_mu() noexcept {
        static ::aura::core::immortal<std::mutex> m;
        return *m;
    }
    std::unordered_set<const void*>& fiber_string_owner_live() noexcept {
        static ::aura::core::immortal<std::unordered_set<const void*>> s;
        return *s;
    }
    void fiber_string_body_exit_hook(void* ctx, std::uint64_t fiber_id) noexcept {
        std::scoped_lock<std::mutex> g(fiber_string_owner_mu());
        if (fiber_string_owner_live().count(ctx) == 0)
            return;
        try {
            static_cast<aura::compiler::Evaluator*>(ctx)->drop_fiber_string_arena(fiber_id);
        } catch (...) {
            // [SILENCE-PRIM-#6228] Allocation failure in the tail release: the
            // arena stays until ~Evaluator, never an escape from the trampoline.
        }
    }
} // namespace
void aura::compiler::Evaluator::arm_fiber_string_body_exit(std::uint64_t fiber_id) noexcept {
    auto* f = aura::serve::g_current_fiber;
    if (f == nullptr || f->id() != fiber_id)
        return;
    f->add_body_exit_hook(&fiber_string_body_exit_hook, static_cast<void*>(this));
}
void aura::compiler::Evaluator::fiber_string_owner_register() noexcept {
    try {
        std::scoped_lock<std::mutex> g(fiber_string_owner_mu());
        fiber_string_owner_live().insert(static_cast<const void*>(this));
    } catch (...) {
        // [SILENCE-PRIM-#6228] OOM: unregistered owners are never touched.
    }
}
void aura::compiler::Evaluator::fiber_string_owner_unregister() noexcept {
    std::scoped_lock<std::mutex> g(fiber_string_owner_mu());
    fiber_string_owner_live().erase(static_cast<const void*>(this));
}
// Issue #1403: thread-local stack of Evaluator* hooks (replaces the
// previous thread_local Evaluator* pointer). When fiber:spawn
// reuses a worker thread for multiple fibers, each fiber's RAII
// Issue #6197: the yield-hook stack lives in fiber_ctx::Context so a
// fiber stolen onto another worker carries its bindings (and unbind
// removes only from its own context). Plain threads use the cached
// thread fallback Context. No heap allocation on the bind path.
inline aura::core::fiber_ctx::SmallStack<void, 4>& yield_hook_stack() noexcept {
    return aura::core::fiber_ctx::active().yield_hook_stack;
}
// Issue #456: per-thread pointer to the active Evaluator
// for observability primitives. Set by CompilerService
// ctor and used by (query :mutation-impact) /
// (query:epoch-stats) / (query :dirty-subtree) so they
// can find the Evaluator even when no
// MutationBoundaryGuard is currently active. Without
// this, primitives that read counters bumped in
// guard dtors would see nullptr (yield_hook_evaluator
// is only bound inside a guard).
thread_local aura::compiler::Evaluator* g_query_evaluator = nullptr;
// Issue #485: process-wide Evaluator for scheduler/fiber hooks
// that run on worker threads (g_query_evaluator is thread_local).
std::atomic<aura::compiler::Evaluator*> g_scheduler_stats_evaluator{nullptr};
namespace {
    aura::compiler::Evaluator* evaluator_for_scheduler_hooks() noexcept {
        if (auto* ev = aura::compiler::Evaluator::yield_hook_evaluator())
            return ev;
        if (auto* ev = aura::compiler::Evaluator::get_query_evaluator())
            return ev;
        return g_scheduler_stats_evaluator.load(std::memory_order_acquire);
    }
} // namespace
// Implementation of active_mutation_stack() — the
// header has the declaration only (to avoid pulling
// fiber.h into evaluator.ixx). Here we have full access
// to the Fiber class definition.
// Issue #5477: stable execution-context token for the workspace content
// epoch. A fiber keeps its id across worker migration, so a body that
// yields/resumes still recognises its own mutation. Off-fiber the thread
// token is enough (two CLI threads never share a body frame).
std::uint64_t aura::compiler::Evaluator::workspace_eval_token() noexcept {
    if (g_current_fiber_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(g_current_fiber_void);
        return 0x100000000ull | (static_cast<std::uint64_t>(fiber->id()) & 0xffffffffull);
    }
    static thread_local const std::uint64_t token = [] {
        const auto h = std::hash<std::thread::id>{}(std::this_thread::get_id());
        return (h << 1) | 1ull;
    }();
    return token;
}
std::vector<aura::compiler::Evaluator::MutationCheckpoint>&
aura::compiler::Evaluator::active_mutation_stack() {
    if (g_current_fiber_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(g_current_fiber_void);
        auto* stack = fiber_stack_pool_detail::ensure_mutation_stack_ptr(fiber);
        fiber_stack_pool_detail::g_mutation_pool.track_depth(stack->size());
        return *stack;
    }
    return g_main_thread_stack;
}
std::vector<aura::compiler::Evaluator::YieldBoundaryCheckpoint>&
aura::compiler::Evaluator::active_yield_checkpoint_stack() {
    if (g_current_fiber_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(g_current_fiber_void);
        auto* stack = fiber_stack_pool_detail::ensure_yield_stack_ptr(fiber);
        fiber_stack_pool_detail::g_yield_pool.track_depth(stack->size());
        return *stack;
    }
    return g_main_thread_yield_checkpoints;
}
std::vector<aura::compiler::Evaluator::YieldBoundaryCheckpoint>&
aura::compiler::Evaluator::active_yield_checkpoint_stack_static() {
    if (g_current_fiber_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(g_current_fiber_void);
        auto* stack = fiber_stack_pool_detail::ensure_yield_stack_ptr(fiber);
        fiber_stack_pool_detail::g_yield_pool.track_depth(stack->size());
        return *stack;
    }
    return g_main_thread_yield_checkpoints;
}
// Issue #3384: single SSOT — fiber stack size when on-fiber, TLS slot (main-thread
// fallback) otherwise. After steal, thief TLS slot != victim TLS slot — on-fiber
// reads must consult the per-fiber stack (migrates with the fiber) instead of TLS.
// Reads (any_active_mutation_boundary, aura_evaluator_mutation_boundary_depth,
// restamp_yield_checkpoint_top) and writes (Guard ctor/dtor,
// force_release_hold_after_cancel_) all route through this helper so the three
// observer faces (TLS slot / fiber stack / MutationSafetySnapshot.depth) stay
// coherent across steal.
namespace boundary_ssot_detail {
    inline int boundary_depth_ssot(Evaluator* ev) noexcept {
        if (aura::compiler::Evaluator::g_current_fiber_void != nullptr)
            return static_cast<int>(
                aura::compiler::Evaluator::active_mutation_stack_static().size());
        // Issue #3552: pass current Fiber id (0 for off-fiber main-thread fallback).
        const std::uint64_t fid =
            (aura::serve::g_current_fiber != nullptr) ? aura::serve::g_current_fiber->id() : 0;
        int* slot = aura::compiler::Evaluator::mutation_boundary_depth_slot(ev, fid);
        return slot ? *slot : 0;
    }
} // namespace boundary_ssot_detail
bool aura::compiler::Evaluator::any_active_mutation_boundary() const noexcept {
    // Issue #3384: route through SSOT (fiber stack on fiber, TLS slot off fiber).
    // After steal, thief TLS slot != victim TLS slot — TLS-only read would disagree
    // with active_mutation_stack().size() and the published MutationSafetySnapshot.depth.
    if (boundary_ssot_detail::boundary_depth_ssot(const_cast<Evaluator*>(this)) > 0)
        return true;
    // Issue #5991: exit_mutation_boundary pops the mutation checkpoint before
    // reemit/final exit while the outermost Guard still physically owns
    // workspace_mtx_. A nested auto heap guard in that window must still see
    // the active boundary (otherwise it re-locks the non-recursive workspace
    // mutex and self-deadlocks). The lock-order rank stays set until the
    // physical unlock, unlike the popped stack.
    return aura::compiler::lock_order::is_held(aura::compiler::lock_order::Level::Workspace);
}
// Issue #417 / #1766: noexcept probe — Guard dtor calls this after
// depth-slot decrement; throwing would terminate, not skip cleanup.
// Issue #3384: on-fiber, fiber stack is its own SSOT (TLS write skipped
// in Guard ctor) — no drift possible. Off-fiber, the invariant is
// between g_main_thread_stack and TLS slot — both maintained in sync by
// Guard ctor/dtor (off-fiber only). Mismatch bumps the counter; under
// production multi-worker latched also mark-failed + republish mirror
// (best-effort when on the holding fiber).
void aura::compiler::Evaluator::ensure_mutation_invariants() noexcept {
    auto& stack = active_mutation_stack();
    if (g_current_fiber_void != nullptr)
        return;
    // Issue #3552: pass current Fiber id (0 for off-fiber main-thread fallback).
    const std::uint64_t fid =
        (aura::serve::g_current_fiber != nullptr) ? aura::serve::g_current_fiber->id() : 0;
    int* depth = mutation_boundary_depth_slot(this, fid);
    if (!depth)
        return;
    const bool stack_empty = stack.empty();
    const bool depth_zero = (*depth == 0);
    if (stack_empty != depth_zero) {
        total_invariant_violations_.fetch_add(1, std::memory_order_relaxed);
        // Issue #3384 AC3: production multi-worker latched mismatch →
        // mark-failed + republish MutationSafetySnapshot mirror. Soft /
        // single-worker / unlatched stays metric-only.
        if (aura::serve::aura_runtime_multi_worker_production_latched() != 0) {
            aura_evaluator_mark_outermost_mutation_failed();
            if (auto* fib = aura::serve::g_current_fiber) {
                fib->publish_mutation_safety_mirrors(stack.size(), /*held=*/!stack_empty,
                                                     defuse_version_snapshot());
            }
        }
    }
}
void aura::compiler::Evaluator::ensure_hygiene_violation_detection() const noexcept {
    // Issue #422: attempts are recorded at hygiene_protected_error
    // and replace-subtree block sites; this hook is a no-op probe
    // for tests and Guard-exit wiring verification.
    // Issue #1646 AC1: paired legacy on-demand + per-CompilerMetrics bump
    // at the hygiene-violation-detection site. Each detection call increments
    // the dedicated mutation_boundary_hygiene_violation_total slot that backs
    // the new (query:mutation-boundary-observability-stats) primitive surface.
    if (auto* ev_hv = aura::compiler::Evaluator::yield_hook_evaluator()) {
        ev_hv->bump_mutation_boundary_hygiene_violation_total();
    }
}
void aura::compiler::Evaluator::checkpoint_yield_boundary(bool at_mutation_boundary_yield) {
    bool had_boundary = any_active_mutation_boundary() || !active_mutation_stack().empty();
    if (!had_boundary && !at_mutation_boundary_yield)
        return;
    YieldBoundaryCheckpoint cp;
    cp.defuse_version = defuse_version_snapshot();
    cp.boundary_depth = mutation_boundary_depth();
    cp.mutation_stack_depth = active_mutation_stack().size();
    // Issue #1483 C2: wire per-fiber mutation_stack_depth metric
    // (lifetime high-water mark CAS). The same call site is the
    // canonical capture-from-stack site so the metric reflects
    // what the fiber will see when it resumes. The bump helper
    // is no-op when compiler_metrics_ is nullptr.
    bump_per_fiber_mutation_stack_depth_max(cp.mutation_stack_depth);
    cp.thread_id = std::this_thread::get_id();
    // Issue #2086: capture the owning Evaluator* at yield push so a
    // fiber-steal resume on a different host can clear the per-evaluator
    // panic defer depth we previously armed (otherwise orphan depth
    // sticks to the previous host's slot forever).
    cp.evaluator_id = static_cast<void*>(this);
    cp.had_active_boundary = had_boundary || at_mutation_boundary_yield;
    auto& ystack = active_yield_checkpoint_stack();
    ystack.push_back(cp);
    fiber_stack_pool_detail::g_yield_pool.track_depth(ystack.size());
    mutation_yield_count_.fetch_add(1, std::memory_order_relaxed);
    // Issue #1373: same-thread yield while a boundary is / was active
    // (checkpoint is taken on the yielding thread before any steal).
    if (cp.had_active_boundary) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->mutation_boundary_yield_same_thread_total.fetch_add(1, std::memory_order_relaxed);
    }
}
// Issue #1912: record batch-refresh latency + success/fail into CompilerMetrics.
// Shared by refresh_stable_refs_batch and restamp_pinned_stable_refs (Guard exit).
static void record_stable_ref_batch_metrics(CompilerMetrics* m, std::size_t ok,
                                            std::size_t stale_prevented, std::size_t fail,
                                            std::uint64_t latency_us) noexcept {
    if (!m)
        return;
    if (ok > 0)
        m->stable_ref_batch_refresh_total.fetch_add(ok, std::memory_order_relaxed);
    if (stale_prevented > 0)
        m->stale_ref_prevented_total.fetch_add(stale_prevented, std::memory_order_relaxed);
    if (fail > 0)
        m->batch_refresh_fail_total.fetch_add(fail, std::memory_order_relaxed);
    m->batch_refresh_calls_total.fetch_add(1, std::memory_order_relaxed);
    m->batch_refresh_latency_us_total.fetch_add(latency_us, std::memory_order_relaxed);
    // p99 proxy: track max latency (same approach as self-evo hold max).
    auto prev = m->batch_refresh_latency_us_max.load(std::memory_order_relaxed);
    while (latency_us > prev && !m->batch_refresh_latency_us_max.compare_exchange_weak(
                                    prev, latency_us, std::memory_order_relaxed)) {
    }
}
// Issue #1912: public batch refresh for AI-held StableNodeRef spans.
// auto_pin=true: pin_for_cow + registry pin before refresh so refs survive
// subsequent COW / Guard / steal. Returns # of successfully refreshed refs.
std::size_t aura::compiler::Evaluator::refresh_stable_refs_batch(
    std::span<aura::ast::FlatAST::StableNodeRef> refs, bool auto_pin) noexcept {
    const auto t0 = std::chrono::steady_clock::now();
    auto* ws = workspace_flat();
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    if (!ws) {
        const auto us =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now() - t0)
                                           .count());
        record_stable_ref_batch_metrics(m, 0, 0, refs.size(), us);
        return 0;
    }
    std::size_t ok = 0;
    std::size_t stale_prevented = 0;
    std::size_t fail = 0;
    for (auto& ref : refs) {
        if (auto_pin) {
            ref.pin_for_cow();
            pin_stable_ref_for_cow_boundary(ref);
            if (m)
                m->cow_pinned_across_layers_total.fetch_add(1, std::memory_order_relaxed);
        }
        const bool was_valid = ref.is_valid_in(*ws);
        if (ref.refresh_if_stale(*ws)) {
            if (auto_pin)
                ref.boundary_pinned = true;
            ++ok;
            if (!was_valid)
                ++stale_prevented;
        } else {
            ++fail;
        }
    }
    const auto us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    record_stable_ref_batch_metrics(m, ok, stale_prevented, fail, us);
    return ok;
}
// Issue #1912: batch registry-pin only (no refresh). Each ref is copied into
// cow_boundary_pinned_refs_ with boundary_pinned=true.
void aura::compiler::Evaluator::pin_stable_refs_for_cow_boundary(
    std::span<const aura::ast::FlatAST::StableNodeRef> refs) noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    for (const auto& ref : refs) {
        pin_stable_ref_for_cow_boundary(ref);
        if (m)
            m->cow_pinned_across_layers_total.fetch_add(1, std::memory_order_relaxed);
    }
}
// Issue #1912 / #2759 / #2960: children as StableNodeRef + registry pin for COW
// survival. Each ref is stamped via stamp_query_stable_ref_export (sole
// production isolation authority + query counters) before pin — never relies
// on FlatAST process-global capture under multi-tenant / hard-close.
// children_stable is layout-only (#2960); stamp fills tenant+fiber.
// Issue #3000: gate *before* children_stable (make_ref_layout lazy-aligns);
// production restamp-lag → empty batch (do not export pre-mutate gens).
// Issue #3328: production re-use of the pin force_refresh_pcv_span on
// fingerprint mismatch (or empty fail-closed — never silent pre-mutate
// walk). Soft: pcv_span_for_agent_export is identity.
// Issue #3392 (I1): hot-path zero-heap-temp. The StableNodeRef buffer is
// thread-local and reused — no per-call heap allocation on the Agent
// export face. #398 callback `for_each_stable_child` is the zero-alloc
// iteration; we adopt it here and keep the allocating convenience
// (`FlatAST::children_stable(NodeId)`) for C++ callers (per AC2).
std::vector<aura::ast::FlatAST::StableNodeRef>
aura::compiler::Evaluator::children_stable_batch(aura::ast::NodeId id) noexcept {
    thread_local std::vector<aura::ast::FlatAST::StableNodeRef> out;
    out.clear();
    auto* ws = workspace_flat();
    if (!ws)
        return out;
    auto kids = ws->children_columnar(id);
    const bool production = typed_audit::production_defaults_active();
    kids = ws->pcv_span_for_agent_export(kids, id, production);
    if (production && kids.has_fingerprint() &&
        kids.is_stale(static_cast<std::uint64_t>(ws->generation()), ws->wrap_epoch(),
                      ws->node_gen_for(id))) {
        kids = ws->force_refresh_pcv_span(kids, id);
        if (!kids.has_fingerprint())
            return out; // stale-span fail-closed (do not export pre-mutate)
    }
    for (std::size_t i = 0; i < kids.size(); ++i) {
        const auto cid = kids[i];
        if (cid == aura::ast::NULL_NODE)
            continue;
        if (!allow_query_stable_ref_export(cid))
            return out;
    }
    // Issue #3392: fill via for_each_stable_child callback (no per-call
    // heap allocation for the StableNodeRef vector). Same make_ref_layout
    // + pin + stamp as the old path, just zero-alloc iteration.
    ws->for_each_stable_child(id, [&](aura::ast::FlatAST::StableNodeRef r) {
        stamp_query_stable_ref_export(r);
        out.push_back(r);
    });
    pin_stable_refs_for_cow_boundary(out);
    for (auto& r : out)
        r.pin_for_cow();
    return out;
}
// Issue #1500 / #1497 / #1564 / #1912: batch refresh_if_stale over atomic-batch +
// COW-boundary pinned StableNodeRefs. Restamps full provenance
// (gen/wrap/cow/mutation_id/subtree_gen) while preserving fiber_id,
// workspace_id, and boundary_pinned. Called from fiber steal, Guard
// dtor, re_pin, GC safepoint, and yield-resume (#1497 unified hooks).
// #1564: also bumps process-wide provenance hot_path_auto_refresh counters.
// #1912: also records stable_ref_batch_refresh_total / stale_ref_prevented.
// Issue #3327: dump pinned StableNodeRef ids into the Agent-held hot-cone set.
void aura::compiler::Evaluator::note_restamp_hot_cone_held_from_pins_() noexcept {
    for (const auto& ref : atomic_batch_pinned_refs_)
        aura::ast::note_restamp_hot_cone_held_node(static_cast<std::uint32_t>(ref.id));
    std::scoped_lock<std::mutex> lock(cow_boundary_pins_mtx_);
    for (const auto& ref : cow_boundary_pinned_refs_)
        aura::ast::note_restamp_hot_cone_held_node(static_cast<std::uint32_t>(ref.id));
}
std::size_t aura::compiler::Evaluator::restamp_pinned_stable_refs() noexcept {
    const auto t0 = std::chrono::steady_clock::now();
    auto* ws = workspace_flat();
    if (!ws)
        return 0;
    // Issue #1630: restamp fiber_id to current fiber for all pinned refs
    // so steal/yield does not leave cross-fiber provenance drift.
    std::uint32_t current_fiber = 0;
    if (g_current_fiber_void != nullptr) {
        current_fiber = static_cast<std::uint32_t>(
            static_cast<aura::serve::Fiber*>(g_current_fiber_void)->id());
    }
    std::size_t refreshed = 0;
    std::size_t boundary_refreshed = 0;
    std::size_t fail = 0;
    auto restamp_one = [&](aura::ast::FlatAST::StableNodeRef& ref) {
        if (current_fiber != 0 && ref.fiber_id != 0 && ref.fiber_id != current_fiber &&
            ref.boundary_pinned) {
            ref.fiber_id = current_fiber;
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->boundary_pinned_auto_restamp_total.fetch_add(1, std::memory_order_relaxed);
            aura::core::provenance::record_boundary_pinned_auto_restamp();
        }
        const bool was_pinned = ref.boundary_pinned;
        const bool was_valid = ref.is_valid_in(*ws);
        if (ref.refresh_if_stale(*ws)) {
            if (was_pinned)
                ref.boundary_pinned = true;
            ++refreshed;
            if (was_pinned && !was_valid)
                ++boundary_refreshed;
        } else {
            ++fail;
        }
    };
    for (auto& ref : atomic_batch_pinned_refs_)
        restamp_one(ref);
    {
        std::scoped_lock<std::mutex> lock(cow_boundary_pins_mtx_);
        // Issue #2189: restamp Agent pin table; drop free/OOR so steal/Guard
        // never leaves dangling pins across hosts (invalidate-on-fail).
        for (auto& ref : cow_boundary_pinned_refs_) {
            const auto before = refreshed;
            restamp_one(ref);
            if (refreshed > before)
                agent_pin_restamp_total_.fetch_add(1, std::memory_order_relaxed);
        }
        auto it = std::remove_if(cow_boundary_pinned_refs_.begin(), cow_boundary_pinned_refs_.end(),
                                 [ws](const aura::ast::FlatAST::StableNodeRef& r) {
                                     if (r.id == aura::ast::NULL_NODE || r.id >= ws->size())
                                         return true;
                                     if (ws->is_free_slot(r.id) || !ws->is_live_node(r.id))
                                         return true;
                                     return false;
                                 });
        if (it != cow_boundary_pinned_refs_.end()) {
            const auto erased =
                static_cast<std::size_t>(std::distance(it, cow_boundary_pinned_refs_.end()));
            cow_boundary_pinned_refs_.erase(it, cow_boundary_pinned_refs_.end());
            if (erased > 0)
                agent_pin_invalidate_total_.fetch_add(erased, std::memory_order_relaxed);
        }
    }
    // Issue #1912: Guard / steal auto-refresh surfaces batch metrics.
    {
        const auto us =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now() - t0)
                                           .count());
        record_stable_ref_batch_metrics(static_cast<CompilerMetrics*>(compiler_metrics_), refreshed,
                                        boundary_refreshed, fail, us);
    }
    if (refreshed > 0) {
        bump_stable_ref_steal_auto_refresh(refreshed);
        bump_stable_ref_cross_cow_refresh(refreshed);
        // Issue #1645: paired legacy + per-CompilerMetrics bump at the
        // StableNodeRef::validate_or_refresh path (was: 1 of the 404 dead).
        if (auto* ev = aura::compiler::Evaluator::yield_hook_evaluator())
            ev->bump_stable_ref_cross_layer_mismatch();
        aura::core::provenance::record_hot_path_auto_refresh(refreshed);
        aura::core::provenance::record_policy_enforced();
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->cross_cow_provenance_enforced_total.fetch_add(refreshed, std::memory_order_relaxed);
        aura::core::provenance::record_cross_cow_provenance_enforced(refreshed);
        // Issue #1645: paired legacy raw atomic + per-CompilerMetrics
        // bump so (query:cross-cow-provenance-stats) and friends reflect
        // refresh rounds (was: 1 of the 404 dead bumps audit #1148 / #1645).
        if (auto* ev = aura::compiler::Evaluator::yield_hook_evaluator()) {
            for (std::uint64_t i = 0; i < refreshed; ++i)
                ev->bump_cross_cow_invalidations();
        }
        // Issue #1646 AC1: paired legacy + per-CompilerMetrics bumps at the
        // macro-dirty propagation + epoch-bump-for-macro sites. Both counters
        // back the new (query:mutation-boundary-observability-stats) primitive.
        if (auto* ev_mb = aura::compiler::Evaluator::yield_hook_evaluator()) {
            ev_mb->bump_mutation_boundary_macro_dirty_propagated_total();
            ev_mb->bump_mutation_boundary_epoch_bump_for_macro_total();
        }
        // Issue #1649: paired legacy + per-CompilerMetrics bumps at the
        // atomic_batch_pinning + template-respect site (paired #1646 +
        // adds the 2 #1649 distinct counter pair). All honor
        // Evaluator::yield_hook_evaluator() null fallback per #1908.
        if (auto* ev_e = aura::compiler::Evaluator::yield_hook_evaluator()) {
            ev_e->bump_mutate_template_marker_propagated_total();
            ev_e->bump_atomic_batch_hygiene_violation_prevented_total();
        }
    }
    if (boundary_refreshed > 0)
        bump_boundary_pinned_refresh(boundary_refreshed);
    return refreshed;
}
// Issue #1564 / #1630: policy-gated ensure_valid_or_refresh — production
// default for any primitive holding a StableNodeRef across mutate/query/GC/steal.
// Full provenance: fiber_id (unless boundary_pinned auto-restamp), cow_epoch,
// wrap_epoch via validate_or_refresh / refresh_if_stale.
std::optional<aura::ast::NodeView>
aura::compiler::Evaluator::ensure_valid_or_refresh(aura::ast::FlatAST::StableNodeRef& ref,
                                                   bool auto_refresh) noexcept {
    aura::core::provenance::record_ensure_valid_call();
    aura::core::provenance::record_policy_enforced();
    auto* ws = workspace_flat();
    if (!ws) {
        aura::core::provenance::record_ensure_valid_fail();
        return std::nullopt;
    }
    // Issue #3989: leftover-unless-eager. refresh_if_stale remakes via
    // make_safe_ref_layout (lazy-align hides leftover gen lag). Production
    // / latch deny unless allow_query_stable_ref_export (eager cone).
    // Soft / Off: query_stable_hard_reject_torn is false (one hard peek).
    if (query_stable_hard_reject_torn() && !allow_query_stable_ref_export(ref.id)) {
        aura::core::provenance::record_ensure_valid_fail();
        bump_provenance_mismatch();
        return std::nullopt;
    }
    // Issue #1630: real fiber_id provenance (g_current_fiber_void TLS).
    // Non-zero capture + non-zero current must match unless boundary_pinned
    // (then restamp fiber_id onto the current fiber and continue).
    std::uint32_t current_fiber = 0;
    if (g_current_fiber_void != nullptr) {
        current_fiber = static_cast<std::uint32_t>(
            static_cast<aura::serve::Fiber*>(g_current_fiber_void)->id());
    }
    // Issue #4438: fiberless production compares the per-Agent mint.
    // A live TLS fiber stays the boundary_pinned restamp source.
    if (current_fiber == 0 && aura::compiler::typed_audit::production_defaults_active())
        current_fiber = agent_scoped_fiber_id();
    if (ref.fiber_id != 0 && current_fiber != 0 && ref.fiber_id != current_fiber) {
        if (ref.boundary_pinned && auto_refresh) {
            // Pinned refs survive steal: restamp fiber provenance + gen/cow.
            // Issue #2056: do NOT restamp tenant_id (FailOnStale / isolation).
            ref.fiber_id = current_fiber;
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->boundary_pinned_auto_restamp_total.fetch_add(1, std::memory_order_relaxed);
            aura::core::provenance::record_boundary_pinned_auto_restamp();
            (void)ref.refresh_if_stale(*ws);
        } else {
            aura::core::provenance::record_fiber_id_mismatch();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->stable_ref_fiber_mismatch_prevented_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
            bump_provenance_mismatch();
            aura::core::provenance::record_ensure_valid_fail();
            return std::nullopt;
        }
    }
    // Issue #2056: cross-tenant StableNodeRef use under Restricted/Strict.
    // Stamped ref.tenant_id must match principal (or 0/unset). Denied refs
    // never silently restamp tenant — FailOnStale remains closed.
    if (ref.tenant_id != 0 && capability_tenant_id_ != 0 &&
        !aura::core::provenance::tenant_ids_compatible(ref.tenant_id, capability_tenant_id_)) {
        const bool sandbox_on =
            sandbox_mode_ || effect_sandbox_mode() != 0 || aura::core::sandbox::is_strict();
        if (sandbox_on) {
            aura::core::provenance::record_stable_ref_cross_tenant_deny();
            (void)check_workspace_isolation(capability_tenant_id_, ref.tenant_id,
                                            /*required_effects=*/0, "stable-ref-cross-tenant");
            bump_provenance_mismatch();
            aura::core::provenance::record_ensure_valid_fail();
            return std::nullopt;
        }
    }
    const bool policy_on = auto_refresh &&
                           stable_ref_auto_refresh_policy_.load(std::memory_order_relaxed) &&
                           !::aura::memory::is_prod_preset_active();
    if (!policy_on) {
        // FailOnStale: validate only.
        if (!ref.is_valid_in(*ws)) {
            aura::core::provenance::record_ensure_valid_fail();
            bump_provenance_mismatch();
            return std::nullopt;
        }
        ref.validate_with_provenance(*ws);
        aura::core::provenance::record_ensure_valid_success();
        return ws->get_safe(ref);
    }
    // AutoRefreshOnBoundary (default) — full validate_or_refresh.
    auto view = ref.validate_or_refresh(*ws);
    if (!view) {
        aura::core::provenance::record_ensure_valid_fail();
        bump_provenance_mismatch();
        return std::nullopt;
    }
    // Issue #1630: count COW provenance enforcement when pin survived.
    if (ref.boundary_pinned) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->cross_cow_provenance_enforced_total.fetch_add(1, std::memory_order_relaxed);
        aura::core::provenance::record_cross_cow_provenance_enforced();
    }
    // Issue #1647: paired legacy + per-CompilerMetrics bump at the
    // validate_or_refresh success path (refresh-success counter,
    // distinct from stable_ref_auto_pin_total which counts pin-time).
    if (auto* ev_d = aura::compiler::Evaluator::yield_hook_evaluator()) {
        ev_d->bump_cross_boundary_auto_refresh_success_total();
    }
    aura::core::provenance::record_ensure_valid_success();
    return view;
}
// Issue #1497: single auto-restamp entry for GC/steal/compact/resume.
// Ensures every production path runs the same restamp + site metrics
// so boundary_pinned refs cannot skip refresh under AI multi-round load.
std::size_t
aura::compiler::Evaluator::auto_restamp_pinned_stable_refs_at(StableRefRefreshSite site) noexcept {
    const auto n = restamp_pinned_stable_refs();
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        switch (site) {
            case StableRefRefreshSite::Steal:
                m->stable_ref_validations_at_steal.fetch_add(n, std::memory_order_relaxed);
                break;
            case StableRefRefreshSite::GcSafepoint:
                m->stable_ref_validations_at_gc_safepoint.fetch_add(n, std::memory_order_relaxed);
                break;
            case StableRefRefreshSite::CompactOrRepin:
                // Compact/repin shares steal validation surface historically
                // (#1473 re_pin path) + cow_repin_on_steal.
                m->stable_ref_validations_at_steal.fetch_add(n, std::memory_order_relaxed);
                m->cow_repin_on_steal.fetch_add(1, std::memory_order_relaxed);
                break;
            case StableRefRefreshSite::YieldResume:
                m->stable_ref_validations_at_steal.fetch_add(n, std::memory_order_relaxed);
                break;
            case StableRefRefreshSite::Join:
                // Issue #1595: join/parallel path — dedicated post-join repin counter.
                m->stable_ref_post_join_repin_total.fetch_add(n, std::memory_order_relaxed);
                m->stable_ref_validations_at_steal.fetch_add(n, std::memory_order_relaxed);
                break;
        }
    }
    return n;
}
// Issue #3019: unified restamp after boundary / abort / steal / densify.
// Order (do not reverse — stables/pins must observe the post-restamp gen):
//   1. restamp_all_node_generations   (FlatAST node_gen_)
//   2. restamp_pinned_stable_refs     (StableNodeRef / pinned stable)
//   3. restamp_all_pins_for_arena     (LifetimePin)
// Soft + steal/densify + no wrap pending + no last-budget-exceeded:
// stable-only (no extra node/pin walk).
// Issue #4252: the steal/densify arm below passes this (the OWNER eval
// performing the restamp) to the face-drop helper, so the Occurrence persist
// clear keys off that eval's own commit TypeChecker instead of the TLS
// commit TC / stamp last-look TC (null or a peer during fiber handoff).
aura::compiler::Evaluator::UnifiedRestampResult
aura::compiler::Evaluator::unified_restamp_after_boundary(UnifiedRestampSite site) noexcept {
    UnifiedRestampResult r{};
    aura::ast::g_unified_restamp_calls_total.fetch_add(1, std::memory_order_relaxed);
    auto* ws = workspace_flat();
    const bool wrap_pending = ws && ws->auto_restamp_pending();
    const bool last_budget = ws && ws->restamp_last_budget_exceeded();
    const bool production = typed_audit::production_defaults_active();
    const bool boundary =
        site == UnifiedRestampSite::BoundarySuccess || site == UnifiedRestampSite::AbortRestore;
    // Soft steal/densify with no wrap and no torn budget: no extra walk.
    if (!boundary && !production && !wrap_pending && !last_budget) {
        const auto sref_site = (site == UnifiedRestampSite::Densify)
                                   ? StableRefRefreshSite::CompactOrRepin
                                   : StableRefRefreshSite::Steal;
        r.stables = auto_restamp_pinned_stable_refs_at(sref_site);
        r.skipped_extra = true;
        return r;
    }
    // Issue #3063 / #3171: production steal/densify restamp advances
    // invalidate_gen *before* node/pin restamp so in-flight IR Move cannot
    // elide on the pre-restamp green proof. Soft already returned above
    // (zero extra lock / atomics). #3171 also drops keyed escape summaries
    // for this eval identity — GC compact / resume / steal-adjacent
    // restamps were missing the #2507 clear (canonical steal-complete /
    // Phase-5 still bump path counters via note_*).
    if (site == UnifiedRestampSite::StealComplete || site == UnifiedRestampSite::Densify) {
        if (typed_audit::invalidate_fast_path_before_steal_densify_restamp(this)) {
            const auto gen = typed_audit::rehydrate_miss_invalidate_gen_v_read();
            (void)aura_jit_walk_active_closures(gen == 0 ? 1 : gen);
            aura_aot_record_deopt_on_steal();
        }
        // Issue #3238: steal/densify restamp under a live Guard must
        // dirty-root revalidate immediately (not wait for exit). Soft
        // observe. Quiet (!live): helper false.
        // Issue #3361: helper now runs the revalidate itself when given a
        // non-null Evaluator* — drop the caller-side duplicate.
        if (typed_audit::note_densify_entry_under_live_mutation(this)) {
            // revalidate already done inside the helper (Issue #3361).
        }
        if (void* m = compiler_metrics_)
            (void)aura::compiler::clear_escape_move_elision_gate_for_eval(m);
        // Issue #3482: Evaluator-backed persist clear after #3171 escape
        // drop. Soft helper no-ops; this C ABI is production-gated.
        aura_clear_occurrence_persist_buffer(this);
    }
    // Issue #3019: this stays `if (ws)` so the call order is node gen,
    // then stable, then pin. Issue #5529: a generation already published
    // by a full restamp skips the node walk; stables and pins still run.
    if (ws) {
        if (!ws->node_gens_already_published()) {
            ws->restamp_all_node_generations();
            r.nodes = static_cast<std::size_t>(ws->restamp_nodes_last());
            r.budget_exceeded = ws->restamp_last_budget_exceeded();
            if (wrap_pending) {
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->generation_auto_restamp_on_wrap.fetch_add(1, std::memory_order_relaxed);
            }
            if (r.budget_exceeded) {
                aura::ast::g_unified_restamp_torn_visible_total.fetch_add(
                    1, std::memory_order_relaxed);
                // Issue #3041: production budget exceed → force QueryEpoch stale
                // so Agents poll query:query-epoch-stats after Guard (lazy-align
                // still ran above). Soft: metric-only (existing exceeded total).
                if (production) {
                    note_restamp_hot_cone_held_from_pins_(); // Issue #3327
                    // Issue #3259: lazy-only → eager hot cone; never green a pre-mutate gen.
                    // Issue #3426: overflow skip lives in restamp_hot_cone_after_budget.
                    if (r.nodes == 0)
                        r.nodes = ws->restamp_hot_cone_after_budget();
                    aura::core::force_query_epoch_stale_from_restamp_budget();
                    // Issue #3287: residual-lag assertion — g_unified_restamp_torn_visible_total
                    // after the hot-cone eager restamp. A lagging node must not
                    // keep a clean stable-ref export. Soft / budget==0: zero extra.
                    if (ws->restamp_over_budget_torn())
                        aura::ast::g_unified_restamp_torn_visible_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
        }
    }
    const auto sref_site = (site == UnifiedRestampSite::Densify)
                               ? StableRefRefreshSite::CompactOrRepin
                               : StableRefRefreshSite::Steal;
    r.stables = auto_restamp_pinned_stable_refs_at(sref_site);
    const std::uint64_t gen = ws ? ws->generation() : 0;
    r.pins = aura::core::lifetime::restamp_all_pins_for_arena(std::uint64_t{0}, gen);
    return r;
}
// Issue #1446: re_pin_cow_children_from_snapshot — walk the
// outermost MutationBoundaryGuard's pinned StableNodeRef / COW
// children and re-pin them after a steal or GC compact event.
// Called from restore_post_yield_or_rollback (AC1) and from the
// arena compact hook (AC2). Bumps cow_repin_on_steal metric on
// success; bumps checkpoint_lost_on_compact if the checkpoint is
// missing (memory-safety event — should be 0 in steady state).
// Issue #1500: actually batch-restamp pinned refs (no longer a
// metrics-only stub).
bool aura::compiler::Evaluator::re_pin_cow_children_from_snapshot() {
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(compiler_metrics());
    auto* ws = workspace_flat();
    if (!ws) {
        if (m)
            m->checkpoint_lost_on_compact.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Issue #1497 / #3019: unified restamp (node gen → stable → pin)
    // after densify/compact. Soft with no wrap/budget skips extra walks.
    (void)unified_restamp_after_boundary(UnifiedRestampSite::Densify);
    if (m)
        m->panic_transfer_nested_success.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// Issue #1446 AC2: on_arena_compact_hook — registered with
// arena.set_on_compact_hook() during Evaluator ctor. When the arena
// runs compact/defrag, this hook is invoked AFTER reclaim; we walk
// the active Guard stack and call re_pin_cow_children_from_snapshot()
// on each (outermost + nested) to keep StableNodeRef / COW pins in
// sync with the post-compact arena state.
//
// Issue #1637: appended the panic checkpoint closed-loop restore
// step (restore_panic_checkpoint_on_arena_compact_if_needed —
// bumps post_compact_checkpoint_restore_total on success). The
// no-pending-checkpoint fast path is a single null-check + branch
// so steady-state cost stays negligible; only pending checkpoints
// drive the truncate / generation / invalidate / walk_active_closures
// / clear lifecycle close.
void aura::compiler::Evaluator::on_arena_compact_hook_thunk(void* ctx) noexcept {
    if (ctx)
        static_cast<Evaluator*>(ctx)->on_arena_compact_hook();
}
// Issue #3370: arena auto-arm known-roots hook thunk. Fires before
// live_compact(Moving) (when the owning Evaluator has bound the hook)
// so the Evaluator known-root slot inventory (workspace_flat_ /
// workspace_pool_ / mutate-target / current flat+pool / WorkspaceTree /
// RootRemap stable+closure-capture / opaque_heap_ aliases) is
// registered for the next Moving window. No-op when ctx is null
// (defensive — set_arena wiring is idempotent + ownership-checked).
// Same single-bump cost as the existing on_arena_compact_hook_thunk
// above (one indirect call + one atomic counter tick in the body).
void aura::compiler::Evaluator::on_arena_known_roots_hook_thunk(void* ctx) noexcept {
    if (ctx)
        static_cast<Evaluator*>(ctx)->register_known_moving_densify_root_slots();
}
// Issue #4386: auto-arm commit hook. Null ctx is success (no arm to release).
bool aura::compiler::Evaluator::on_arena_unstable_remap_commit_thunk(void* ctx,
                                                                     bool relocated) noexcept {
    if (!ctx)
        return true;
    return static_cast<Evaluator*>(ctx)->commit_unstable_densify_root_remap(relocated);
}
// Issue #4396: pre-unlock live-container rewrite. Null ctx / arena is
// success (no containers). Does not release the value-slot arm.
bool aura::compiler::Evaluator::on_arena_live_container_rewrite_thunk(void* ctx,
                                                                      void* arena) noexcept {
    if (!ctx || !arena)
        return true;
    return static_cast<Evaluator*>(ctx)->rewrite_live_containers_for_arena_(
        static_cast<aura::ast::ASTArena*>(arena));
}
void aura::compiler::Evaluator::on_arena_compact_hook() {
    clear_sym_intern();
    re_pin_cow_children_from_snapshot();
    // Issue #1612: GC compact path — MacroIntroduced marker/provenance repin.
    (void)refresh_stale_macro_frames(0, 0);
    probe_and_repin_macro_provenance();
    // Issue #1637: closed-loop panic checkpoint restore on GC compact
    // (paired with the resume path via run_post_restore_lifecycle_close
    // in evaluator_workspace_tree.cpp).
    restore_panic_checkpoint_on_arena_compact_if_needed();
    // Issue #2162: compact-only recovery when no Guard owns the pipeline.
    // Compact has no boundary enter snapshot — only drain deferred reemit
    // (SoftEnter/Defer left pending). Do not use lifetime dirty_upward
    // alone: that would re-fire recovery on every GC compact after any
    // historical mark_dirty and can re-register AOT slots under host
    // reemit fixtures (heap corruption under multi-AC tests).
    // Issue #2273: steal-path observability — bumped on migration
    // refresh BEFORE the drain so Agents can correlate "pending
    // was observed on this steal" with "drain happened later".
    // fb_void encodes the fiber_id (cast to int64_t for query).
    void* fb_void = g_current_fiber_void;
    const std::int64_t steal_fiber_id =
        (fb_void != nullptr) ? static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(fb_void))
                             : 0;
    aura_hot_update_on_deferred_reemit_seen_on_steal(steal_fiber_id);
    // Issue #2715: deferred reemit on steal stays sticky until
    // BoundaryExit (no foreign-worker drain). Under production, the
    // reemit body (run_hot_update_recovery_if_needed) must NOT run on
    // the steal-complete path — the stealing worker is not the owning
    // eval thread, and running the reemit body off-thread races with
    // the mutation-boundary / owning-eval invariants. Pending stays
    // sticky (deferred_reemit_pending_v2_ stays true) until the next
    // legitimate BoundaryExit on the owning eval (per #2604 — the
    // sole automatic drain site for Deferred kind under production).
    // The observability counter (reemit_deferred_seen_on_steal_total)
    // already bumps above (line 812 — unconditional) so Agents can
    // correlate "pending was observed on this steal". Soft / test
    // path keeps the existing behavior (drain on steal) so unit tests
    // can exercise the recovery path without setting up BoundaryExit
    // sequencing. The gate is `!production_defaults_active()` —
    // production multi-worker must not off-thread reemit under
    // exchange races (per #2690 exchange-not-check). Decision table
    // documented in hot_update_registry.hh near ReemitBoundaryPolicy.
    if (!aura::compiler::typed_audit::production_defaults_active() &&
        mutation_boundary_depth() == 0 && aura_hot_update_has_deferred_reemit() != 0) {
        const auto cur = defuse_version_.load(std::memory_order_acquire);
        const auto dirty_n = workspace_flat_ ? workspace_flat_->mark_dirty_upward_call_count() : 0;
        run_hot_update_recovery_if_needed(/*success=*/true, cur, dirty_n);
    }
}
bool aura::compiler::Evaluator::restore_post_yield_or_rollback() {
    // Issue #921: strengthen post-yield/steal checkpoint consistency.
    // Always restamp top-of-stack metadata on any desync (not only
    // thread migration), then re-evaluate drift. Debug builds assert
    // that mutation-stack depth and boundary depth stay coherent.
    auto& stack = active_yield_checkpoint_stack();
    if (stack.empty())
        return true;
    auto cp = stack.back();
    const std::size_t current_mdepth = active_mutation_stack().size();
    const std::size_t current_bdepth = mutation_boundary_depth();
    const std::uint64_t current_ver = defuse_version_snapshot();
    bool thread_migrated = cp.thread_id != std::this_thread::get_id();
    // Issue #2086 / #2194: on fiber-steal / cross-evaluator resume, clear
    // panic-defer depth the **previous** host armed. Gate on evaluator_id
    // mismatch (not only thread_migrated) so multi-eval same-thread steals
    // and restamped thread_id cases still drop orphan slots. Without this,
    // a fiber that yields on Evaluator A and resumes on B leaves A's slot
    // permanently armed. Clear before restamp so per-eval counter is gone.
    if (cp.evaluator_id != nullptr && cp.evaluator_id != static_cast<void*>(this)) {
        const auto cleared = aura::gc_hooks::clear_gc_defer_for_evaluator(cp.evaluator_id);
        if (cleared > 0) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
                m->gc_defer_orphan_cleared_total.fetch_add(cleared, std::memory_order_relaxed);
                m->fiber_migration_gc_defer_cleared_total.fetch_add(cleared,
                                                                    std::memory_order_relaxed);
            }
        }
    }
    bool size_mismatch = cp.mutation_stack_depth != current_mdepth;
    bool depth_mismatch = current_bdepth != cp.boundary_depth;
    bool version_drift_pre = !is_version_current(cp.defuse_version);
    // Issue #1373: record cross-thread migration *before* restamp
    // clears the flag (restamp re-keys thread_id to current).
    if (thread_migrated && cp.had_active_boundary) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->mutation_boundary_cross_thread_migration_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
    }
    if (thread_migrated || size_mismatch || depth_mismatch || version_drift_pre) {
        fiber_stack_pool_detail::pool_stats().size_mismatches_caught.fetch_add(
            1, std::memory_order_relaxed);
        // Issue #921: restamp on *any* desync (steal/resume path
        // previously only restamped on thread_migrated). Keeps
        // yield-checkpoint top aligned with live mutation state so
        // a subsequent restore after nested yields does not false-fail.
        cp.thread_id = std::this_thread::get_id();
        // Issue #2086: re-stamp evaluator_id on the restamped checkpoint
        // so a subsequent steal (this becomes the "previous host") is
        // correctly attributed for clear_gc_defer_for_evaluator.
        cp.evaluator_id = static_cast<void*>(this);
        cp.boundary_depth = current_bdepth;
        cp.mutation_stack_depth = current_mdepth;
        // Issue #1483 C2: wire per-fiber mutation_stack_depth metric
        // at the restamp path (when the captured cp drifts from
        // current state — thread_migrated, size_mismatch,
        // depth_mismatch, or version_drift_pre). Restamp aligns
        // the metric with the post-drift corrected depth.
        bump_per_fiber_mutation_stack_depth_max(cp.mutation_stack_depth);
        cp.defuse_version = current_ver;
        fiber_stack_pool_detail::pool_stats().restamps.fetch_add(1, std::memory_order_relaxed);
        // Also restamp live fiber yield stack storage if present.
        if (g_current_fiber_void != nullptr) {
            auto* fiber = static_cast<aura::serve::Fiber*>(g_current_fiber_void);
            // Issue #1404 Option 1: capture mismatch flag. Caller-side
            // merr surfacing via the fiber-local error channel is the
            // follow-up (the existing rollback path already uses
            // size_mismatch / thread_migrated signals for this caller).
            [[maybe_unused]] const bool yc_mismatch =
                fiber_stack_pool_detail::restamp_yield_checkpoint_top(this, fiber);
        }
        // Issue #1497: yield-resume desync → auto-restamp pinned StableNodeRefs
        // so boundary_pinned / atomic-batch handles stay valid across steal.
        (void)auto_restamp_pinned_stable_refs_at(StableRefRefreshSite::YieldResume);
        thread_migrated = false;
        size_mismatch = false;
        depth_mismatch = false;
    }
#ifndef NDEBUG
    // Strict assert: after restamp, stack depth vs boundary slot must agree
    // when a boundary was active at yield (production migration safety).
    if (cp.had_active_boundary) {
        // Issue #3552: pass current Fiber id (0 for off-fiber main-thread fallback).
        const std::uint64_t fid =
            (aura::serve::g_current_fiber != nullptr) ? aura::serve::g_current_fiber->id() : 0;
        int* slot = mutation_boundary_depth_slot(this, fid);
        const int depth_slot = slot ? *slot : 0;
        // Internal post-restamp depth agreement. This block is !NDEBUG only.
        // External steal/rollback still returns through the caller.
        AURA_COLD_CONTRACT(static_cast<std::size_t>(depth_slot) == current_bdepth ||
                           current_mdepth == cp.mutation_stack_depth);
    }
#endif
    stack.pop_back();
    if (!cp.had_active_boundary)
        return true;
    bool version_drift = !is_version_current(cp.defuse_version);
    // Issue #3813: pass C-bridge and table as independent domains (live
    // samples here; dual-track must not conflate C-bridge with table).
    if (aura_aot_probe_checkpoint_version(cp.defuse_version, current_bridge_epoch(),
                                          aura_aot_func_table_epoch())) {
        version_drift = true;
        aura_aot_record_deopt_on_steal();
    }
    // After restamp, version_drift against the *current* stamp should be false
    // unless AOT deopt probe fired or concurrent mutation advanced again.
    if (thread_migrated || version_drift || depth_mismatch || size_mismatch) {
        cross_fiber_rollback_count_.fetch_add(1, std::memory_order_relaxed);
        // Issue #1373: yield-path forced rollback / failure signal.
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->mutation_boundary_yield_rollback_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1461: Agent Decision Metrics — recovery-failure is the
        // panic-count source for (agent:decision-metrics). Fiber resume
        // mismatch is the production recovery-failure path.
        bump_mutation_boundary_recovery_failure();
        bump_mutation_boundary_rollback();
        bump_guard_panic_reflect_boundary_violation_prevented();
        (void)MutationBoundaryGuard::success_flag_exchange_false(
            outermost_mutation_success_flag_.load(std::memory_order_acquire));
        // Issue #1260: transfer pending panic checkpoint across steal/resume
        // mismatch so panic signals survive fiber migration.
        if (pending_panic_checkpoint()) {
            bump_panic_checkpoint_transfer_count();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
                m->panic_transfer_on_steal.fetch_add(1, std::memory_order_relaxed);
            if (Evaluator::g_current_fiber_void != nullptr) {
                auto* fiber = static_cast<aura::serve::Fiber*>(Evaluator::g_current_fiber_void);
                // Issue #1404 Option 1: capture mismatch flag. Panic-transfer
                // path already forces rollback via success flag below.
                [[maybe_unused]] const bool yc_mismatch =
                    fiber_stack_pool_detail::restamp_yield_checkpoint_top(this, fiber);
            }
            // Force rollback path via success flag so Guard dtor restores.
            if (panic_auto_rollback_)
                (void)MutationBoundaryGuard::success_flag_exchange_false(
                    outermost_mutation_success_flag_.load(std::memory_order_acquire));
        } else if (cp.had_active_boundary) {
            // Had boundary but lost checkpoint — record lost-on-steal.
            bump_panic_checkpoint_lost_on_steal();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
                m->panic_transfer_failed.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #2162: fiber-steal version-drift with no Guard still on this
        // host (depth==0) must not leave deferred dirty without recovery.
        // When Guard remains (depth>0), dtor owns the pipeline (AC3 single-owner).
        // Snapshot current dirty_upward so only defuse delta / deferred fires
        // (not lifetime mark_dirty count).
        if (mutation_boundary_depth() == 0 && version_drift) {
            const auto dirty_n =
                workspace_flat_ ? workspace_flat_->mark_dirty_upward_call_count() : 0;
            run_hot_update_recovery_if_needed(/*success=*/false, cp.defuse_version, dirty_n);
        }
        return false;
    }
    // Issue #1260 happy path: successful resume with pending checkpoint —
    // restamp so the new fiber owns the checkpoint provenance.
    if (pending_panic_checkpoint() && cp.had_active_boundary) {
        bump_panic_checkpoint_transfer_count();
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->panic_transfer_on_steal.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}
// Issue #213 Cycle 3: function pointer implementations
// that the fiber side calls. The setter is called by
// Fiber::resume() to update g_current_fiber_void. The
// deleter is called by ~Fiber() to free the per-fiber
// storage. Both are defined here because the storage type
// (std::vector<MutationCheckpoint>) is opaque to fiber.cpp.
namespace {
    void* fiber_setter_impl(void* f) {
        auto prev = aura::compiler::Evaluator::get_current_fiber();
        aura::compiler::Evaluator::set_current_fiber(f);
        return prev;
    }
    void fiber_storage_deleter_impl(void* p) {
        fiber_stack_pool_detail::release_mutation_stack(p);
    }
    void fiber_yield_checkpoint_deleter_impl(void* p) {
        fiber_stack_pool_detail::release_yield_stack(p);
    }
    void fiber_yield_checkpoint_impl(uint8_t reason) {
        // Issue #1403: read top of thread-local stack instead
        // of a single thread_local pointer.
        auto* ev = Evaluator::yield_hook_evaluator();
        if (!ev)
            return;
        bool at_boundary =
            reason == static_cast<uint8_t>(aura::serve::YieldReason::MutationBoundary);
        ev->checkpoint_yield_boundary(at_boundary);
        // Issue #1580: stamp resume-refresh hints onto the current fiber so
        // post-steal EnvFrame refresh can target the active frame/epoch.
        if (Evaluator::g_current_fiber_void != nullptr) {
            auto* fiber = static_cast<aura::serve::Fiber*>(Evaluator::g_current_fiber_void);
            const auto frames = ev->env_frames_size();
            const std::uint64_t env_hint = frames > 0 ? static_cast<std::uint64_t>(frames - 1) : 0;
            fiber->set_resume_refresh_hints(env_hint, ev->current_bridge_epoch());
        }
    }
    void fiber_resume_validate_impl() {
        // Issue #1403: read top of thread-local stack instead
        // of a single thread_local pointer.
        auto* ev = Evaluator::yield_hook_evaluator();
        if (!ev)
            return;
        const std::uint64_t ver = ev->defuse_version_snapshot();
        const std::uint64_t bridge = ev->current_bridge_epoch();
        // Issue #3813: independent C-bridge + table samples (not C vs table).
        if (aura_aot_probe_checkpoint_version(ver, bridge, aura_aot_func_table_epoch()))
            aura_aot_record_deopt_on_steal();
        (void)ev->restore_post_yield_or_rollback();
        ev->restore_panic_checkpoint_on_fiber_resume_if_needed();
        // Issue #1580 / #2194: closed-loop refresh after yield validate
        // (pairs with Fiber::resume → aura_evaluator_post_resume_refresh →
        // refresh_after_fiber_migration).
        ev->refresh_after_fiber_migration(Evaluator::g_current_fiber_void);
    }
    void fiber_sync_mutation_stack_impl(void* per_fiber_stack) {
        Evaluator::sync_per_fiber_mutation_stack(per_fiber_stack);
    }
} // namespace
// Register the function pointers at static-init time. The
// fiber side calls them; we don't need the Evaluator to
// know about Fiber (one-way dependency).
struct FiberHookRegistrar {
    FiberHookRegistrar() noexcept { // #4936
        aura::serve::g_fiber_setter_ = fiber_setter_impl;
        aura::serve::g_fiber_sync_mutation_stack_ = fiber_sync_mutation_stack_impl;
        aura::serve::g_fiber_storage_deleter_ = fiber_storage_deleter_impl;
        aura::serve::g_fiber_yield_checkpoint_deleter_ = fiber_yield_checkpoint_deleter_impl;
        aura::serve::g_fiber_yield_checkpoint_ = fiber_yield_checkpoint_impl;
        aura::serve::g_fiber_resume_validate_ = fiber_resume_validate_impl;
    }
};
static FiberHookRegistrar g_fiber_hook_registrar{};
std::vector<aura::compiler::Evaluator::MutationCheckpoint>&
aura::compiler::Evaluator::active_mutation_stack_static() {
    if (g_current_fiber_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(g_current_fiber_void);
        auto* stack = fiber_stack_pool_detail::ensure_mutation_stack_ptr(fiber);
        fiber_stack_pool_detail::g_mutation_pool.track_depth(stack->size());
        return *stack;
    }
    return g_main_thread_stack;
}
// Issue #236 follow-up / #1746 / #3552: per-(Evaluator, Fiber), per-thread
// depth slot for MutationBoundaryGuard. thread_local nested map keyed by
// (Evaluator::instance_id_, Fiber::id()). Address reuse after free would
// otherwise alias a destroyed Evaluator's depth and corrupt nesting
// (UAF / wrong outermost). Each fiber has its own slot per (instance_id,
// fiber_id) it touches; cross-worker hot-swap (Fiber migrates to another
// worker) no longer leaks the previous Fiber's depth count because the
// new worker thread's TLS starts empty for this (instance_id, fiber_id)
// pair. Map entries stay after last guard destructs (cheap; avoids heap
// churn). fiber_id == 0 falls back to the legacy single-slot-per-instance
// path (zero-cost for soft / single-eval MVP).
//
// Returns a pointer to an int initialized to 0 the first time it's
// accessed for a given (thread, instance_id, fiber_id).
int* aura::compiler::Evaluator::mutation_boundary_depth_slot(Evaluator* ev,
                                                             std::uint64_t fiber_id) {
    if (!ev) {
        thread_local int null_slot = 0;
        return &null_slot;
    }
    struct Slot {
        std::unordered_map<std::uint64_t, std::unordered_map<std::uint64_t, int>> depths;
    };
    // thread_local unique_ptr auto-deletes the Slot on thread exit;
    // the raw `Slot*` pattern leaks one Slot per thread that ever
    // touched this path. std::unique_ptr keeps the same `slot->depths`
    // access pattern for callers.
    thread_local std::unique_ptr<Slot> slot = std::make_unique<Slot>();
    const auto id = ev->instance_id();
    auto& inner = slot->depths[id]; // auto-creates empty inner map if absent
    auto it = inner.find(fiber_id);
    if (it == inner.end()) {
        it = inner.emplace(fiber_id, 0).first;
    }
    return &it->second;
}
// Issue #2686: TLS depth while (eval-current) holds exclusive/shared
// workspace pin. Nested MutationBoundary unique acquire under this pin
// fails closed (EDEADLK prevention) — see mutation_boundary try_acquire.
namespace {
    thread_local int g_eval_current_shared_pin_depth = 0;
} // namespace
void Evaluator::note_eval_current_shared_enter() noexcept {
    ++g_eval_current_shared_pin_depth;
}
void Evaluator::note_eval_current_shared_exit() noexcept {
    if (g_eval_current_shared_pin_depth > 0)
        --g_eval_current_shared_pin_depth;
}
bool Evaluator::eval_current_holds_shared_pin() noexcept {
    return g_eval_current_shared_pin_depth > 0;
}
// Issue #2746: TLS region key while a parallel-intend task body runs.
// Issue #2754: companion cone / ImpactScope mask (bitset) for equal-key
// mask-AND disjointness on the concurrent admit path. 0 = unknown cone
// (conservative: equal keys still reject as overlap under production).
namespace {
    thread_local std::uint64_t g_parallel_task_region_key = 0;
    thread_local std::uint64_t g_parallel_task_cone_mask = 0;
} // namespace
void Evaluator::note_parallel_task_region_key(std::uint64_t key) noexcept {
    g_parallel_task_region_key = key;
}
void Evaluator::clear_parallel_task_region_key() noexcept {
    g_parallel_task_region_key = 0;
}
std::uint64_t Evaluator::parallel_task_region_key() noexcept {
    return g_parallel_task_region_key;
}
// Issue #2754: TLS cone / ImpactScope mask for #2724 residual concurrent admit.
void Evaluator::note_parallel_task_cone_mask(std::uint64_t mask) noexcept {
    g_parallel_task_cone_mask = mask;
}
void Evaluator::clear_parallel_task_cone_mask() noexcept {
    g_parallel_task_cone_mask = 0;
}
std::uint64_t Evaluator::parallel_task_cone_mask() noexcept {
    return g_parallel_task_cone_mask;
}
// ═════════════════════════════════════════════════════════════════════════
// Issue #157 Phase 1: yield_mutation_boundary implementation.
//
// The lock + version accessors are public inline methods on Evaluator
// (in evaluator.ixx), but yield_mutation_boundary must be defined here
// in the .cpp (not the .ixx) because the extern function pointer
// g_fiber_yield_mutation_boundary lives in messaging_bridge.h, a
// non-module header that the module interface cannot include.
//
void Evaluator::bind_yield_hook_evaluator() {
    // Issue #1403/#6197: push onto the running fiber's inline stack.
    // RAII pairing with unbind_yield_hook_evaluator() keeps it LIFO
    // and follows the fiber across worker migration.
    (void)yield_hook_stack().push(static_cast<void*>(this));
}
// Issue #456: per-thread query-evaluator accessors.
void Evaluator::set_query_evaluator(Evaluator* ev) noexcept {
    g_query_evaluator = ev;
    // Issue #5844: a private offload job's Evaluator lives and dies on its
    // pool thread. Publishing it process-wide let two concurrent jobs
    // interleave their save/restore and park the scheduler-hook fallback on
    // a destroyed Evaluator (worker resume then read a freed ArenaGroup).
    if (aura::messaging::offload_private_eval_active())
        return;
    g_scheduler_stats_evaluator.store(ev, std::memory_order_release);
}
Evaluator::QueryEvaluatorSlots Evaluator::query_evaluator_slots() noexcept {
    return QueryEvaluatorSlots{g_query_evaluator,
                               g_scheduler_stats_evaluator.load(std::memory_order_acquire)};
}
void Evaluator::restore_query_evaluator(Evaluator* owner,
                                        const QueryEvaluatorSlots& prev) noexcept {
    if (g_query_evaluator == owner)
        g_query_evaluator = prev.thread_slot;
    // Issue #5844: compare-and-restore only. Another service may have
    // published since; a blind store would hand it (or a dead predecessor)
    // back out of order.
    Evaluator* expected = owner;
    g_scheduler_stats_evaluator.compare_exchange_strong(
        expected, prev.process_slot, std::memory_order_acq_rel, std::memory_order_acquire);
}
Evaluator* Evaluator::get_query_evaluator() noexcept {
    // Issue #1133: thread_local may be null on worker threads spawned
    // mid-session; fall back to process-wide scheduler stats pointer.
    if (g_query_evaluator)
        return g_query_evaluator;
    return g_scheduler_stats_evaluator.load(std::memory_order_acquire);
}
// Issue #2347: MultiFiberMailbox Strict path may force outermost mutation
// mark-failed when blocking recv rejects exceed the Guard window threshold.
// Issue #3048: mark_outermost_mutation_failed also revokes session grants
// (abort path independent of Guard dtor).
extern "C" void aura_evaluator_mark_outermost_mutation_failed() noexcept {
    if (auto* ev = Evaluator::get_query_evaluator())
        ev->mark_outermost_mutation_failed();
}
void Evaluator::mark_outermost_mutation_failed() noexcept {
    (void)MutationBoundaryGuard::success_flag_exchange_false(
        outermost_mutation_success_flag_.load(std::memory_order_acquire));
    // Issue #3048: abort / force-cancel path — revoke session grants
    // bound to this fiber's captured outermost mid even if Guard dtor
    // never runs. Second call (Guard dtor #2944) is a no-op (AC3).
    const auto mid = aura::serve::current_fiber_session_mid();
    if (mid != 0) {
        // Issue #3142 AC2 / #3209: mark stolen then revoke under one lock,
        // then clear fiber + hold mid (happens-before resume consume).
        // Issue #3799: sample live fiber, then outermost Guard capture —
        // never pass fiber_id=0 under Restricted+MT when a fiber / Guard
        // exists (registry fail-closes residual true off-fiber).
        std::uint32_t fid = static_cast<std::uint32_t>(aura_fiber_current_id());
        if (fid == 0) {
            if (auto* g = MutationBoundaryGuard::this_fiber_outermost())
                fid = static_cast<std::uint32_t>(g->captured_fiber_id());
        }
        auto& reg = ::aura::core::capability::g_capability_registry();
        std::scoped_lock<std::mutex> lock(reg.mtx);
        (void)reg.mark_session_bound_stolen_locked(capability_tenant_id_, mid, fid);
        (void)::aura::core::capability::revoke_session_grants_on_steal_or_abort_locked(
            mid, /*steal=*/false, fid);
        aura::serve::clear_current_fiber_session_mid();
        if (aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) ==
            mid) {
            aura::compiler::g_mutation_hold_live_session_mid.store(0, std::memory_order_release);
        }
    }
    // Issue #4278: string caps are not registry rows. Retire after the
    // registry lock drops so an abort that never reaches Guard dtor
    // cannot leave compile / compile-dirty / compile-deopt live. A later
    // dtor retire of the same mid is a no-op.
    retire_session_string_caps(mid);
}
// Issue #2932: hold-budget overtime forced outermost fail-closed at a
// cooperative safepoint edge (Fiber::check_gc_safepoint / yield).
// Issue #2999: outermost Guard dtor is the *exit* half if this edge
// never ran. In-body still needs this ABI + force-safepoint to *enter*
// dtor. Issue #3071 bounds the remaining window (scheduler poll +
// re-arm; no preemptive unlock).
//
// Under production / AURA_MUTATION_HOLD_BUDGET_HARD=1, when the holder
// fiber has pending_hold_budget_cancel_ (set by #2726 force-degrade +
// paired force-safepoint), consume the flag once and force-release the
// outermost hold (#3825 / same as #3254 inbody path) so workspace_mtx_ +
// MutationHold unlock immediately — not wait for Guard dtor — even if
// the body is a non-yielding tight loop that never reaches Phase-5 on
// its own. mark_failed alone left held==true until lexical end.
//
// Soft / sandbox=off: returns 0 without consume (metric-only unless hard
// env). Nested guards never independently force-fail (outermost success
// flag only; mark_outermost_mutation_failed is outermost-scoped).
//
// Returns 1 when fail-closed fired, 0 otherwise. Happy path (flag unset):
// one peek load inside the caller + early out here after reject_enabled
// and depth checks.
//
// Issue #3694: process-wide held + get_query_evaluator TLS-fallback could
// let an eventfd-woken non-holder flip the holder's success flag while
// unique_lock stayed with the owner. This-fiber stack depth is SSOT;
// force-release only on g_tls_outermost_guard. Do not call
// mark_outermost_mutation_failed via the process query Evaluator here.
//
// Issue #3825: call force_release_hold_budget_inbody() (unlock + depth0 +
// release_mutation_hold_defer + mark_failed) instead of mark_failed-only
// so steal/GC observers see held==false before Guard lexical end.
extern "C" int aura_evaluator_try_hold_budget_fail_closed_at_safepoint() noexcept {
    using namespace aura::compiler;
    auto* cur = aura::serve::g_current_fiber;
    if (!cur)
        return 0;
    // AC2 / #3694 AC4: Soft / sandbox=off metric-only unless hard env.
    if (!mutation_hold_budget_reject_enabled())
        return 0;
    // Issue #3694: this-fiber stack SSOT. Ignore process-held here
    // (that signal is push-defer / eventfd-wake, not "this fiber owns Guard").
    if (aura_evaluator_mutation_boundary_depth() == 0)
        return 0;
    // One-shot consume (same CAS as Phase-5). If Phase-5 already consumed,
    // this is a no-op (return 0).
    if (!cur->consume_hold_budget_cancel())
        return 0;
    // Outermost-only: this fiber's TLS Guard. Nested never independently
    // force-fail. No TLS Guard → do not touch process query Evaluator.
    auto* g = Evaluator::MutationBoundaryGuard::this_fiber_outermost();
    if (!g)
        return 0;
    // Issue #3825: same as #3254 inbody — unlock now, not at Guard dtor.
    g->force_release_hold_budget_inbody();
    // Cooperative Phase-5 consume counter stays in sync for Agent health
    // (fired vs consumed). Distinct forced-fail-closed + forced-unlock
    // totals record that fail-closed at a safepoint edge released the
    // hold immediately (not voluntary Phase-5 / dtor-only).
    g_mutation_hold_budget_holder_degrade_cross_fiber_cancel_consumed_total.fetch_add(
        1, std::memory_order_relaxed);
    g_mutation_hold_budget_forced_fail_closed_total.fetch_add(1, std::memory_order_relaxed);
    g_mutation_hold_budget_forced_unlock_total.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
// Issue #3988: production opcode-stride poll for JIT Jump / IR interpreter
// / native dispatch. Honors is_force_safepoint_requested the same way
// Fiber::check_gc_safepoint does, then force_release_hold_budget_inbody
// (existing ABI). Soft/Off: one reject_enabled load, return 0. Happy
// path (no force-safepoint / cancel / urgent): a few peeks, no unlock.
// Issue #4032: host eval_flat / lockless mutate bodies also call this
// helper (expand poll edges under outermost Guard). Exotic C++ bodies
// that never hit any poll edge remain unsupported — Ready sticky / join
// Reclaimed; no second unlock / no foreign unlock.
extern "C" int aura_mutation_hold_poll_host_thread() noexcept;
extern "C" void aura_jit_string_gc_poll() noexcept __attribute__((weak));
extern "C" void aura_tw_safepoint() noexcept __attribute__((weak));
// Issue #6215: JIT-native-only safepoint face (Jump / self-call back-edges).
// Kept separate from the hold-budget poll: native dispatch and IR call that
// poll while holding the closure-table/workspace read locks, where parking
// or a collection would stall a writer. At a JIT back-edge every tagged slot
// is mirrored in the frame roots, so both the STW park and the #6013 string
// pool GC poll are safe here.
extern "C" void aura_jit_safepoint_poll() noexcept {
    if (aura_tw_safepoint != nullptr)
        aura_tw_safepoint();
    if (aura_jit_string_gc_poll != nullptr)
        aura_jit_string_gc_poll();
}
extern "C" int aura_jit_poll_hold_budget_safepoint() noexcept {
    using namespace aura::compiler;
    if (!mutation_hold_budget_reject_enabled())
        return 0;
    auto* cur = aura::serve::g_current_fiber;
    // Issue #5274: CLI thread-fibers and the host have no g_current_fiber.
    // The old early return left a hold past budget with nobody to cancel.
    if (!cur)
        return aura_mutation_hold_poll_host_thread();
    if (!cur->is_force_safepoint_requested() && !cur->peek_hold_budget_cancel() &&
        !cur->peek_urgent_inbody_poll())
        return 0;
    const bool held = aura_evaluator_mutation_boundary_depth() > 0;
    aura::serve::Fiber::check_gc_safepoint();
    return (held && aura_evaluator_mutation_boundary_depth() == 0) ? 1 : 0;
}
// Issue #2720: P0 holder-degrade path (#2701 residual). #2701 only rejected
// new admits when live longest outermost hold exceeded budget — the holder
// itself kept owning workspace_mtx_ exclusive + GcDeferReason::MutationHold,
// starving work-stealing and GC while only future mutates were refused.
// #2720 force-degrades the recorded holder fiber when production (or
// AURA_MUTATION_HOLD_BUDGET_HARD=1) and live hold > budget. Bumps the
// holder-degrade counters (total + same/cross fiber split) + invokes
// cooperative cancel on the holder when admitter and holder are the same
// fiber (g_current_fiber->id() == fiber_id). Cross-fiber cancel needs a
// per-fiber pending-cancel map polled at safepoints (follow-up — #2720
// ships the surface + same-fiber path; cross-fiber wire is a separate
// issue).
//
// Pre-conditions: caller (MutationBoundaryGuard::try_acquire) has already
// confirmed over_budget AND mutation_hold_budget_reject_enabled() AND
// snap.fiber_id != 0. This function does the holder-side cancel + bump
// counters; the caller still rejects *this* admit (existing #2701 path).
extern "C" void aura_evaluator_force_degrade_outermost_holder(std::uint64_t fiber_id) noexcept {
    if (fiber_id == 0)
        return; // no live holder recorded
    using namespace aura::compiler;
    // Bump total counter first (always — even cross-fiber case counts the
    // attempt so dashboards can attribute "we tried to degrade a holder").
    g_mutation_hold_budget_holder_degrade_total.fetch_add(1, std::memory_order_relaxed);
    // Same-fiber path: g_current_fiber is the holder. Cancel + mark
    // outermost failed → Guard exits with failure, MutationHold releases,
    // steal/GC can progress.
    if (aura::serve::g_current_fiber && aura::serve::g_current_fiber->id() == fiber_id) {
        g_mutation_hold_budget_holder_degrade_same_fiber_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        aura::serve::g_current_fiber->request_cancel();
        if (auto* ev = Evaluator::get_query_evaluator())
            ev->mark_outermost_mutation_failed();
        return;
    }
    // Cross-fiber path: bump cross_fiber counter + Issue #2726 close
    // the residual — set the per-Fiber pending-cancel flag on the
    // recorded holder via registry lookup. The holder observes the flag
    // at outermost MutationBoundaryGuard Phase-5 exit (and at
    // safepoints) and exits the Guard with failure, releasing the
    // workspace_mtx_ exclusive + GcDeferReason::MutationHold.
    //
    // AC2: only set the flag when production/hard-env is active (Soft /
    // sandbox=off → counter-only, no flag set). The caller (try_acquire
    // / try_acquire_for_region in evaluator_mutation_boundary.cpp)
    // already gates via mutation_hold_budget_reject_enabled() before
    // calling this ABI; the defensive check below is for cases where
    // the ABI is called from a different entry point.
    //
    // fired != consumed is observable under Fiber lifetime races:
    // cross_fiber_cancel_fired_total advances when we successfully set
    // the flag; cross_fiber_cancel_consumed_total advances when the
    // holder actually exits the Guard. Divergence = holder gone or
    // flag lost under crash (Agent health signal — see mutation_
    // hold_budget.h for the additive counters).
    g_mutation_hold_budget_holder_degrade_cross_fiber_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2932: aura_fiber_request_hold_budget_cancel pairs the
    // pending-cancel flag with request_force_safepoint so the holder
    // hits check_gc_safepoint / yield and force-fails closed even under
    // a non-yielding body. Soft: reject_enabled gate → no flag, no force.
    if (mutation_hold_budget_reject_enabled() &&
        aura_fiber_request_hold_budget_cancel(fiber_id) != 0) {
        g_mutation_hold_budget_holder_degrade_cross_fiber_cancel_fired_total.fetch_add(
            1, std::memory_order_relaxed);
        // Issue #3223: nudge the victim worker to run the same inbody
        // poll / force-release as same-fiber. Does not unlock here.
        (void)aura_fiber_request_urgent_inbody_poll(fiber_id);
    }
    // Issue #3048: revoke holder session grants at force-degrade so a
    // body that never reaches Guard dtor / safepoint cannot leave
    // session_bound residual. Fiber-local first; hold snapshot fallback
    // if the holder has already left the registry. Soft/empty live
    // residual is a zero-cost early-out inside the hook (AC4).
    {
        auto mid = aura_fiber_session_mid(fiber_id);
        if (mid == 0)
            mid = g_mutation_hold_live_session_mid.load(std::memory_order_acquire);
        if (mid != 0) {
            // Issue #3209: mark stolen for every tenant bound to mid
            // (tenant=0 used to no-op). Then revoke + clear victim mid.
            auto& reg = ::aura::core::capability::g_capability_registry();
            std::scoped_lock<std::mutex> lock(reg.mtx);
            (void)::aura::core::capability::revoke_session_grants_on_steal_or_abort_locked(
                mid, /*steal=*/false, static_cast<std::uint32_t>(fiber_id));
            if (aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) ==
                mid) {
                aura::compiler::g_mutation_hold_live_session_mid.store(0,
                                                                       std::memory_order_release);
            }
        }
        if (mid != 0)
            aura_fiber_clear_session_mid(fiber_id);
    }
}
// Issue #63723: clear all per-thread/process-wide Evaluator
// pointers that point at this dying instance. Without this,
// when the closure that owned this Evaluator returns, the
// worker thread's g_query_evaluator (thread_local) and
// g_scheduler_stats_evaluator (std::atomic) still point at
// the dead stack — and the next
// aura_evaluator_bump_mutation_steal_attempt() /
// Evaluator::bump_mutation_steal_violation_count() /
// aura_evaluator_resume_fiber_migration() path dereferences
// a use-after-return (verified by ASan:
// stack-use-after-return in bump_mutation_steal_attempt at
// evaluator.ixx:3130). This is what caused test_issue_226 to
// hang on t.join() — the worker's steal code called
// bump_mutation_steal_attempt on a dead Evaluator and
// crashed/hung inside the atomic fetch_add.
//
// Issue #1483 C1: dropped the stale aura_evaluator_bump_mutation_steal_violation()
// reference — that C API never existed; only the C++
// bump_mutation_steal_violation_count() method (no C wrapper)
// is the canonical violation path. Verified via audit: the
// extern "C" block at L959+ has no aura_evaluator_bump_mutation_steal_violation.
// The bump_mutation_steal_attempt / bump_mutation_steal_violation_count /
// aura_evaluator_resume_fiber_migration trio is the actual
// use-after-return surface.
//
// Use CAS for the atomic so we don't clobber a freshly-stored
// pointer from a different CompilerService that was constructed
// after this Evaluator's ~Evaluator started running.
void Evaluator::unbind_query_evaluator() noexcept {
    if (g_query_evaluator == this)
        g_query_evaluator = nullptr;
    Evaluator* expected = this;
    g_scheduler_stats_evaluator.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel, std::memory_order_acquire);
}
void Evaluator::unbind_yield_hook_evaluator() {
    // Issue #1403/#6197: remove from the running fiber's context stack.
    // A stolen fiber finds its own binding on the new worker; an absent
    // entry is an idempotent no-op (RAII defensive semantics).
    (void)yield_hook_stack().erase(static_cast<void*>(this));
}
// Issue #1403 + #285/#6197: getter returns top of the running fiber's
// context stack (or nullptr if empty).
Evaluator* Evaluator::yield_hook_evaluator() noexcept {
    return static_cast<Evaluator*>(yield_hook_stack().top());
}
void Evaluator::yield_mutation_boundary() {
    // Issue #6046: the mutate primitives call this hook while their
    // MutationBoundaryGuard already holds the non-recursive Mutate/Workspace
    // locks. Yielding to another fiber on the same scheduler thread lets that
    // fiber re-enter invalidate_function() and hit EDEADLK. Skip the yield
    // while a boundary is held, matching try_safe_yield_at_boundary().
    if (mutation_boundary_held() || mutation_boundary_depth() > 0 ||
        any_active_mutation_boundary()) {
        safe_yield_skipped_held_total_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Issue #1146: per-fiber exception-state telemetry on yield/mutation boundary.
    bump_per_fiber_ex_state();
    if (aura::messaging::g_fiber_yield_mutation_boundary) {
        aura::messaging::g_fiber_yield_mutation_boundary();
        bump_per_fiber_ex_state_hit();
        bump_per_fiber_ex_state_savings();
    }
}
// Issue #1504 / #1635: Agent-facing first-class safe yield (ast:yield-at-boundary).
// Never yields while a MutationBoundaryGuard holds workspace_mtx_ (#362 deadlock).
// When depth==0 / not held: cooperative yield with YieldReason::MutationBoundary
// so multi-Agent orchestration can interleave; GC request_gc_safepoint also
// defers when depth>0 (wired contract).
// Returns: 0 = yielded / safe no-fiber, 1 = skipped-held.
int Evaluator::try_safe_yield_at_boundary(std::int64_t timeout_ms) noexcept {
    (void)timeout_ms; // reserved: future preemptive soft deadline
    const std::size_t depth = mutation_boundary_depth();
    const bool held = mutation_boundary_held() || any_active_mutation_boundary();
    if (depth > 0 || held) {
        safe_yield_skipped_held_total_.fetch_add(1, std::memory_order_relaxed);
        return 1; // skipped-held
    }
    // Safe point: prefer mutation-boundary yield reason when hook present.
    if (aura::messaging::g_fiber_yield_mutation_boundary) {
        aura::messaging::g_fiber_yield_mutation_boundary();
        // Hook no-ops when no fiber is current (test path).
        if (aura::serve::g_current_fiber) {
            safe_yield_ok_total_.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        safe_yield_no_fiber_total_.fetch_add(1, std::memory_order_relaxed);
        return 0; // safe no-op
    }
    if (aura::messaging::g_fiber_yield) {
        aura::messaging::g_fiber_yield();
        if (aura::serve::g_current_fiber) {
            safe_yield_ok_total_.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        safe_yield_no_fiber_total_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    // No fiber scheduler wired (unit tests / stdin): still a safe point.
    safe_yield_no_fiber_total_.fetch_add(1, std::memory_order_relaxed);
    return 0;
}
int Evaluator::mutation_boundary_depth_slot_value(std::uint64_t fiber_id) const noexcept {
    (void)fiber_id; // #3552: signature carries fiber_id; SSOT path below is
    // unchanged (boundary_depth_ssot resolves on-fiber via fiber stack,
    // off-fiber via TLS slot keyed on (instance_id, fiber_id) at ctor).
    // Issue #3384: route through SSOT. After steal, thief TLS slot != victim
    // TLS slot — returns fiber stack size on fiber, TLS slot value off fiber
    // (main-thread fallback).
    return boundary_ssot_detail::boundary_depth_ssot(const_cast<Evaluator*>(this));
}
// ═════════════════════════════════════════════════════════════════════════
// Issue #285: install the flush_mutation_boundary hook into the
// messaging bridge. The hook runs on the fiber thread (set/cleared
// at the outermost guard). The static-init pattern matches
// g_fiber_yield_mutation_boundary above.
//
// Bridge-callable trampoline (file-local): wraps the thread-local
// `g_yield_hook_stack` (top-of-stack via `yield_hook_evaluator()` getter) so Fiber::yield can
// invoke the flush without needing the module include.
namespace {
    void flush_mutation_boundary_trampoline() {
        if (aura::compiler::Evaluator::yield_hook_evaluator())
            aura::compiler::Evaluator::yield_hook_evaluator()->flush_mutation_boundary();
    }
    // Issue #354: "yield while holding a mutation
    // boundary" check trampoline. Returns true when an
    // outermost MutationBoundaryGuard is currently
    // alive. Used by Fiber::yield to detect a
    // programmer error (yielding inside a mutate:*
    // primitive body).
    bool mutation_boundary_held_trampoline() {
        // This-fiber check: mutation_boundary_held_ is Evaluator-wide (true
        // while ANY fiber owns an outermost Guard). Reporting it to peer
        // fibers made depth-0 peers refuse to yield/park on channels while
        // an unrelated fiber mutated, turning channel waits into OS-worker
        // host waits and wedging the server under concurrency.
        // Issue #4721: the soft orch agent-body frame is depth>0 for
        // steal/GC visibility but holds no workspace/rollback state; it must
        // not block the #4853/#4862/#4897 explicit yields inside agent
        // bodies. Only a real (non-soft) frame on THIS fiber is held.
        return aura_evaluator_mutation_boundary_this_fiber_real() != 0;
    }
} // anonymous namespace
// Static initializer: register the trampoline at module load.
// Runs once per process; safe under serve-async / standalone.
namespace {
    struct FlushHookRegistrar {
        FlushHookRegistrar() noexcept { // #4936
            aura::messaging::g_flush_mutation_boundary = &flush_mutation_boundary_trampoline;
            // Issue #354: register the
            // mutation-boundary-held check trampoline.
            aura::messaging::g_mutation_boundary_held = &mutation_boundary_held_trampoline;
        }
    };
    const FlushHookRegistrar g_flush_hook_registrar{};
} // anonymous namespace
// ═════════════════════════════════════════════════════════════════════════
// Issue #285: flush_mutation_boundary.
//
// Ensures per-fiber mutation state is consistent at the exact yield
// point. The implementation has three responsibilities:
//
//   1. Touch the active mutation stack (per-fiber when in a fiber,
//      thread-local otherwise) so any std::vector resizes / lazy
//      allocations are committed before the yield.
//   2. Issue a release barrier on defuse_version_ so other threads
//      can observe the current version on their next acquire.
//   3. No-op when not in a mutation boundary (the stack is empty
//      AND version is at its quiescent value — we conservatively
//      always touch the stack but only emit the barrier when the
//      stack is non-empty, since an empty stack means no
//      boundary is active).
namespace {
    // Issue #4682 step 1: consume the rebind cone cover at the outermost flush.
    // Covered iff the only AST mutations since the previous outermost flush on
    // this flat are rebinds that already dirtied their define + caller cone
    // (one contiguous mutation-log range). Always advances the flush anchor.
    bool consume_cone_cover(Evaluator& ev) {
        auto* flat = ev.workspace_flat();
        const bool cover_valid = ev.cone_cover_valid.exchange(false);
        const std::uint64_t log_now = flat ? flat->mutation_log_size() : 0;
        const bool same_flat =
            ev.cone_flush_flat.load(std::memory_order_relaxed) == static_cast<const void*>(flat);
        const std::uint64_t last_flush = ev.cone_flush_log.load(std::memory_order_relaxed);
        ev.cone_flush_flat.store(static_cast<const void*>(flat), std::memory_order_relaxed);
        ev.cone_flush_log.store(log_now, std::memory_order_relaxed);
        return cover_valid && same_flat && flat &&
               ev.cone_cover_begin.load(std::memory_order_relaxed) == last_flush &&
               ev.cone_cover_end.load(std::memory_order_relaxed) == log_now;
    }
    // Counts a skipped #1274 mark-all; returns `covered`.
    bool cone_skip(Evaluator& ev, bool covered) {
        if (covered)
            ev.cone_cover_skip_count.fetch_add(1, std::memory_order_relaxed);
        return covered;
    }
} // namespace
void Evaluator::flush_mutation_boundary() {
    // (1) Touch the active mutation stack so any pending mutations
    // to the stack itself (push/pop, lazy allocation) are visible.
    // Using const-ref ensures no copy / no resize.
    auto& stack = active_mutation_stack();
    if (stack.empty()) {
        return; // not in a mutation boundary; nothing to flush
    }
    // Issue #1487: resource-quota liveness on flush. Rejection is
    // try_acquire's job (typed AuraError); mid-boundary flush must not
    // abort a half-committed transaction. We only re-sample the check
    // counter so agents observe flush activity under quota policy.
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->resource_quota_checks_total.fetch_add(1, std::memory_order_relaxed);
    // (2) Release barrier on defuse_version_ so other threads see
    // the current version on their next acquire.
    defuse_version_.fetch_add(0, std::memory_order_release);
    // Issue #3261 / #1268: outermost-only. Depth is TLS / per-fiber,
    // sampled once. Do not re-read depth in the if.
    const auto depth = stack.size();
    const bool outermost_active =
        depth == 1 || (depth == 0 && !mutation_boundary_held_.load(std::memory_order_acquire));
    if (outermost_active) {
        if (pending_panic_checkpoint()) {
            bump_panic_checkpoint_transfer_count();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
                m->panic_checkpoint_flush_outermost.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #1274: outermost flush invalidates IR after an AST edit.
        if (mark_all_defines_dirty_fn_) {
            // Issue #4357: one-line Soft rebind already stamped this define.
            // Issue #3918: heap guards leave the bit false. Yield still has
            // the real checkpoint; the exit fence uses the bit.
            const bool covered = consume_cone_cover(*this); // #4682
            if (!rebind_light_path()) {
                bool ast_mutated = outermost_ast_mutated_.load(std::memory_order_relaxed);
                if (!stack.back().exit_fence && workspace_flat_) {
                    const auto& frame = stack.back();
                    ast_mutated = frame.lightweight ||
                                  workspace_flat_->mutation_log_size() > frame.mutation_log_size;
                }
                if (ast_mutated && !cone_skip(*this, covered))
                    mark_all_defines_dirty_fn_();
            }
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
                m->dirty_propagation_to_ir_count.fetch_add(1, std::memory_order_relaxed);
                m->epoch_bump_for_macro.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // Issue #1908 / #3260 / #3261: outermost Guard exit enforced hygiene
        // boundary. Dual-write file-level C-API. Hoisted off
        // mark_all_defines_dirty_fn_ / compiler_metrics_ so an unwired
        // dirty-propagation pointer cannot silently drop the event.
        bump_hygiene_violation_prevented_on_boundary_total();
        aura_bump_hygiene_violation_prevented_on_boundary_total(1);
        // Issue #1272: structured observability sample on flush.
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
            m->runtime_obs_mutation_boundary_flush_samples.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
// ═════════════════════════════════════════════════════════════════════════
// Issue #453: Panic Checkpoint lifecycle hooks across fiber migration.
//
// Three bridge trampolines. All three are file-local and use the
// thread-local `g_yield_hook_stack` (read top-of-stack via `yield_hook_evaluator()` getter, set by
// the outermost active MutationBoundaryGuard via bind_yield_hook_evaluator) to find the active
// evaluator. When no guard is active, the evaluator is null and each trampoline is a no-op (the
// bridge hooks are nullable; Fiber::yield/resume treat null as "skip").
//
// Why file-local + trampoline: matches the existing pattern from
// #285 (g_flush_mutation_boundary). The bridge is non-module
// (messaging_bridge.h is a plain header), so the static-init
// registrar wires the function pointer at module load.
namespace {
    // (1) g_pending_panic_checkpoint: true if the active outermost
    // guard captured a checkpoint. Reads thread-local evaluator
    // pointer (set by bind_yield_hook_evaluator). Returns false
    // when no guard is active.
    bool pending_panic_checkpoint_trampoline() {
        auto* ev = Evaluator::yield_hook_evaluator();
        return ev ? ev->pending_panic_checkpoint() : false;
    }
    // (2) g_transfer_panic_checkpoint: Issue #1580 routes through
    // transfer_and_revalidate_panic_checkpoint (transfer + dual-epoch
    // revalidate + yield restamp). Called by Fiber::resume() after
    // swapcontext return. No-op when no pending checkpoint.
    void transfer_panic_checkpoint_trampoline() {
        auto* ev = Evaluator::yield_hook_evaluator();
        if (!ev)
            return;
        (void)ev->transfer_and_revalidate_panic_checkpoint(Evaluator::g_current_fiber_void);
    }
    // (3) g_block_gc_for_pending_checkpoint: Issue #1489 / #651 / #1581.
    // Called by Fiber::yield(MutationBoundary) when a pending
    // PanicCheckpoint exists. Arms process-wide GC defer (if not
    // already armed by save), sends scheduler-facing defer signal
    // (fiber id + checkpoint epoch), bumps metrics, so
    // GCCollector::request/collect and compact_sweep skip destructive
    // reclaim until commit/restore.
    void block_gc_for_pending_checkpoint_trampoline() {
        auto* ev = Evaluator::yield_hook_evaluator();
        if (!ev)
            return;
        if (!ev->pending_panic_checkpoint())
            return;
        // Ensure defer is armed for the recovery window (save usually
        // arms first; yield re-arms only if save path was skipped).
        ev->arm_gc_defer_for_pending_panic();
        ev->bump_gc_blocked_by_pending_panic();
        // Issue #1581: explicit scheduler defer signal with provenance.
        std::uint64_t fiber_id = 0;
        if (Evaluator::g_current_fiber_void != nullptr) {
            auto* fiber = static_cast<aura::serve::Fiber*>(Evaluator::g_current_fiber_void);
            fiber_id = fiber->id();
        }
        const std::uint64_t checkpoint_epoch = ev->current_bridge_epoch();
        aura::gc_hooks::send_defer_gc_signal(fiber_id, checkpoint_epoch);
        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
            m->gc_panic_pending_deferral_total.fetch_add(1, std::memory_order_relaxed);
    }
    struct PanicCheckpointRegistrar {
        PanicCheckpointRegistrar() noexcept { // #4936
            aura::messaging::g_pending_panic_checkpoint = &pending_panic_checkpoint_trampoline;
            aura::messaging::g_transfer_panic_checkpoint = &transfer_panic_checkpoint_trampoline;
            aura::messaging::g_block_gc_for_pending_checkpoint =
                &block_gc_for_pending_checkpoint_trampoline;
        }
    };
    const PanicCheckpointRegistrar g_panic_checkpoint_registrar{};
} // anonymous namespace
// Evaluator::pending_panic_checkpoint: returns true if the
// outermost active guard (tracked via thread-local
// `g_yield_hook_stack`) read via `yield_hook_evaluator()` getter has a captured checkpoint. Returns
// false when no guard is active.
bool Evaluator::pending_panic_checkpoint() const noexcept {
    // The bridge trampoline checks the same path; this is
    // the in-module entry point used by tests + future
    // scheduler hooks. The thread-local slot is set by
    // bind_yield_hook_evaluator (called by the guard ctor)
    // and cleared by unbind_yield_hook_evaluator (dtor).
    auto* active = Evaluator::yield_hook_evaluator();
    if (active != this)
        return false; // not the active evaluator
    // Walk the active mutation stack to find the outermost guard
    // and check its checkpoint state. The stack stores
    // YieldBoundaryCheckpoint records; the guard's
    // `had_panic_checkpoint_` is on the RAII object itself,
    // not on the stack record (the stack records are for
    // unwind / yield metadata, not guard state). So we
    // check via the bind hook: when bind_yield_hook_evaluator
    // was called, a guard is active. The "has checkpoint"
    // property is then inferred from the published #4717 liveness flag
    // (set by save_panic_checkpoint, release) — the string itself is owned
    // by the saving thread.
    return has_panic_checkpoint();
}
// Issue #438: C-linkage shim so fiber.h can call the
// per-thread mutation boundary depth without pulling in
// the Evaluator module (fiber.h is a low-level header
// included by tests that don't have the Evaluator
// module available).
extern "C" std::size_t aura_evaluator_mutation_boundary_depth() {
    return Evaluator::mutation_boundary_depth();
}
// Build-infra fix: macro_expansion.cpp (module TU) holds only a
// forward declaration of Evaluator — its `import aura.compiler.evaluator_pure`
// intentionally keeps the full Evaluator type out of scope. The
// `capability_tenant_id()` call site at #3378 was previously a direct
// static_cast<Evaluator*>(ev)->method() which gcc 26 rejects as
// `invalid use of incomplete type`. Route through this C bridge so
// the macro TU stays Evaluator-free in its import set. Definition
// lives here (alongside the other Evaluator->method bridges) where
// the full Evaluator class is in scope.
extern "C" std::uint16_t aura_evaluator_capability_tenant_id_for_macro(void* ev) noexcept {
    if (ev == nullptr)
        return 0;
    return static_cast<std::uint16_t>(
        static_cast<aura::compiler::Evaluator*>(ev)->capability_tenant_id());
}
// Issue #2849: process-wide count of Evaluators with outermost
// MutationBoundaryGuard live. yield_hook_evaluator() is thread-local
// (#1403 stack) so cross-thread observers (mailbox push/fanout on other
// fibers, steal safety) cannot see per-Evaluator mutation_boundary_held_
// via TLS alone. Outermost Guard enter/exit bumps this count (paired
// with mutation_boundary_held_.store true/false). Mailbox mid-mutation
// delivery gate (#2680/#2849) reads this so concurrent senders always
// observe held under a live Guard — production fail-closed, never
// mid-mutation enqueue.
namespace {
    std::atomic<std::uint32_t> g_process_mutation_boundary_held_count{0};
    // Issue #2956: outermost Guard / soft-boundary post-publish mirror canary.
    // Soft (metric-only) vs production/Hard (hard canary + optional mark-failed).
    std::atomic<std::uint64_t> g_mutation_mirror_inconsistency_hard_total{0};
    std::atomic<std::uint64_t> g_mutation_mirror_inconsistency_soft_total{0};
} // namespace
extern "C" void aura_process_mutation_boundary_held_enter() noexcept {
    g_process_mutation_boundary_held_count.fetch_add(1, std::memory_order_release);
}
extern "C" void aura_process_mutation_boundary_held_exit() noexcept {
    auto cur = g_process_mutation_boundary_held_count.load(std::memory_order_relaxed);
    while (cur > 0 && !g_process_mutation_boundary_held_count.compare_exchange_weak(
                          cur, cur - 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}
extern "C" std::uint32_t aura_process_mutation_boundary_held_count() noexcept {
    return g_process_mutation_boundary_held_count.load(std::memory_order_acquire);
}
extern "C" std::uint64_t aura_mutation_mirror_inconsistency_hard_total() noexcept {
    return g_mutation_mirror_inconsistency_hard_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_mutation_mirror_inconsistency_soft_total() noexcept {
    return g_mutation_mirror_inconsistency_soft_total.load(std::memory_order_relaxed);
}
// Issue #2956: post-publish held/depth/process-held canary.
// Call only at outermost Guard enter/exit and soft orch publish sites.
// Happy path: one mutation_safety_snapshot sample (+ optional process count).
// Nested Guard must pass is_active=0 (no canary cost).
// Soft: metric-only soft_total. Production/Hard: hard_total + mark-failed
// under hard policy (AURA_STEAL_SNAPSHOT_HARD_ABORT still aborts).
// Steal path keeps independent snapshot check (defense in depth — AC4).
extern "C" int aura_mutation_boundary_assert_mirrors_consistent(int is_active, int expect_held,
                                                                int check_process) noexcept {
    if (is_active == 0)
        return 1; // AC2: nested Guard — no canary
    auto* fib = aura::serve::g_current_fiber;
    if (fib == nullptr)
        return 1; // host / no fiber — publish was also no-op
    const auto snap = fib->mutation_safety_snapshot();
    bool bad = fib->mutation_safety_snapshot_inconsistent(snap);
    // held must match the post-publish expectation (enter=true, exit=false).
    if (static_cast<bool>(expect_held) != snap.held)
        bad = true;
    // Exit publish with residual stack depth is a tear (held false but
    // mutation_stack still non-empty). Enter may publish held before stack
    // push (depth==0 + held=true is documented-ok — #2184).
    // Issue #4089/#6250: an orch soft-boundary window may remain on the
    // stack below a type-authority outermost Guard; those soft frames are
    // not a held mutation (mailbox uses real_depth), so exempt them.
    if (expect_held == 0 && snap.depth > 0 && !fib->orch_agent_boundary_active())
        bad = true;
    // Full Guard path: process-wide held must be live after enter publish.
    // Exit does not require process count == 0 (other evaluators may hold).
    if (check_process != 0 && expect_held != 0) {
        if (g_process_mutation_boundary_held_count.load(std::memory_order_acquire) == 0)
            bad = true;
    }
    if (!bad)
        return 1;
    // Soft metric-only vs production hard canary (reuse steal snapshot mode).
    if (aura::serve::is_steal_snapshot_hard_mode()) {
        g_mutation_mirror_inconsistency_hard_total.fetch_add(1, std::memory_order_relaxed);
        // Optional mark-failed: prefer failure path over silent long-held (AC1).
        aura_evaluator_mark_outermost_mutation_failed();
        if (aura::serve::is_steal_snapshot_hard_abort()) {
            std::fprintf(stderr,
                         "FATAL: mutation mirror canary inconsistent "
                         "(AURA_STEAL_SNAPSHOT_HARD_ABORT=1, depth=%zu held=%d expect_held=%d)\n",
                         snap.depth, snap.held ? 1 : 0, expect_held);
            std::abort();
        }
    } else {
        g_mutation_mirror_inconsistency_soft_total.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}
// Issue #2114: C-linkage held flag for reemit handshake (bridge / HotUpdate
// registry without Evaluator module). True while outermost Guard is alive,
// including the #2090 dtor reemit window (held cleared after reemit).
// Issue #2849: also true when ANY Evaluator holds outermost Guard
// (process-wide count) so cross-thread mailbox delivery cannot observe
// mid-mutation state via TLS-only yield_hook miss.
extern "C" int aura_evaluator_mutation_boundary_held() {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (ev && ev->mutation_boundary_held())
        return 1;
    // Also treat non-zero depth-slot as held when yield hook unbound
    // mid-teardown (defensive).
    if (Evaluator::mutation_boundary_depth() > 0)
        return 1;
    // Issue #2849: process-wide held for cross-thread mailbox / steal.
    if (g_process_mutation_boundary_held_count.load(std::memory_order_acquire) > 0)
        return 1;
    return 0;
}
// Issue #4721: the orch agent-body window (#2118/#2515) is a soft frame on
// the per-fiber mutation stack: a steal-visibility mark with NO
// workspace_mtx_ hold and NO rollback checkpoint. `aura_evaluator_mutation_
// boundary_held()` above must keep reporting it as held (steal / GC /
// hot-update all rely on that), but the MESSAGING gates must not: with
// depth>0 from the soft window alone, every in-body recv returned empty
// (#2188 Policy A) and every in-body send returned Backpressure
// (#2849/#3613 sender gate), so an agent body could not use its own
// mailbox at all (#4721).
//
// The split below is the same "real vs soft" split #4089 already uses for
// the outermost type-authority, keyed on MutationCheckpoint::orch_soft_frame.
extern "C" std::size_t
aura_evaluator_mutation_stack_real_depth_from_ptr(void* mutation_stack_storage) noexcept {
    if (mutation_stack_storage == nullptr)
        return 0;
    using C = Evaluator::MutationCheckpoint;
    const auto* stack = static_cast<const std::vector<C>*>(mutation_stack_storage);
    std::size_t real = 0;
    for (const auto& cp : *stack) {
        if (!cp.orch_soft_frame)
            ++real;
    }
    return real;
}
// This-fiber truth: any REAL frame anywhere in this fiber's mutation stack.
// A real Guard nested above soft frames leaves real_depth >= 1, so the
// gates below keep their pre-#4721 behavior for genuine mutation windows
// (including a mutate:* dispatch inside an agent body).
extern "C" int aura_evaluator_mutation_boundary_this_fiber_real() noexcept {
    for (const auto& cp : Evaluator::active_mutation_stack_static()) {
        if (!cp.orch_soft_frame)
            return 1;
    }
    return 0;
}
// Non-local truth: outermost Guard flag on the shared Evaluator (any fiber,
// #2114) or the #2849 process-wide live-Guard count. Deliberately EXCLUDES
// this fiber's own depth so the soft orch window does not read as a
// boundary; a real Guard on this fiber is covered by this_fiber_real().
extern "C" int aura_evaluator_mutation_boundary_held_nonlocal() noexcept {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (ev && ev->mutation_boundary_held())
        return 1;
    if (g_process_mutation_boundary_held_count.load(std::memory_order_acquire) > 0)
        return 1;
    return 0;
}
// Issue #1518: wire arena auto live_compact soft-gate to mutation boundary.
// Static init once: first call from any TU that links fiber mutation.
namespace {
    struct ArenaBoundaryDepthWire {
        ArenaBoundaryDepthWire() noexcept { // #4936
            aura::ast::set_arena_mutation_boundary_depth_fn(
                +[]() noexcept -> std::size_t { return Evaluator::mutation_boundary_depth(); });
            // Issue #3739: auto-arm Moving restamp Densify (same site as
            // Phase-5 / compact-hook re_pin). Compact-hook re_pin no-ops
            // when workspace_flat() is null.
            aura::ast::set_arena_unified_restamp_densify_fn(+[](void* eval) noexcept {
                if (eval)
                    static_cast<Evaluator*>(eval)->unified_restamp_after_boundary(
                        Evaluator::UnifiedRestampSite::Densify);
            });
        }
    };
    const ArenaBoundaryDepthWire g_arena_boundary_depth_wire{};
} // namespace
// Issue #588: depth from a fiber's opaque mutation_stack_storage_.
extern "C" std::size_t aura_evaluator_mutation_stack_depth_from_ptr(void* mutation_stack_storage) {
    if (mutation_stack_storage == nullptr)
        return 0;
    using C = Evaluator::MutationCheckpoint;
    return static_cast<std::vector<C>*>(mutation_stack_storage)->size();
}
// Issue #2955: strong-identity marker for depth-from-ptr (production ABI).
extern "C" int aura_abi_strong_mutation_depth_from_ptr_v(void) noexcept {
    return 1;
}
// Issue #1992: C-linkage shims for the CAS-protected
// ensure_mutation_stack_ptr / ensure_yield_stack_ptr.
// Tests (tests/mutation/test_issue_1992.cpp) call these
// from concurrent threads on the same Fiber pointer to
// verify the fix for the plain-void* race on concurrent
// work-steal handoff: under contention exactly ONE
// allocation is published (others release their
// allocation back to the pool), not N. Without the
// CAS the previous plain read-then-write would last-
// writer-wins, leaking N-1 allocations and risking
// use-after-free across fibers.
extern "C" void* aura_fiber_ensure_mutation_stack(aura::serve::Fiber* fiber) {
    return fiber_stack_pool_detail::ensure_mutation_stack_ptr(fiber);
}
extern "C" void* aura_fiber_ensure_yield_stack(aura::serve::Fiber* fiber) {
    return fiber_stack_pool_detail::ensure_yield_stack_ptr(fiber);
}
void Evaluator::sync_per_fiber_mutation_stack(void* per_fiber_stack) noexcept {
    g_main_thread_stack.clear();
    g_main_thread_yield_checkpoints.clear();
    if (g_current_fiber_void == nullptr)
        return;
    auto* fiber = static_cast<aura::serve::Fiber*>(g_current_fiber_void);
    if (per_fiber_stack != nullptr)
        fiber->set_mutation_stack_ptr(per_fiber_stack);
    (void)fiber_stack_pool_detail::ensure_mutation_stack_ptr(fiber);
    // Issue #2184: republish held/defuse mirrors after resume stack bind so
    // steal samples see the fiber's true Guard state (not thief TLS).
    const auto depth = active_mutation_stack_static().size();
    auto* ev = yield_hook_evaluator();
    const bool held = (ev && ev->mutation_boundary_held()) || depth > 0;
    const auto defuse = ev ? ev->defuse_version() : 0;
    fiber->publish_mutation_safety_mirrors(depth, held, defuse);
}
// Test seam (#588): push/pop a synthetic checkpoint on the
// active (per-fiber) mutation stack for steal-safety tests.
extern "C" void aura_evaluator_bump_macro_expand_checkpoint_save() {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        ev = evaluator_for_scheduler_hooks();
    if (ev)
        ev->bump_macro_expand_checkpoint_save();
}
// Issue #3029: pass-limit refuse-partial — restore last panic/hygiene
// checkpoint so a half-expanded tree is not left observable.
extern "C" int aura_evaluator_try_restore_macro_expand_checkpoint(void) {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return 0;
    return ev->restore_panic_checkpoint() ? 1 : 0;
}
// Issue #3062: install / commit the same panic-checkpoint brick used by
// MutationBoundary so a top-level (no-boundary) production expand can
// refuse a half-expanded tree. Soft/Off never calls these.
// Issue #4101: expand_inner must not install a panic snapshot on the
// flat eval_flat is truncating. set-code restore reparses :workspace
// into a different FlatAST and detaches the caller.
extern "C" int aura_evaluator_expand_flat_is_workspace(const void* flat) noexcept {
    if (flat == nullptr)
        return 0;
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return 0;
    return (ev->workspace_flat() == flat || ev->current_flat() == flat) ? 1 : 0;
}
extern "C" int aura_evaluator_try_save_macro_expand_checkpoint(void) {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return 0;
    // Issue #4077: a live checkpoint belongs to whoever installed it
    // (MutationBoundaryGuard, or an earlier expand that still owns it).
    // Overwriting panic_safe_source_ here would let a later restore
    // set-code the Guard's pre-body source after the success audit.
    if (ev->has_panic_checkpoint())
        return 0;
    return ev->save_panic_checkpoint() ? 1 : 0;
}
extern "C" void aura_evaluator_commit_macro_expand_checkpoint(void) {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        ev = evaluator_for_scheduler_hooks();
    if (ev && ev->has_panic_checkpoint())
        ev->commit_panic_checkpoint();
}
// Issue #2810: resolve active Evaluator* for module-aware macro_expansion
// dual-write (yield hook → query TLS → scheduler process-wide). Returns
// nullptr when no Evaluator is wired (true module-unaware / early boot).
extern "C" void* aura_evaluator_resolve_current_for_macro(void) noexcept {
    if (auto* ev = Evaluator::yield_hook_evaluator())
        return ev;
    return evaluator_for_scheduler_hooks();
}
// Issue #3341: steal-abort mid-expand Agent reason on the mutate-hygiene
// reject surface. clone_macro_body cannot import Evaluator; this C ABI
// stamps last_mutate_error_ when an Evaluator is wired. No-op when none
// (module-unaware / early boot). Quiet expand path never calls this.
extern "C" void aura_evaluator_note_steal_abort_mid_expand(void) noexcept {
    auto* ev = static_cast<Evaluator*>(aura_evaluator_resolve_current_for_macro());
    if (!ev)
        return;
    ev->note_steal_abort_mid_expand();
}
extern "C" std::uint64_t aura_evaluator_capability_tenant_id(void* ev) noexcept {
    if (!ev)
        return 0;
    return static_cast<Evaluator*>(ev)->capability_tenant_id();
}
// Issue #2810: dual-write per-CompilerMetrics macro_provenance_repin_on_steal
// when an Evaluator is available. `ev_ptr` may be null — then resolve TLS /
// scheduler. Returns 1 if per-eval counter was bumped, 0 otherwise.
// Called from aura_macro_provenance_repin_on_steal (bridge) so clone_macro_body
// + any other bridge callers get per-Evaluator observability without importing
// the Evaluator C++20 module into aura_jit_bridge.cpp.
extern "C" int aura_evaluator_bump_macro_provenance_repin_on_steal(void* ev_ptr) noexcept {
    auto* ev = static_cast<Evaluator*>(ev_ptr);
    if (!ev) {
        ev = Evaluator::yield_hook_evaluator();
        if (!ev)
            ev = evaluator_for_scheduler_hooks();
    }
    if (!ev)
        return 0;
    ev->bump_macro_provenance_repin_on_steal_total();
    return 1;
}
extern "C" void aura_evaluator_test_push_mutation_checkpoint() {
    Evaluator::active_mutation_stack_static().push_back({0, 0});
    // Issue #2184: publish fiber-local held/depth mirrors for steal snapshot.
    {
        const auto depth = Evaluator::active_mutation_stack_static().size();
        std::uint64_t defuse = 0;
        if (auto* ev = Evaluator::yield_hook_evaluator())
            defuse = ev->defuse_version();
        aura::serve::publish_current_fiber_mutation_safety(depth, depth > 0, defuse);
    }
}
extern "C" void aura_evaluator_test_pop_mutation_checkpoint() {
    auto& stack = Evaluator::active_mutation_stack_static();
    if (!stack.empty())
        stack.pop_back();
    // Issue #2184: refresh fiber-local mirrors after pop.
    {
        const auto depth = stack.size();
        std::uint64_t defuse = 0;
        if (auto* ev = Evaluator::yield_hook_evaluator())
            defuse = ev->defuse_version();
        aura::serve::publish_current_fiber_mutation_safety(depth, depth > 0, defuse);
    }
}
// Issue #439: C-linkage shims for GC safepoint
// coordination. Same rationale as
// aura_evaluator_mutation_boundary_depth above: the
// fiber.cpp / scheduler.cpp code calls these without
// pulling in the Evaluator module.
extern "C" int aura_evaluator_request_gc_safepoint() {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        return 0; // no evaluator → no guard
    return ev->request_gc_safepoint();
}
extern "C" void aura_evaluator_wait_for_safepoint(std::uint64_t timeout_ms) {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        return; // no evaluator → no wait
    ev->wait_for_safepoint(timeout_ms);
}
// Issue #485: bump evaluator counters when the scheduler
// defers a steal at MutationBoundary (inner guard active).
extern "C" void aura_evaluator_bump_steal_deferred_violation() {
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    ev->bump_mutation_steal_violation_count();
    ev->bump_boundary_violation_count();
    ev->bump_guard_panic_reflect_boundary_violation_prevented();
    // Issue #673: cross-module correlation — also bump the
    // "steal-deferred-during-mutation" correlation counter
    // so query:runtime-observability-correlated-stats reports it.
    ev->bump_runtime_observability_steal_deferred_correlated();
}
// Issue #500: log scheduler steal attempts in evaluator metrics.
extern "C" void aura_evaluator_bump_mutation_steal_attempt() {
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    ev->bump_mutation_steal_attempt();
    // Issue #673: baseline correlation counter — every steal
    // attempt bumped, so the primitive's denominator is the
    // global steal-attempt rate. Per-correlation counters
    // (deferred / ownership) are subsets of this.
    ev->bump_runtime_observability_steal_attempt_correlated();
}
// Issue #485: transfer mutation stack on Fiber::resume.
// Issue #1490 / #1558: transfer_mutation_stack_to_current_fiber runs
// refresh_stale_frames_after_steal + probe_and_repin_linear (dual-epoch
// + linear re-pin before the stolen fiber continues).
extern "C" void aura_evaluator_resume_fiber_migration() {
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    ev->transfer_mutation_stack_to_current_fiber();
    // Issue #6040: do not run opportunistic arena auto-compaction from the
    // Fiber::resume transition. Every worker enters this path under load and
    // piled onto ArenaGroup::auto_compact_with_safety()'s arenas lock while
    // other fibers held pins/safepoints, deadlocking the worker pool.
    // Compaction remains available at explicit boundary/GC points.
    ev->bump_concurrent_safety_gc_safepoint_during_steal();
    ev->bump_linear_postmutate_post_rollback_revalidate();
    // Issue #818: steal/resume auto-refresh of Workspace-active StableRefs.
    // Marks that migration completed with provenance-aware restamp hooks.
    ev->bump_stable_ref_steal_auto_refresh();
}
// Issue #2677: LayoutStamp resume check (C ABI strong def). Compares
// fiber-stored LayoutStamp against worker-side Evaluator::current_layout_stamp()
// and bumps both per-CompilerMetrics + Fiber::bump_layout_stamp_resume_mismatch
// on mismatch. Returns 0 = fresh (no mismatch), 1 = mismatch (already counted).
// The Hard/Soft cancel-or-continue decision lives in
// Fiber::check_and_enforce_resume_invariants (single call site) which
// reuses the existing #2346/#2372 path. Mirrors the per-CompilerMetrics
// layout_stamp_resume_mismatch_total counter.
//
// Shape: full 8-field layout_stamp_from_fiber_resume vs current_layout_stamp
// is_fully_fresh (already used by the steal_complete / post_join sites
// at L1739-1763 and L1871-1889). Strength: bumps per-CompilerMetrics +
// process-wide static; counters are observed-only here — the canonical
// Strong ABI path keeps a single run site (Fiber::resume) for the
// production Hard-fail decision.
extern "C" int aura_evaluator_check_resume_layout_stamp(void* fiber_ptr) noexcept {
    if (!fiber_ptr)
        return 0;
    auto* fiber = static_cast<aura::serve::Fiber*>(fiber_ptr);
    if (!fiber->has_resume_layout_stamp())
        return 0;
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return 0;
    const auto cur = ev->current_layout_stamp();
    const auto stored = layout_stamp_from_fiber_resume(*fiber);
    if (stored.is_fully_fresh(cur))
        return 0;
    // Mismatch — bump both per-CompilerMetrics + Fiber process-wide static.
    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
        m->layout_stamp_resume_mismatch_total.fetch_add(1, std::memory_order_relaxed);
        if (fiber->resume_shape_version() != cur.shape_version)
            m->shape_version_fence_reject_total.fetch_add(1, std::memory_order_relaxed);
        if (fiber->resume_ir_soa_generation() != cur.ir_soa_generation)
            m->ir_generation_fence_hit_total.fetch_add(1, std::memory_order_relaxed);
    }
    aura::serve::Fiber::bump_layout_stamp_resume_mismatch();
    return 1;
}
// Issue #1490 / #1580: post-yield / post-resume refresh (called from
// Fiber::resume after g_fiber_resume_validate_). Full closed loop:
// EnvFrame refresh (with fiber hints) + linear/StableNodeRef re-pin +
// panic checkpoint transfer/revalidate.
extern "C" void aura_evaluator_post_resume_refresh() {
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    // Issue #2194: mandatory post-steal resume refresh (unified helper).
    ev->refresh_after_fiber_migration(Evaluator::g_current_fiber_void);
}
// Issue #1580: transfer pending PanicCheckpoint across steal/resume and
// revalidate dual-epoch (defuse + bridge). Fiber-aware restamp of yield
// checkpoint top when fiber_void is non-null.
bool Evaluator::transfer_and_revalidate_panic_checkpoint(void* fiber_void) noexcept {
    if (!pending_panic_checkpoint())
        return false;
    bump_panic_checkpoint_transfer_count();
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
        m->panic_transfer_on_steal.fetch_add(1, std::memory_order_relaxed);
    void* fb_void = fiber_void != nullptr ? fiber_void : g_current_fiber_void;
    if (fb_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(fb_void);
        [[maybe_unused]] const bool yc_mismatch =
            fiber_stack_pool_detail::restamp_yield_checkpoint_top(this, fiber);
    }
    // Dual-epoch revalidation under acquire fence (consistent probe).
    aura::util::thread_fence(std::memory_order_acquire);
    const auto defuse_v = defuse_version_snapshot();
    const auto bridge_e = current_bridge_epoch();
    // Issue #3813: dual-track — C-bridge and table sampled independently.
    if (aura_aot_probe_checkpoint_version(defuse_v, bridge_e, aura_aot_func_table_epoch())) {
        aura_aot_record_deopt_on_steal();
        bump_concurrent_safety_aot_reload_at_guard();
    }
    bump_macro_hygiene_panic_restamp_from_workspace();
    // Issue #1908 / #3260: PanicCheckpoint transfer bound macro clone
    // provenance (panic restamp above already walked MacroIntroduced
    // nodes; bump the boundary-interaction counters so the transfer is
    // visible in (query:macro-provenance-stats) + file-level C-API).
    bump_macro_provenance_repin_on_steal_total();
    aura_bump_macro_provenance_repin_on_steal_total(1);
    bump_hygiene_violation_prevented_on_boundary_total();
    aura_bump_hygiene_violation_prevented_on_boundary_total(1);
    // Ensure pending panic still defers GC reclaim until commit/restore.
    arm_gc_defer_for_pending_panic();
    return true;
}
// Issue #1580 / #1592 / #1631 / #2194: full post-resume steal closed loop.
// Fiber::resume and fiber_resume_validate_impl mandate this on every resume.
// Implementation is refresh_after_fiber_migration (#2194 unified helper).
void Evaluator::complete_post_resume_steal_refresh(void* fiber_void) noexcept {
    refresh_after_fiber_migration(fiber_void);
}
// Issue #2194: unified fiber-migration refresh (steal/resume main path).
// Aligns post-steal state with outermost MutationBoundaryGuard exit:
//   1) clear orphan GC defer for previous host evaluator (peek yield CP)
//   2) refresh_stale_frames_after_steal (EnvFrame dual-epoch)
//   3) restamp pinned StableNodeRefs (generation-bound, idempotent)
//   4) linear probe + post-mutate enforce (only_if needed)
//   5) clear_resume_refresh_hints
// Called from Fiber::resume after g_fiber_sync_mutation_stack_ (via
// aura_evaluator_post_resume_refresh / fiber_resume_validate_impl).
// Guard dtor keeps its own restamp path; auto_restamp is generation-idempotent.
void Evaluator::refresh_after_fiber_migration(void* fiber_void) noexcept {
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        m->resume_forced_refresh_total.fetch_add(1, std::memory_order_relaxed);
        m->fiber_migration_refresh_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1879: orch/steal provenance enforcement on every resume.
        m->orch_fiber_steal_provenance_enforced_total.fetch_add(1, std::memory_order_relaxed);
        m->orch_stable_ref_auto_refresh_total.fetch_add(1, std::memory_order_relaxed);
    }
    // 1) Orphan GC defer clear — peek yield checkpoint (may already be
    // consumed by restore_post_yield_or_rollback; then this is a no-op).
    // Cross-evaluator mismatch (not only thread_migrated) — #2194 / #2086.
    {
        auto& ystack = active_yield_checkpoint_stack();
        if (!ystack.empty()) {
            const auto& cp = ystack.back();
            if (cp.evaluator_id != nullptr && cp.evaluator_id != static_cast<void*>(this)) {
                const auto cleared = aura::gc_hooks::clear_gc_defer_for_evaluator(cp.evaluator_id);
                if (cleared > 0) {
                    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
                        m->gc_defer_orphan_cleared_total.fetch_add(cleared,
                                                                   std::memory_order_relaxed);
                        m->fiber_migration_gc_defer_cleared_total.fetch_add(
                            cleared, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
    std::uint64_t hint_env = 0;
    std::uint64_t expected_epoch = 0;
    bool had_layout_mismatch = false;
    void* fb_void = fiber_void != nullptr ? fiber_void : g_current_fiber_void;
    if (fb_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(fb_void);
        hint_env = fiber->resume_env_hint();
        expected_epoch = fiber->resume_bridge_epoch_hint();
        // Issue #2250 / #2519: LayoutStamp fence — hard compare fiber-stored
        // stamp vs current via full 8-field operator== (core 6 + shape +
        // ir_soa_generation). Must not execute generation-behind AOT.
        if (fiber->has_resume_layout_stamp()) {
            const auto cur = current_layout_stamp();
            const auto stored = layout_stamp_from_fiber_resume(*fiber);
            // Issue #2519: is_fully_fresh / operator== — all 8 fields.
            const bool mismatch = !stored.is_fully_fresh(cur);
            if (mismatch) {
                had_layout_mismatch = true;
                if (auto* mm = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                    mm->layout_stamp_resume_mismatch_total.fetch_add(1, std::memory_order_relaxed);
                    // Issue #2255: dedicated shape_version fence counter
                    // (7th field of LayoutStamp). Bumps independently
                    // so dashboards can isolate shape-version drift
                    // from arena/defuse drift.
                    if (fiber->resume_shape_version() != cur.shape_version)
                        mm->shape_version_fence_reject_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    // Issue #2432: dedicated IR SoA generation fence counter.
                    if (fiber->resume_ir_soa_generation() != cur.ir_soa_generation)
                        mm->ir_generation_fence_hit_total.fetch_add(1, std::memory_order_relaxed);
                }
                // Issue #2677: also bump the process-wide Fiber static
                // counter so the primitive query surface can read the
                // global total without walking fibers. Mirrors the
                // per-CompilerMetrics bump above.
                aura::serve::Fiber::bump_layout_stamp_resume_mismatch();
                // Force dual-check (mark_invalid=true, only_if_moved=false).
                scan_live_closures_for_linear_captures(true, std::false_type{});
            }
        }
        // Clear the resume fence after consumption (one-shot).
        fiber->clear_resume_layout_stamp();
    }
    // Issue #5716: O(1) quiescent resume fast-path. When no linear ownership
    // state has ever been written (#4683), no resume hint or layout mismatch
    // occurred, and the 8-field LayoutStamp, bridge epoch, and workspace
    // pointer/size are all unchanged since this worker's last full post-resume
    // sweep on this Evaluator, zero closures, EnvFrames, or macro nodes can
    // have become stale. Preserve every O(1) counter bump and invariant check
    // while skipping the four O(N) full-heap scans (critical for 10k+ parked
    // IO fibers where scanning all closures/env-frames per resume made every
    // wake take O(N) ms).
    struct QuiescentResumeCache {
        const Evaluator* ev = nullptr;
        decltype(std::declval<const Evaluator&>().current_layout_stamp()) stamp{};
        std::uint64_t bridge = 0;
        const void* ws = nullptr;
        std::size_t ws_size = 0;
    };
    thread_local QuiescentResumeCache tls_qcache{};
    const auto cur_stamp = current_layout_stamp();
    const auto cur_bridge = current_bridge_epoch();
    const auto* cur_ws = workspace_flat();
    const std::size_t cur_ws_size = cur_ws ? cur_ws->size() : 0;
    const bool quiescent_fast_path =
        fb_void != nullptr && hint_env == 0 && expected_epoch == 0 && !had_layout_mismatch &&
        !linear_rt::state_ever_written() && !pending_panic_checkpoint() && tls_qcache.ev == this &&
        tls_qcache.bridge == cur_bridge && tls_qcache.ws == cur_ws &&
        tls_qcache.ws_size == cur_ws_size && tls_qcache.stamp.is_fully_fresh(cur_stamp);
    if (quiescent_fast_path) {
        post_steal_refresh_count_.fetch_add(1, std::memory_order_relaxed);
        sync_live_env_frame_refs_ownership();
        bump_macro_provenance_repin_on_steal_total();
        aura_bump_macro_provenance_repin_on_steal_total(1);
        bump_hygiene_violation_prevented_on_boundary_total();
        aura_bump_hygiene_violation_prevented_on_boundary_total(1);
        macro_refresh_invoke_count_.fetch_add(1, std::memory_order_relaxed);
        bump_linear_post_mutate_enforcement();
    } else {
        // 2) EnvFrame dual-epoch refresh under resume hints.
        const auto refreshed = refresh_stale_frames_after_steal(hint_env, expected_epoch);
        // Issue #2362: close EnvFrameRef ownership across fiber steal —
        // iterate production live set; OOB → drop, gen advanced → transfer_to
        // restamp. Empty set (Soft / no-hold) is free. Runs after dual-epoch
        // refresh so stamps compare against post-steal env_generation.
        sync_live_env_frame_refs_ownership();
        // 4a) Linear probe/repin (before pin restamp for ownership probes).
        probe_and_repin_linear_on_steal();
        // Issue #1908 / #3260: post-steal repin MacroIntroduced boundary
        // counters. Dual-write file-level C-API so both surfaces match.
        bump_macro_provenance_repin_on_steal_total();
        aura_bump_macro_provenance_repin_on_steal_total(1);
        bump_hygiene_violation_prevented_on_boundary_total();
        aura_bump_hygiene_violation_prevented_on_boundary_total(1);
        (void)refreshed;
        // 3) Issue #3019: unified restamp after steal (node gen → stable → pin).
        // Soft with no wrap/budget stays stable-only (no extra walk).
        (void)unified_restamp_after_boundary(UnifiedRestampSite::StealComplete);
        // Issue #1612: MacroIntroduced marker + provenance refresh on resume/steal.
        (void)refresh_stale_macro_frames(hint_env, expected_epoch);
        probe_and_repin_macro_provenance();
        // 4b) Linear ownership closed-loop (pairs with Guard-exit enforce).
        if (hint_env != 0 && hint_env != static_cast<std::uint64_t>(NULL_ENV_ID)) {
            (void)linear_post_mutate_enforce(static_cast<EnvId>(hint_env));
        } else if (refreshed > 0) {
            (void)linear_post_mutate_enforce_all();
        } else {
            bump_linear_post_mutate_enforcement();
        }
        if (fb_void != nullptr && !linear_rt::state_ever_written() && !had_layout_mismatch) {
            tls_qcache = QuiescentResumeCache{this, cur_stamp, cur_bridge, cur_ws, cur_ws_size};
        }
    }
    // Issue #2310 AC2: re-sample snapshot post-migration. If still
    // inconsistent after the migration refresh above → fail-closed
    // (defense in depth with the LayoutStamp 7-field fence earlier in
    // this function). Skipped when AURA_STEAL_SNAPSHOT_SOFT=1 (unit-
    // test mode); production default is the force-deopt path. The fiber
    // is dropped from the steal attempt (worker.cpp skips normal
    // enqueue) and the per-CompilerMetrics counter advances.
    if (!aura::serve::is_steal_snapshot_soft_mode()) {
        if (fb_void != nullptr) {
            auto* fiber = static_cast<aura::serve::Fiber*>(fb_void);
            const auto post_snap = fiber->mutation_safety_snapshot();
            if (fiber->mutation_safety_snapshot_inconsistent(post_snap)) {
                // Bump the observed-only mismatch counter (matches
                // worker.cpp try_steal_from path). force-deopt counter
                // bumped by the C ABI hook below.
                aura::serve::Fiber::bump_mutation_steal_snapshot_mismatch();
                aura_force_deopt_on_steal_snapshot_mismatch(fiber);
                // Force additional dual-check via scan_live_closures_for_
                // linear_captures (mark_invalid=true, only_if_moved=false).
                scan_live_closures_for_linear_captures(true, std::false_type{});
            }
        }
    }
    // Issue #3887: steal-complete does not sample module/defuse into
    // early-MustDeopt (aura_post_steal_aot_revalidate reserves those
    // axes). Call-time aura_is_jit_closure_fresh AND (C-bridge ∧ table
    // ∧ defuse) is the SSOT that refuses stale native after steal.
    if (pending_panic_checkpoint())
        (void)transfer_and_revalidate_panic_checkpoint(fb_void);
    // 5) Ownership transfer / drop for live resume hint, then clear.
    // Issue #2295: prefer transfer_to (restamp) when the hint env_id is
    // still in-range after dual-epoch refresh; otherwise drop. This
    // closes dual-path stale windows that generation fences alone leave
    // when a bare env_id / EnvFrameRef was held across steal.
    // Issue #2268: bump envframe_cache_cleared_on_steal_total when
    // the fiber-local EnvFrame cache (resume_env_hint_) was
    // actually populated at steal time (any non-zero hint).
    if (fb_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(fb_void);
        const auto hint = fiber->resume_env_hint();
        const bool had_hint = hint != 0 || fiber->resume_bridge_epoch_hint() != 0;
        if (hint != 0 && hint != static_cast<std::uint64_t>(NULL_ENV_ID)) {
            EnvFrameRef live(static_cast<EnvId>(hint), env_generation());
            if (live.still_valid(*this)) {
                EnvFrameRef restamped;
                live.transfer_to(*this, restamped);
                // restamped is the post-steal ownership handle; callers
                // that re-capture from resume path will re-materialize.
                (void)restamped;
            } else {
                // Hint points past truncate / INVALID frame — explicit drop.
                live.drop(*this);
            }
        }
        if (had_hint) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
                m->envframe_cache_cleared_on_steal_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
        fiber->clear_resume_refresh_hints();
    }
}
// Issue #1595: post Fiber::join linear ownership + StableNodeRef enforcement.
// Called from serve Fiber::join on Ok; also from parallel_intend child exit.
// Keep hot path light: full EnvFrame walk only when join target left resume hints
// or refresh observed drift (mirrors #1592 complete_post_resume_steal_refresh).
void Evaluator::complete_post_join_linear_enforcement(void* joined_fiber_void) noexcept {
    std::uint64_t hint_env = 0;
    std::uint64_t expected_epoch = 0;
    void* fb_void = joined_fiber_void != nullptr ? joined_fiber_void : g_current_fiber_void;
    if (fb_void != nullptr) {
        auto* fiber = static_cast<aura::serve::Fiber*>(fb_void);
        hint_env = fiber->resume_env_hint();
        expected_epoch = fiber->resume_bridge_epoch_hint();
        // Issue #2250 / #2519: same LayoutStamp fence for post-join path
        // (full 8-field operator==).
        if (fiber->has_resume_layout_stamp()) {
            const auto cur = current_layout_stamp();
            const auto stored = layout_stamp_from_fiber_resume(*fiber);
            const bool mismatch = !stored.is_fully_fresh(cur);
            if (mismatch) {
                if (auto* mm = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                    mm->layout_stamp_resume_mismatch_total.fetch_add(1, std::memory_order_relaxed);
                    // Issue #2255: dedicated shape_version fence counter
                    if (fiber->resume_shape_version() != cur.shape_version)
                        mm->shape_version_fence_reject_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    // Issue #2432: dedicated IR SoA generation fence counter.
                    if (fiber->resume_ir_soa_generation() != cur.ir_soa_generation)
                        mm->ir_generation_fence_hit_total.fetch_add(1, std::memory_order_relaxed);
                }
                // Issue #2677: also bump the process-wide Fiber static
                // counter so the primitive query surface can read the
                // global total without walking fibers. Mirrors the
                // per-CompilerMetrics bump above.
                aura::serve::Fiber::bump_layout_stamp_resume_mismatch();
                scan_live_closures_for_linear_captures(true, false);
            }
        }
        fiber->clear_resume_layout_stamp();
    }
    const auto refreshed = refresh_stale_frames_after_steal(hint_env, expected_epoch);
    probe_and_repin_linear_on_steal();
    const auto repinned = auto_restamp_pinned_stable_refs_at(StableRefRefreshSite::Join);
    if (hint_env != 0 && hint_env != static_cast<std::uint64_t>(NULL_ENV_ID)) {
        (void)linear_post_mutate_enforce(static_cast<EnvId>(hint_env));
    } else if (refreshed > 0) {
        (void)linear_post_mutate_enforce_all();
    } else {
        // Liveness bump without full EnvFrame sweep (join is hot under parallel_intend).
        bump_linear_post_mutate_enforcement();
    }
    // Issue #2695: unified rebind entry — routes steal-driven rebind through
    // the same API as densify / Agent (single entry for Agents). AC3
    // zero-cost short-circuit when no roots were remapped; real per-root
    // span wires in follow-up.
    // Issue #2708: real per-root walk wires through this same call site.
    // Issue #2723: wire non-empty span via
    // collect_linear_or_dirty_roots_for_rebind() — single source of
    // truth shared with densify Phase-5 exit (AC4). AC3 zero-cost
    // preserved when no linear roots registered.
    (void)aura::compiler::ownership_rebind_after_remap(
        aura::compiler::collect_linear_or_dirty_roots_for_rebind(),
        aura::compiler::RemapReason::Steal);
    // Issue #2854 / #2910: same-transaction order — rebind + stamp must be
    // one atomic story on steal resume (mirror densify Phase-5 exit).
    // Issue #2910: prefer CS OccurrenceGoal truth after steal fence
    // rehydrate so green stamps do not publish empty live_goal_count when
    // a prior outermost success persisted a snapshot.
    {
        const auto steal_rebind_report = aura::compiler::last_ownership_rebind_report_v_read();
        const bool steal_rebind_fail =
            steal_rebind_report.had_rebind && !steal_rebind_report.rebind_ok;
        // Issue #2910: rehydrate if live table empty under production persist,
        // then freeze CS goal truth (prefer non-empty live_goal_count on green).
        // Issue #3232: rehydrate consults abort_authority_blocks_rehydrate
        // (nested AbortAuthorityHold) — steal cannot mix persist onto an
        // in-flight dual-topology abort.
        typed_audit::ProofGoalTruth steal_goal_truth{};
        std::size_t steal_reh_n = 0;
        bool steal_persist_on = false;
        typed_audit::clear_stamp_last_look_tc();
        if (void* h = commit_type_checker_handle()) {
            // Issue #3346: last-look CS fingerprint / live_goal_count at stamp.
            typed_audit::note_stamp_last_look_tc(h);
            auto* tc = static_cast<TypeChecker*>(h);
            steal_persist_on = tc->constraint_system().occurrence_persist_enabled();
            if (tc->constraint_system().occurrence_goals_size() == 0 && steal_persist_on) {
                steal_reh_n = tc->constraint_system().rehydrate_occurrence_from_persist(0);
            }
            const auto& goals = tc->constraint_system().occurrence_goals_for_test();
            steal_goal_truth.live_goal_count = static_cast<std::uint64_t>(goals.size());
            steal_goal_truth.from_cs = true;
            steal_goal_truth.fingerprint_overflow =
                goals.size() > typed_audit::kProofGoalFingerprintMaxGoals;
            if (!goals.empty()) {
                std::uint64_t hmix = ::aura::compiler::hash::kFnvOffsetBasis;
                const std::size_t n = goals.size() < typed_audit::kProofGoalFingerprintMaxGoals
                                          ? goals.size()
                                          : typed_audit::kProofGoalFingerprintMaxGoals;
                for (std::size_t i = 0; i < n; ++i) {
                    const auto& g = goals[i];
                    hmix = typed_audit::mix_occurrence_goal_into_fingerprint(
                        hmix, g.var.index, g.refined.index, g.predicate_cond_node,
                        g.source_mutation_id, g.epoch);
                }
                steal_goal_truth.goal_fingerprint = (hmix != 0) ? hmix : 1;
            }
        }
        // Issue #3032: successful rehydrate re-binds EnvFrame/occurrence
        // fingerprint before any new green stamp.
        if (steal_reh_n > 0 && steal_goal_truth.live_goal_count > 0) {
            typed_audit::note_rehydrate_success_bind(steal_goal_truth.live_goal_count,
                                                     steal_goal_truth.goal_fingerprint);
            (void)unified_restamp_after_boundary(UnifiedRestampSite::StealComplete);
        }
        // Issue #2981: same-txn bind — steal rehydrate miss + empty CS
        // goals under production/Full → would_allow_commit=false /
        // force_reason 11. Prefer CS truth. Soft: helper false.
        // Issue #3032: treat persist-on + still-empty after rehydrate as
        // a miss even when the #2704 face was not yet latched.
        const bool steal_reh_miss = steal_persist_on && steal_goal_truth.live_goal_count == 0;
        const bool hard_a = typed_audit::production_defaults_active() ||
                            typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
        if (steal_reh_miss && hard_a)
            typed_audit::note_occurrence_empty_after_fence(true);
        const bool empty_fence = typed_audit::occurrence_empty_after_fence_blocks_proof(
                                     steal_goal_truth.live_goal_count) ||
                                 (steal_reh_miss && hard_a);
        // Issue #3346 AC2: refuse steal success stamp if mid_abort_authority
        // is outstanding for this mid across rehydrate → rebind → stamp.
        const bool steal_abort_outstanding =
            typed_audit::mid_abort_authority_outstanding(typed_audit::join_audit_and_se_mid(0));
        if (steal_abort_outstanding)
            typed_audit::g_mid_abort_authority_mismatch_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        // Issue #3778: steal join mid joins SSOT under production/Full —
        // never invent defuse_version_ as the Agent join key. Soft/Off
        // still load defuse into steal_stamp_mid (#2717). Issue
        // #4564 does not pass that mid as the proof epoch.
        const bool steal_hard = typed_audit::production_defaults_active() ||
                                typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
        const std::uint64_t steal_stamp_mid = steal_hard
                                                  ? typed_audit::join_audit_and_se_mid(0)
                                                  : defuse_version_.load(std::memory_order_acquire);
        // Issue #4564: proof epoch slot is the Mutation epoch.
        // steal_stamp_mid stays the #3778 session join mid;
        // the builder stamps audit_mid from the TLS boundary note.
        (void)steal_stamp_mid;
        const auto steal_epoch = ::aura::core::current_mutation_epoch();
        if (steal_rebind_fail || empty_fence || steal_abort_outstanding) {
            (void)typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                steal_epoch,
                /*would_allow_commit=*/false, /*linear_ok=*/false, steal_goal_truth.live_goal_count,
                steal_goal_truth.goal_fingerprint, steal_goal_truth.from_cs,
                empty_fence               ? 11u
                : steal_abort_outstanding ? 16u
                                          : static_cast<std::uint32_t>(-1));
            if (empty_fence)
                typed_audit::g_type_linear_proof_reject_empty_after_fence_total.fetch_add(
                    1, std::memory_order_relaxed);
            if (steal_rebind_fail) {
                typed_audit::g_type_linear_proof_reject_after_rebind_fail_total.fetch_add(
                    1, std::memory_order_relaxed);
                if (auto* sm = static_cast<CompilerMetrics*>(compiler_metrics()))
                    sm->type_linear_proof_reject_after_rebind_fail_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
            typed_audit::publish_type_linear_proof_outcome(
                typed_audit::kTypeLinearProofOutcomeReject);
            // Issue #3032: miss/reject → invalidate fast-path + force deopt.
            if (typed_audit::invalidate_fast_path_on_rehydrate_miss()) {
                const auto gen = typed_audit::rehydrate_miss_invalidate_gen_v_read();
                (void)aura_jit_walk_active_closures(gen == 0 ? 1 : gen);
                aura_aot_record_deopt_on_steal();
            }
        } else {
            const auto steal_proof =
                typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                    steal_epoch,
                    /*would_allow_commit=*/true, /*linear_ok=*/true,
                    steal_goal_truth.live_goal_count, steal_goal_truth.goal_fingerprint,
                    steal_goal_truth.from_cs);
            // Issue #3346 AC1: last-look inside the builder can still reject.
            if (!steal_proof.would_allow_commit) {
                typed_audit::publish_type_linear_proof_outcome(
                    typed_audit::kTypeLinearProofOutcomeReject);
                if (typed_audit::invalidate_fast_path_on_rehydrate_miss()) {
                    const auto gen = typed_audit::rehydrate_miss_invalidate_gen_v_read();
                    (void)aura_jit_walk_active_closures(gen == 0 ? 1 : gen);
                    aura_aot_record_deopt_on_steal();
                }
            } else {
                typed_audit::g_type_linear_proof_stamped_after_rebind_total.fetch_add(
                    1, std::memory_order_relaxed);
                typed_audit::publish_type_linear_proof_outcome(
                    typed_audit::kTypeLinearProofOutcomeStamped);
                if (auto* sm = static_cast<CompilerMetrics*>(compiler_metrics()))
                    sm->type_linear_proof_stamped_after_rebind_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
        }
    }
    // Issue #3308: re-consult the LCP stamped by the densify success
    // path BEFORE stamping the new steal-complete proof. If the last
    // densify had objects_moved > 0 (tracked via g_lcp_last_mutation_epoch()
    // being set only when objects_moved > 0 in arena.ixx densify
    // success path) AND the LCP says deny (would_allow_commit == false),
    // the canary race window between densify rewrite and canary clear
    // may have left stale known ptrs observable to steal. Soft-degrade
    // publish (set a metric, bump entry counter, refuse restamp commit)
    // so the next consumer observes a clean state. Single atomic load
    // pair (would_allow + epoch) on quiet path; zero extra atomics.
    {
        using aura::core::lifetime_consistency_proof::g_lcp_last_mutation_epoch;
        using aura::core::lifetime_consistency_proof::g_lcp_last_would_allow_commit;
        const auto last_would_allow =
            g_lcp_last_would_allow_commit().load(std::memory_order_acquire);
        const auto last_epoch = g_lcp_last_mutation_epoch().load(std::memory_order_acquire);
        if (last_epoch != 0 && !last_would_allow) {
            // Last densify had objects_moved > 0 AND was incomplete
            // (stale canary or other incomplete condition). Soft-degrade:
            // bump a metric, set a flag, refuse restamp commit.
            aura::core::densify_consistency::g_moving_post_moving_stale_total.fetch_add(
                1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
                m->linear_join_enforcement_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Issue #4650: the LCP deny invalidates the type-linear green face
            // written earlier in this function (the steal-complete proof).
            // Drop it so IR/JIT cannot ride it. The drop leaves the outcome
            // Quiet - no process-global Reject (#3510: a Reject is negative
            // authority for the depth==0 gate and would refuse every later
            // warm eval in the same batch process).
            typed_audit::drop_type_linear_green_face_quiet();
            return;
        }
    }
    // Issue #2888: stamp unified LifetimeConsistencyProof on steal-complete
    // (mirrors the densify Phase-5 stamp). Composes envframe (#2711) +
    // type-linear (#2854) + pin (#2265) + layout (#2170) + residual (#2846)
    // into one Agent-visible proof; publishes the compact process-wide
    // last-proof atomic set for high-frequency Agent poll. Read-only
    // aggregation (make_lifetime_consistency_proof never bumps counters).
    {
        using aura::core::envframe_lifetime::snapshot_envframe_lifetime_proof;
        using aura::core::lifetime_consistency_proof::make_lifetime_consistency_proof;
        using aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof;
        const auto efl = snapshot_envframe_lifetime_proof();
        const auto layout = current_layout_stamp();
        const auto proof = make_lifetime_consistency_proof(
            efl.hold_gen, efl.compact_gen, efl.scans_run, efl.densify_scan_total,
            efl.densify_scan_fail, efl.hold_gen_mismatch_total,
            typed_audit::last_type_linear_proof_outcome_v_read(),
            typed_audit::last_proof_linear_root_count_v_read(),
            typed_audit::type_linear_proof_stamped_after_rebind_total_v_read(),
            typed_audit::type_linear_proof_reject_after_rebind_fail_total_v_read(),
            aura::core::lifetime::lifetime_pin_contract_fail_total(),
            aura::core::lifetime::lifetime_pin_remap_miss_total(), layout.arena_gen,
            layout.flat_gen, layout.env_gen, aura::gc_hooks::residual_defer_after_exit_total(),
            efl.mutation_epoch);
        stamp_lifetime_consistency_proof(proof);
        // Issue #3617: key the post-join proof on this evaluator's identity
        // (explicit — steal-complete may run on the thief's thread, so the
        // Guard-enter TLS mirror is not consulted here).
        aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(
            static_cast<void*>(this), proof);
    }
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        m->linear_join_enforcement_total.fetch_add(1, std::memory_order_relaxed);
        // auto_restamp already bumps stable_ref_post_join_repin_total by n;
        // ensure at least +1 liveness tick when zero pins restamped.
        if (repinned == 0)
            m->stable_ref_post_join_repin_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1879: orch join-path StableNodeRef + linear counters.
        m->orch_stable_ref_auto_refresh_total.fetch_add(1, std::memory_order_relaxed);
        m->orch_linear_violation_prevented_total.fetch_add(1, std::memory_order_relaxed);
    }
}
// Issue #1595: MultiFiberMailbox path — StableNodeRef probe + optional linear claim.
// Payload convention for explicit claims (tests + agents):
//   "linear-viol:..."  → always reject (synthetic violation)
//   "linear-env:<id>"  → enforce linear on that EnvId; reject if enforce fails hard
// Returns true if message may be delivered.
bool Evaluator::probe_mailbox_linear_and_stable_refs(std::uint64_t /*from_fiber*/,
                                                     std::uint64_t /*to_fiber*/,
                                                     std::string_view payload) noexcept {
    // Always: light join-site restamp so mailbox traffic cannot skip pin refresh.
    (void)auto_restamp_pinned_stable_refs_at(StableRefRefreshSite::Join);
    probe_and_repin_linear_on_steal();
    if (payload.starts_with("linear-viol:")) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->mailbox_linear_violation_count.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (payload.starts_with("linear-env:")) {
        // Best-effort parse of env id after prefix; enforce when non-zero.
        std::uint64_t env = 0;
        const auto rest = payload.substr(std::string_view("linear-env:").size());
        for (char c : rest) {
            if (c < '0' || c > '9')
                break;
            env = env * 10 + static_cast<std::uint64_t>(c - '0');
        }
        if (env != 0 && env != static_cast<std::uint64_t>(NULL_ENV_ID)) {
            const bool ok = linear_post_mutate_enforce(static_cast<EnvId>(env));
            if (!ok) {
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
                    m->mailbox_linear_violation_count.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
    }
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
        m->linear_join_enforcement_total.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// Issue #3563: session revoke on join is registry-only (no mailbox/env
// release) so Reclaimed may call the revoke-only ABI without UAF.
// Same SSOT as outermost dtor (`revoke_session_grants_for_mid_locked`,
// reason session-mid-exit). Steal/abort that already ran is a no-op.
// Issue #3799: always pass Fiber::id (non-zero when fiber live) — never
// fiber_id=0 mid-only under Restricted+MT.
static void revoke_session_grants_on_fiber_join(aura::serve::Fiber* f) noexcept {
    if (!f)
        return;
    const auto mid = f->session_mid();
    if (mid == 0)
        return;
    using ::aura::core::capability::EffectSandboxMode;
    using ::aura::core::capability::g_capability_effect_metrics;
    using ::aura::core::capability::g_capability_registry;
    auto& reg = g_capability_registry();
    auto& met = g_capability_effect_metrics();
    const auto mode = reg.sandbox_mode.load(std::memory_order_acquire);
    const bool production =
        mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict;
    if (!production && met.capability_live_session_grants.load(std::memory_order_relaxed) == 0)
        return; // Soft/Off + no live residual: zero-cost (AC4)
    std::scoped_lock<std::mutex> lock(reg.mtx);
    // Issue #3799: Fiber::id is the join-site fiber key (never invent 0).
    (void)reg.revoke_session_grants_for_mid_locked(mid, "session-mid-exit",
                                                   static_cast<std::uint32_t>(f->id()));
    f->clear_session_mid();
    if (aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) == mid) {
        aura::compiler::g_mutation_hold_live_session_mid.store(0, std::memory_order_release);
    }
}
extern "C" void aura_evaluator_on_fiber_join(void* joined_fiber) {
    auto* ev = evaluator_for_scheduler_hooks();
    if (ev)
        ev->complete_post_join_linear_enforcement(joined_fiber);
    // Issue #3563: always revoke session grants on join Done (even when
    // no Evaluator is attached — registry-only).
    // Issue #4278: capture the session mid before the registry revoke
    // clears it, then drop write-side string caps on the attached
    // Evaluator. Registry lock is not held across the string retire.
    if (auto* f = static_cast<aura::serve::Fiber*>(joined_fiber)) {
        const auto mid = f->session_mid();
        revoke_session_grants_on_fiber_join(f);
        if (ev && mid != 0)
            ev->retire_session_string_caps(mid);
    }
}
extern "C" void aura_evaluator_on_fiber_join_session_revoke(void* joined_fiber) {
    auto* ev = evaluator_for_scheduler_hooks();
    if (auto* f = static_cast<aura::serve::Fiber*>(joined_fiber)) {
        const auto mid = f->session_mid();
        revoke_session_grants_on_fiber_join(f);
        // Issue #4278: same string retire as the full join hook.
        if (ev && mid != 0)
            ev->retire_session_string_caps(mid);
    }
}
// Issue #4697: pending thread-fiber body roots (CLI thread backend).
// Issue #4698: the same pending-body root for the serve-async SCHEDULER
// backend (the serve scheduler spawns the body on a worker thread).
//
// The tree-walker reclaim (Evaluator::maybe_reclaim_tw_unreachable - the
// #4459 / #4474 safepoint) marks from env frames and the CURRENT
// thread's pinned temporaries only, then erases every closure that no
// root references. A pending fiber's body closure is a tree-walker
// temporary: fiber:spawn drops it when the spawn returns, so nothing
// roots it, and the reclaim could erase it before the worker thread
// applied it. apply_closure then returned nullopt, the body never ran,
// and fiber:join returned void - silent result loss.
//
// Root the pending body closure through the evaluator's OWN pinned-closure
// watermark (gc_safe_closure_id_): the reclaim keeps every closure whose
// id is below that watermark, so raising the watermark over the pending
// body closure id pins it for the whole pending window. The watermark is
// per-evaluator state (not a thread-local root registry), so it is
// visible to EVERY thread that runs the reclaim: the spawning thread AND
// the worker thread that applies the body. No cross-thread root plumbing
// and no second root model.
//
// The watermark is restored when the last pending fiber is released, so
// the pin does not outlive the fiber. Only the watermark THIS hook raised
// is restored: a (gc-freeze) that ran meanwhile keeps its own value.
//
// Issue #4698 (serve-async scheduler backend): the CLI thread backend
// rooted the pending body at spawn time (#4697), but the serve-async
// scheduler backend never did. fiber:spawn handed the body closure id to
// the scheduler, the spawn dropped the tree-walker temporary, and the
// parent's next tree-walker reclaim (its own allocation safepoint)
// erased the closure before the worker applied it - every fiber whose
// body closure was a tree-walker temporary was LOST (8 spawned -> 7 void
// joins, the last one survived because no further allocation ran before
// the bodies were applied). The scheduler backend roots the pending body
// through the SAME watermark, with two differences:
//
//   * the root is NOT keyed by a fiber id: the serve layer owns the
//     root/release pair around the body call, so it releases the root
//     once the body has been applied (the closure is not needed after
//     that). The keyed form (#4697) stays for the CLI thread backend.
//   * the root is taken BEFORE the fiber is created (the scheduler may
//     run the body on a worker concurrently, so the pin has to be in
//     place first).
//
// The keyed roots and the unkeyed roots are counted SEPARATELY but share
// the one watermark, so a release from one backend can never unpin a
// pending body that the other backend still owns.
namespace {
    struct PendingFiberRootState {
        // Roots keyed by fiber id (the CLI thread backend, #4697).
        std::unordered_map<std::uint64_t, ClosureId> id_roots;
        // Roots not keyed by a fiber id (the serve scheduler backend, #4698).
        std::uint32_t unkeyed_pending = 0;
        // Issue #5099: the exact body closure ids, parallel to unkeyed_pending.
        // The sweep pins these ids, not every closure below the watermark.
        std::vector<std::uint64_t> unkeyed_cids;
        ClosureId saved_watermark = 0;  // the watermark to restore
        ClosureId raised_watermark = 0; // the watermark this hook raised to
        bool have_saved = false;
        [[nodiscard]] std::uint32_t pending() const noexcept {
            return unkeyed_pending + static_cast<std::uint32_t>(id_roots.size());
        }
        void reset() noexcept {
            id_roots.clear();
            unkeyed_pending = 0;
            unkeyed_cids.clear();
            have_saved = false;
        }
    };
    thread_local std::uint64_t tls_spawn_body_cid = 0;
    std::mutex g_pending_fiber_roots_mtx;
    std::unordered_map<const Evaluator*, std::unique_ptr<PendingFiberRootState>>
        g_pending_fiber_roots;
    // Raise the evaluator's pinned-closure watermark over 'want' and
    // remember the value to restore. The caller holds
    // g_pending_fiber_roots_mtx.
    void raise_pending_watermark(Evaluator* ev, PendingFiberRootState& st,
                                 ClosureId want) noexcept {
        // Issue #4704: CAS the PIN watermark UP to max(current, want). The
        // old read-compare-then-write raced the parent's reclaim (which
        // READS the watermark on the spawning thread) and the (gc-freeze)
        // raise (which runs on the worker thread).
        const auto before = ev->gc_pending_pin_watermark();
        const auto after = ev->set_gc_safe_closure_id(want);
        if (after > before)
            st.raised_watermark = after;
    }
    // Restore the watermark this hook raised, but only when no root is
    // left: a (gc-freeze) that ran while the fiber was pending keeps its
    // own value. The caller holds g_pending_fiber_roots_mtx.
    void restore_pending_watermark(Evaluator* ev, PendingFiberRootState& st) noexcept {
        if (!st.have_saved)
            return;
        // Issue #4704: CAS the PIN watermark DOWN from the value this hook
        // raised to the saved value, and ONLY while it still holds exactly
        // that value. The EFFECTIVE watermark also includes the monotone
        // (gc-freeze) floor, so a (gc-freeze) raise that lands in the
        // compare/write window is never clobbered by this restore: the
        // pinned generation stays pinned.
        ev->restore_gc_safe_closure_id(st.raised_watermark, st.saved_watermark);
    }
} // namespace
extern "C" void aura_fiber_root_pending_body(void* evaluator, std::uint64_t closure_id,
                                             std::uint64_t fiber_id) noexcept {
    if (!evaluator)
        return;
    auto* ev = static_cast<Evaluator*>(evaluator);
    try {
        std::scoped_lock<std::mutex> lock(g_pending_fiber_roots_mtx);
        auto& slot = g_pending_fiber_roots[ev];
        if (!slot)
            slot = std::make_unique<PendingFiberRootState>();
        auto& st = *slot;
        // A stale entry (an evaluator that was destroyed with a fiber
        // still pending, then a new evaluator allocated at the same
        // address) must not carry its watermark over: the watermark now
        // reads lower than the one this state raised, so reset the state.
        if (st.pending() > 0 && ev->gc_pending_pin_watermark() < st.raised_watermark) {
            st.reset();
        }
        // Idempotent per fiber id: a second root for the same fiber must
        // not raise the pending count twice (the release is one-shot).
        if (st.id_roots.find(fiber_id) != st.id_roots.end())
            return;
        if (st.pending() == 0) {
            st.saved_watermark = ev->gc_pending_pin_watermark();
            st.have_saved = true;
        }
        const auto want = static_cast<ClosureId>(closure_id + 1);
        st.id_roots.emplace(fiber_id, want);
        raise_pending_watermark(ev, st, want);
    } catch (...) {
        // [SILENCE-PRIM-#4697] noexcept C ABI: a failed root must not
        // abort the spawn. The body then runs unprotected (the
        // pre-#4697 behaviour) instead of terminating the process.
    }
}
extern "C" void aura_fiber_release_pending_body(void* evaluator, std::uint64_t fiber_id) noexcept {
    if (!evaluator)
        return;
    auto* ev = static_cast<Evaluator*>(evaluator);
    try {
        std::scoped_lock<std::mutex> lock(g_pending_fiber_roots_mtx);
        auto it = g_pending_fiber_roots.find(ev);
        if (it == g_pending_fiber_roots.end())
            return;
        auto& st = *it->second;
        // Only a root that was actually taken for THIS fiber id may be
        // released. A release for an unknown id (the serve-async join
        // path releasing a scheduler fiber that the keyed backend never
        // rooted) must not unpin another backend's pending body.
        if (st.id_roots.erase(fiber_id) == 0)
            return;
        if (st.pending() != 0)
            return;
        restore_pending_watermark(ev, st);
        g_pending_fiber_roots.erase(it);
    } catch (...) {
        // [SILENCE-PRIM-#4697] noexcept C ABI: a failed release must not
        // terminate the process; the watermark then stays raised, which
        // only pins closures (it never frees a live one).
    }
}
// Issue #4698: the serve-async scheduler backend's pending body root.
//
// The closure to protect is the NEWEST tree-walker closure: the fiber
// body closure is the argument of the fiber:spawn call, so it is the
// last closure allocated before the spawn. Every closure allocated so
// far has an id below the evaluator's closure-id watermark, so raising
// the pinned-closure watermark to that watermark pins the pending body
// (and only the closures that already exist - the pin does not grow
// without bound).
extern "C" void aura_fiber_root_pending_body_latest(void* evaluator) noexcept {
    if (!evaluator)
        return;
    auto* ev = static_cast<Evaluator*>(evaluator);
    try {
        std::scoped_lock<std::mutex> lock(g_pending_fiber_roots_mtx);
        auto& slot = g_pending_fiber_roots[ev];
        if (!slot)
            slot = std::make_unique<PendingFiberRootState>();
        auto& st = *slot;
        // A stale entry (an evaluator that was destroyed with a fiber
        // still pending, then a new evaluator allocated at the same
        // address) must not carry its watermark over.
        if (st.pending() > 0 && ev->gc_pending_pin_watermark() < st.raised_watermark) {
            st.reset();
        }
        if (st.pending() == 0) {
            st.saved_watermark = ev->gc_pending_pin_watermark();
            st.have_saved = true;
        }
        ++st.unkeyed_pending;
        std::uint64_t cid = tls_spawn_body_cid;
        tls_spawn_body_cid = 0;
        if (cid == 0) {
            const auto wm = ev->closure_id_watermark();
            cid = wm == 0 ? 0 : wm - 1;
        }
        st.unkeyed_cids.push_back(cid);
        raise_pending_watermark(ev, st, static_cast<ClosureId>(ev->closure_id_watermark()));
    } catch (...) {
        // [SILENCE-PRIM-#4698] noexcept C ABI: a failed root must not
        // abort the spawn. The body then runs unprotected (the
        // pre-#4698 behaviour) instead of terminating the process.
    }
}
// Issue #4698: release the serve-async scheduler backend's pending body
// root - the body has been applied, so the closure is not needed any
// more. Idempotent: a release without a matching root is a no-op.
extern "C" void aura_fiber_release_pending_body_latest(void* evaluator) noexcept {
    if (!evaluator)
        return;
    auto* ev = static_cast<Evaluator*>(evaluator);
    try {
        std::scoped_lock<std::mutex> lock(g_pending_fiber_roots_mtx);
        auto it = g_pending_fiber_roots.find(ev);
        if (it == g_pending_fiber_roots.end())
            return;
        auto& st = *it->second;
        if (st.unkeyed_pending == 0)
            return;
        --st.unkeyed_pending;
        if (!st.unkeyed_cids.empty())
            st.unkeyed_cids.pop_back();
        if (st.pending() != 0)
            return;
        restore_pending_watermark(ev, st);
        g_pending_fiber_roots.erase(it);
    } catch (...) {
        // [SILENCE-PRIM-#4698] noexcept C ABI: a failed release must not
        // terminate the process; the watermark then stays raised, which
        // only pins closures (it never frees a live one).
    }
}
extern "C" void aura_fiber_note_spawn_body(std::uint64_t closure_id) noexcept {
    tls_spawn_body_cid = closure_id;
}
extern "C" std::uint64_t aura_fiber_take_spawn_body() noexcept {
    const auto cid = tls_spawn_body_cid;
    tls_spawn_body_cid = 0;
    return cid;
}
// Issue #5099: pin one body closure. The numeric watermark still rises so a
// (gc-freeze) that races the pin cannot be lowered by the release, but the
// sweep reads the exact id from unkeyed_cids / id_roots instead of every id
// below that watermark.
extern "C" std::uint64_t aura_fiber_root_pending_closure(void* evaluator,
                                                         std::uint64_t closure_id) noexcept {
    if (!evaluator)
        return closure_id;
    auto* ev = static_cast<Evaluator*>(evaluator);
    std::uint64_t pinned = closure_id;
    try {
        std::scoped_lock<std::mutex> lock(g_pending_fiber_roots_mtx);
        auto& slot = g_pending_fiber_roots[ev];
        if (!slot)
            slot = std::make_unique<PendingFiberRootState>();
        auto& st = *slot;
        if (st.pending() > 0 && ev->gc_pending_pin_watermark() < st.raised_watermark)
            st.reset();
        if (pinned == 0) {
            const auto wm = ev->closure_id_watermark();
            pinned = wm == 0 ? 0 : wm - 1;
        }
        if (st.pending() == 0) {
            st.saved_watermark = ev->gc_pending_pin_watermark();
            st.have_saved = true;
        }
        ++st.unkeyed_pending;
        st.unkeyed_cids.push_back(pinned);
        const auto wm = ev->closure_id_watermark();
        const auto ceiling = pinned + 1 > wm ? pinned + 1 : wm;
        raise_pending_watermark(ev, st, static_cast<ClosureId>(ceiling));
    } catch (...) {
        // [SILENCE-PRIM-#5099] noexcept C ABI: a failed root must not abort
        // the spawn. The body then runs unprotected.
    }
    return pinned;
}
extern "C" void aura_fiber_release_pending_closure(void* evaluator,
                                                   std::uint64_t closure_id) noexcept {
    if (!evaluator)
        return;
    auto* ev = static_cast<Evaluator*>(evaluator);
    try {
        std::scoped_lock<std::mutex> lock(g_pending_fiber_roots_mtx);
        auto it = g_pending_fiber_roots.find(ev);
        if (it == g_pending_fiber_roots.end())
            return;
        auto& st = *it->second;
        const auto found = std::find(st.unkeyed_cids.begin(), st.unkeyed_cids.end(), closure_id);
        if (found == st.unkeyed_cids.end())
            return;
        st.unkeyed_cids.erase(found);
        if (st.unkeyed_pending > 0)
            --st.unkeyed_pending;
        if (st.pending() != 0)
            return;
        restore_pending_watermark(ev, st);
        g_pending_fiber_roots.erase(it);
    } catch (...) {
        // [SILENCE-PRIM-#5099] noexcept C ABI.
    }
}
extern "C" void aura_collect_pending_body_closures(const void* evaluator,
                                                   std::vector<std::uint64_t>& out) noexcept {
    out.clear();
    if (!evaluator)
        return;
    auto* ev = static_cast<const Evaluator*>(evaluator);
    try {
        std::scoped_lock<std::mutex> lock(g_pending_fiber_roots_mtx);
        auto it = g_pending_fiber_roots.find(ev);
        if (it == g_pending_fiber_roots.end())
            return;
        const auto& st = *it->second;
        out.reserve(st.id_roots.size() + st.unkeyed_cids.size());
        for (const auto& entry : st.id_roots) {
            if (entry.second > 0)
                out.push_back(entry.second - 1);
        }
        out.insert(out.end(), st.unkeyed_cids.begin(), st.unkeyed_cids.end());
    } catch (...) {
        // [SILENCE-PRIM-#5099] noexcept C ABI: report no roots rather than throw.
        out.clear();
    }
}
// Issue #1880 / #2118 / #2555: thread-local TransactionGuard for orch agent body
// (host path: full MBG via TransactionGuardHost) + soft per-fiber depth
// registration (fiber path: soft sentinel host, no full MBG stack).
// try_acquire → typed ResourceQuotaExceeded (never panic/throw).
namespace {
    // Issue #2555: unified transaction layer replaces bare MBG unique_ptr.
    thread_local std::optional<aura::core::TransactionGuard> g_orch_agent_body_tx{};
    // Soft-path sentinel handle for fiber TransactionGuardHost (not a real MBG*).
    // Address of a process-lifetime object — avoids integer→pointer cast (Werror).
    inline char g_orch_soft_tx_sentinel = 0;
    inline void* kOrchSoftTxHandle() noexcept {
        return static_cast<void*>(&g_orch_soft_tx_sentinel);
    }
    // Soft host ctx for fiber agent body (stable for TG lifetime).
    struct OrchSoftTxState {
        Evaluator* ev = nullptr;
        int register_soft = 1;
    };
    thread_local OrchSoftTxState g_orch_soft_tx_state{};
    // Issue #3251: fiber try_acquire lambda → outer return code.
    thread_local std::uint8_t g_orch_body_acq_deny = 0;
    // Issue #2118: soft boundary depth pushed on fiber agent body (nested-safe).
    thread_local int g_orch_soft_boundary_depth = 0;
    // Issue #2515: track the Evaluator that owns the soft window so
    // orch_soft_boundary_exit can publish the symmetric held=false mirror
    // with the same defuse_version the enter side captured (avoid version
    // drift between the two publish_mutation_safety_mirrors calls).
    thread_local Evaluator* g_orch_soft_boundary_ev = nullptr;
    void orch_soft_boundary_enter(Evaluator* ev) noexcept {
        if (!ev)
            return;
        // Push a lightweight checkpoint onto the per-fiber mutation stack so
        // is_at_mutation_boundary_safe / steal / GC see depth > 0. Does NOT
        // acquire workspace_mtx_ (full Guard stack-smashes on fiber #1881).
        Evaluator::MutationCheckpoint cp{};
        cp.version = ev->defuse_version_for_test(); // snapshot; soft marker
        cp.evaluator_id = static_cast<void*>(ev);
        // Issue #4089: mark the frame so a later MutationBoundaryGuard sees
        // soft-only-below and treats itself as the type-authority outermost
        // (type belt + abort restore) instead of nested.
        cp.orch_soft_frame = true;
        Evaluator::active_mutation_stack_static().push_back(std::move(cp));
        ++g_orch_soft_boundary_depth;
        // Issue #2515: track the Evaluator so the symmetric exit publish
        // uses the same defuse_version the enter side captured.
        g_orch_soft_boundary_ev = ev;
        if (aura::serve::g_current_fiber) {
            auto* fib = aura::serve::g_current_fiber;
            fib->set_orch_agent_boundary_active(true);
            // Issue #2515: publish the same held mirror the full Guard path
            // publishes — keeps fiber-local mutation_safety_snapshot.held
            // consistent so steal / GC / is_at_mutation_boundary_safe see
            // the soft window as held (not depth-only). Symmetric release
            // in orch_soft_boundary_exit (depth=0 + held=false).
            const auto depth = Evaluator::active_mutation_stack_static().size();
            fib->publish_mutation_safety_mirrors(depth, /*held=*/true,
                                                 ev->defuse_version_for_test());
            // Issue #2956: soft orch enter post-publish canary (no process
            // held — soft path does not bump #2849 count). Soft metric-only
            // unless production hard mode.
            (void)aura_mutation_boundary_assert_mirrors_consistent(/*is_active=*/1,
                                                                   /*expect_held=*/1,
                                                                   /*check_process=*/0);
        }
        aura::orch::g_orch_module_stats.orch_agent_boundary_entered_total.fetch_add(
            1, std::memory_order_relaxed);
        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
            m->orch_agent_boundary_entered_total.fetch_add(1, std::memory_order_relaxed);
    }
    void orch_soft_boundary_exit() noexcept {
        if (g_orch_soft_boundary_depth <= 0)
            return;
        auto& stack = Evaluator::active_mutation_stack_static();
        if (!stack.empty())
            stack.pop_back();
        --g_orch_soft_boundary_depth;
        // Issue #2515: symmetric release — publish held=false mirror
        // BEFORE clearing orch_agent_boundary_active_ so a steal probe
        // landing between the two writes doesn't see the flag flipped
        // without the mirror cleared (would mismatch snapshot.held vs
        // orch_agent_boundary_active).
        if (g_orch_soft_boundary_depth == 0 && aura::serve::g_current_fiber) {
            auto* fib = aura::serve::g_current_fiber;
            const auto depth = Evaluator::active_mutation_stack_static().size();
            const auto ver = (g_orch_soft_boundary_ev != nullptr)
                                 ? g_orch_soft_boundary_ev->defuse_version_for_test()
                                 : std::uint64_t{0};
            fib->publish_mutation_safety_mirrors(depth, /*held=*/false, ver);
            // Issue #2956: soft orch exit post-publish canary before flag clear
            // (same order as #2515 — probe cannot see flag flip with stale
            // held). Soft metric-only unless production hard mode.
            (void)aura_mutation_boundary_assert_mirrors_consistent(/*is_active=*/1,
                                                                   /*expect_held=*/0,
                                                                   /*check_process=*/0);
            fib->set_orch_agent_boundary_active(false);
        }
        // Issue #2600: shared exit helper — force-clear residual GcDefer
        // for this evaluator + release MutationHold if this path owned
        // outermost hold. Stack-light (no full Guard construction). Idempotent
        // (atomic + CAS-based). Same exit steps the full Guard outermost
        // success path uses — closes dual-rail drift.
        if (g_orch_soft_boundary_ev != nullptr) {
            aura::compiler::mutation_boundary_shared_exit(
                static_cast<void*>(g_orch_soft_boundary_ev));
        }
        if (g_orch_soft_boundary_depth == 0)
            g_orch_soft_boundary_ev = nullptr;
    }
} // namespace
// Issue #4870: a soft orch boundary is not a real mutation boundary. The
// typed-entry readiness face treats it as real quiet (the same face a fiber
// body enters at depth 0) so a production-default agent body can run; the
// soft frame still keeps steal/GC visibility.
extern "C" std::size_t aura_evaluator_soft_boundary_depth() {
    return g_orch_soft_boundary_depth > 0 ? static_cast<std::size_t>(g_orch_soft_boundary_depth)
                                          : 0;
}
// Issue #2884: agent_send_safe auto handoff_ref path. Lives here (not in
// agent_spawn.h) so orch headers never import aura.compiler.evaluator —
// that import broke evaluator_ctor.cpp ddi scan ("module already imported").
extern "C" int aura_orch_agent_send_handoff(void* evaluator, std::uint64_t node_id,
                                            std::uint64_t* out_token) noexcept {
    if (!evaluator || !out_token)
        return 0;
    auto* ev = static_cast<Evaluator*>(evaluator);
    // Issue #2839 / #2689 lineage: make_stamped_ref rehydrates the
    // StableNodeRef (id + current workspace gen + fiber stamp) so
    // handoff_ref has the right handle to re-export.
    auto held = ev->make_stamped_ref(static_cast<ast::NodeId>(node_id));
    auto out = ev->handoff_ref(std::move(held));
    if (!out)
        return 0;
    *out_token = static_cast<std::uint64_t>(out->id);
    return 1;
}
extern "C" int aura_orch_agent_body_try_acquire() {
    return aura_orch_agent_body_try_acquire_ex(/*register_soft_boundary=*/1);
}
extern "C" int aura_orch_agent_body_try_acquire_ex(int register_soft_boundary) {
    g_orch_body_acq_deny = 0;
    // Issue #2543: once per agent-body enter — sample hot-update health and
    // record advisory throttle (never rejects the body; agents/orchestrators
    // observe orch-hot-update-health-throttle-total + last force_reason).
    {
        const auto d = aura::compiler::orch_hot_update_health_throttle_tick();
        if (d.throttle) {
            aura::orch::g_orch_module_stats.orch_hot_update_health_throttle_total.fetch_add(
                1, std::memory_order_relaxed);
            aura::orch::g_orch_module_stats.orch_hot_update_health_last_force_reason.store(
                d.health.force_reason_code, std::memory_order_relaxed);
        }
    }
    // Release any stale TransactionGuard from a previous host agent.
    // Soft depth is nested-safe (AC3): re-enter pushes without clearing.
    // Stale soft depth (fiber died without release) is drained when fiber
    // flag is clear or soft depth is unbalanced at next outermost release.
    g_orch_agent_body_tx.reset();
    if (g_orch_soft_boundary_depth > 0 &&
        (aura::serve::g_current_fiber == nullptr ||
         !aura::serve::g_current_fiber->orch_agent_boundary_active())) {
        while (g_orch_soft_boundary_depth > 0)
            orch_soft_boundary_exit();
    }
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return 0; // serve-only / no Evaluator → body runs without guard
    // Issue #1881 / #2118: Fiber stacks are small — do not construct a full
    // MutationBoundaryGuard on the fiber path (stack smash under spawn
    // stress). Lightweight: quota check + optional soft depth push for
    // steal/GC visibility via TransactionGuard soft host (#2555).
    // Host-side call sites still get full MBG via transaction_guard_host.
    const bool on_fiber =
        (Evaluator::get_current_fiber() != nullptr) || (aura::serve::g_current_fiber != nullptr);
    if (on_fiber) {
        // Soft TransactionGuardHost: try_acquire = quota + soft enter.
        g_orch_soft_tx_state.ev = ev;
        g_orch_soft_tx_state.register_soft = register_soft_boundary;
        aura::core::TransactionGuardHost soft_host{};
        soft_host.ctx = &g_orch_soft_tx_state;
        soft_host.expected_evaluator_id = ev;
        soft_host.host_owns_panic_checkpoint = false;
        soft_host.try_acquire = [](void* ctx, std::uint64_t pending,
                                   bool* success_flag) noexcept -> void* {
            auto* st = static_cast<OrchSoftTxState*>(ctx);
            if (!st || !st->ev)
                return nullptr;
            if (auto err = st->ev->check_mutation_quota(pending)) {
                (void)err;
                if (auto* m = static_cast<CompilerMetrics*>(st->ev->compiler_metrics())) {
                    m->resource_quota_rejects_total.fetch_add(1, std::memory_order_relaxed);
                    m->quota_reject_typed_total.fetch_add(1, std::memory_order_relaxed);
                    m->mutation_guard_try_acquire_reject_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                }
                if (success_flag)
                    *success_flag = false;
                g_orch_body_acq_deny =
                    static_cast<std::uint8_t>(aura::orch::AgentDenyClass::TryAcquire);
                return nullptr;
            }
            // Issue #3251: schedule-gate class distinct from quota try-acquire.
            // Soft: admit_security_schedule observes and allows (null).
            // Agent body enter is not itself a mutate. Restricted+WAL-off
            // leftover (posture_degraded) and mailbox-hold must not skip a
            // looping / pure-reasoning body — Fiber::join would return Ok
            // and #3208 production Cancel never fuels. deny_storm (#3251)
            // / commit_not_ready / mid_fallback / wal_append_fail still
            // skip. mutate:* inside the body still hits the gate at dispatch.
            {
                const auto prod = aura::compiler::typed_audit::production_defaults_active();
                const auto in = aura::orch::make_security_schedule_input_live(
                    st->ev->effect_sandbox_mode(), prod, /*soft_mode=*/!prod);
                const auto d = aura::orch::evaluate_security_schedule(in);
                if (!d.would_allow_new_mutate && prod) {
                    using FR = aura::orch::SecurityScheduleForceReason;
                    // deny_storm (#3251) skips the body. commit_not_ready /
                    // posture_degraded / mailbox-hold / wal_append_fail deny
                    // NEW MUTATE (dispatch still gated) but must not skip a
                    // looping / pure-reasoning agent — Fiber::join would
                    // return Ok and #3208 production Cancel never fuels.
                    const bool skip_body = d.force_reason == FR::deny_storm;
                    if (skip_body) {
                        if (success_flag)
                            *success_flag = false;
                        g_orch_body_acq_deny =
                            static_cast<std::uint8_t>(aura::orch::AgentDenyClass::ScheduleGate);
                        return nullptr;
                    }
                }
            }
            if (auto* m = static_cast<CompilerMetrics*>(st->ev->compiler_metrics()))
                m->mutation_guard_try_acquire_total.fetch_add(1, std::memory_order_relaxed);
            if (st->register_soft) {
                orch_soft_boundary_enter(st->ev);
            } else {
                aura::orch::g_orch_module_stats.orch_agent_boundary_skip_pure_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            if (success_flag)
                *success_flag = true;
            return kOrchSoftTxHandle();
        };
        soft_host.release = [](void* ctx, void* handle) noexcept {
            (void)handle;
            auto* st = static_cast<OrchSoftTxState*>(ctx);
            if (st && st->register_soft)
                orch_soft_boundary_exit();
        };
        // Optional soft-path panic checkpoint (save current source).
        soft_host.save = [](void* ctx) noexcept -> bool {
            auto* st = static_cast<OrchSoftTxState*>(ctx);
            return st && st->ev ? st->ev->save_panic_checkpoint() : false;
        };
        soft_host.restore = [](void* ctx) noexcept -> bool {
            auto* st = static_cast<OrchSoftTxState*>(ctx);
            return st && st->ev ? st->ev->restore_panic_checkpoint() : false;
        };
        soft_host.clear = [](void* ctx) noexcept -> bool {
            auto* st = static_cast<OrchSoftTxState*>(ctx);
            if (st && st->ev) {
                st->ev->clear_panic_checkpoint();
                return true;
            }
            return false;
        };
        g_orch_agent_body_tx.emplace(soft_host, /*pending=*/1);
        if (g_orch_agent_body_tx->result() != aura::core::TransactionGuardResult::Acquired) {
            g_orch_agent_body_tx.reset();
            if (g_orch_body_acq_deny ==
                static_cast<std::uint8_t>(aura::orch::AgentDenyClass::ScheduleGate))
                return 2;
            return 1;
        }
        return 0;
    }
    // Issue #4086: host orch agents take a region lock only when the caller
    // declared a disjoint parallel-task region (AgentSpec region_key /
    // :region-keys / note_parallel_task_region_key). Hashing thread::id
    // minted a different shard per host thread, so both took
    // shared_lock(workspace_mtx_) and wrote the same AST. No declared key
    // stays GlobalExclusive. Policy OFF / atomic-batch still fall back
    // inside the factory (#2523 AC3). Issue #2555: both paths are
    // TransactionGuard.
    const auto declared = Evaluator::parallel_task_region_key();
    if (declared != 0 && ev->workspace_region_concurrency_enabled()) {
        g_orch_agent_body_tx.emplace(Evaluator::transaction_guard_host_for_region(*ev, declared),
                                     /*pending=*/1);
    } else {
        g_orch_agent_body_tx.emplace(Evaluator::transaction_guard_host(*ev), /*pending=*/1);
    }
    if (g_orch_agent_body_tx->result() != aura::core::TransactionGuardResult::Acquired) {
        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
            m->resource_quota_rejects_total.fetch_add(1, std::memory_order_relaxed);
            m->quota_reject_typed_total.fetch_add(1, std::memory_order_relaxed);
        }
        g_orch_agent_body_tx.reset();
        // Issue #3251: schedule-gate vs quota try-acquire (Guard already
        // evaluated the live schedule; last_would_allow is 0 on deny).
        if (aura::orch::g_orch_security_schedule_counters.last_would_allow.load(
                std::memory_order_relaxed) == 0)
            return 2;
        return 1; // typed reject — caller skips body, no panic
    }
    if (register_soft_boundary) {
        // Host path already has full Guard (depth via slot). Still count enter.
        aura::orch::g_orch_module_stats.orch_agent_boundary_entered_total.fetch_add(
            1, std::memory_order_relaxed);
        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
            m->orch_agent_boundary_entered_total.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}
extern "C" void aura_orch_agent_body_release_guard() {
    // Issue #2555: TransactionGuard dtor releases MBG / soft host.
    // Soft depth is also released via soft_host.release when handle was soft.
    // Call orch_soft_boundary_exit only if soft depth remains (legacy dual
    // path safety when TG was not constructed).
    if (g_orch_agent_body_tx) {
        g_orch_agent_body_tx->commit(); // agent body completed → commit path
        g_orch_agent_body_tx.reset();
    }
    // Drain any residual soft depth (e.g. pure-skip path or pre-#2555).
    orch_soft_boundary_exit();
}
// Issue #2118: worker steal path notes orch agent soft-boundary skip.
extern "C" void aura_orch_note_agent_steal_skipped_boundary() {
    aura::orch::g_orch_module_stats.orch_agent_steal_skipped_boundary_total.fetch_add(
        1, std::memory_order_relaxed);
    auto* ev = evaluator_for_scheduler_hooks();
    if (ev) {
        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
            m->orch_agent_steal_skipped_boundary_total.fetch_add(1, std::memory_order_relaxed);
    }
}
// Issue #2010 / #2228 / #2398: MultiFiberMailbox backpressure → OrchModuleStats.
// Strong def overrides fiber_bridge weak no-op when evaluator/orch is linked.
// send_backpressure_total is cumulative; note_mailbox_bp_recent_event feeds
// the admit "recent" gauge + last-event clock for quiet-period decay (#2398).
extern "C" void aura_orch_note_mailbox_backpressure() {
    aura::orch::g_orch_module_stats.send_backpressure_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #3566: TLS scope from MultiFiberMailbox::note_self_backpressure.
    // Empty = process bucket (Soft / "-" / unnamed test mailboxes).
    // Issue #4384: production push with an unset mailbox scope sets the
    // suppress flag so this hook does not charge that bucket.
    if (aura::serve::mf_mailbox::g_mf_mailbox_bp_suppress_process_bucket)
        return;
    aura::orch::note_mailbox_bp_recent_event(aura::serve::mf_mailbox::g_mf_mailbox_bp_note_scope,
                                             aura::serve::mf_mailbox::g_mf_mailbox_bp_note_sender);
}
// Issue #2491: TenantScope install at Fiber::resume entry from the
// fiber's assigned_tenant_id (when set + production sandbox active).
// Strong def overrides fiber_bridge weak no-op when the Evaluator
// module is linked. Holds the RAII scope in a thread_local so the
// fiber body runs under the assigned principal for its full lifetime
// (until release on yield / completion).
namespace {
    thread_local std::unique_ptr<Evaluator::TenantScope> g_fiber_tenant_scope{};
    // Issue #3668: quota TLS snapshot for the resume rebind below — the
    // yield/completion release restores the previous worker tenant so the
    // next fiber resumed on this worker does not inherit the bound tenant.
    thread_local std::uint64_t g_fiber_prev_quota_tenant{0};
    thread_local bool g_fiber_quota_tenant_bound{false};
} // namespace
extern "C" void aura_fiber_install_tenant_scope_for_resume(void* fiber_ptr) noexcept {
    if (!fiber_ptr)
        return;
    auto* f = static_cast<aura::serve::Fiber*>(fiber_ptr);
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    // Soft path: AURA_SANDBOX=off — skip force per AC5 (before mismatch
    // work; kUnsetTenant must not add TenantScope / capability lock).
    const auto mode = static_cast<std::uint8_t>(ev->effect_sandbox_mode());
    if (mode == 0 && !f->has_assigned_tenant())
        return;
    const auto assigned = f->assigned_tenant_id();
    // Issue #3525: leftover 0 (pre-inherit / test reset) is the unset
    // sentinel — do not short-circuit. JIT worker / eval-flat fibers
    // used to mute resume_had_mismatch when assigned stayed 0.
    // `if (assigned == 0)` kept as substring for #3434 AC4 linter; Off
    // already returned on mode==0 (zero extra lock).
    // Issue #3320 AC1: steal/migration resume must not observe residual
    // session grants (or a stale principal) before the first effect gate.
    // A fiber stolen while holding live session_bound grants can resume on
    // a different Evaluator host before the original outermost dtor /
    // steal-abort revoke completed. If this resume carries the steal Ok
    // marker (resume safety ticket — stamped only by
    // steal_safety_transaction on its Ok path) and the fiber still holds a
    // live session mid, take the capability lock and revoke now
    // (idempotent: a steal-complete that already ran is a no-op, AC3;
    // zero-cost when session_mid==0 or no live grants under Soft, AC4).
    if (f->has_resume_safety_ticket() && f->session_mid() != 0) {
        const auto resume_mid = f->session_mid();
        auto& reg = ::aura::core::capability::g_capability_registry();
        std::scoped_lock<std::mutex> lock(reg.mtx);
        (void)::aura::core::capability::revoke_session_grants_on_steal_or_abort_locked(
            resume_mid, /*steal=*/true, static_cast<std::uint32_t>(f->id()));
        f->clear_session_mid();
        if (aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) ==
            resume_mid) {
            aura::compiler::g_mutation_hold_live_session_mid.store(0, std::memory_order_release);
        }
    }
    // Issue #3525: unset baseline is a real principal (not mute). Ambient
    // worker tenant != 0 vs kUnsetTenant → same hard-face as a stamped
    // mismatch. Do not TenantScope(kUnsetTenant) — sentinel is not a tenant.
    // SE reason stays fiber-principal-mismatch (no new query key).
    if (assigned == 0 || assigned == aura::serve::kUnsetTenant) {
        if (ev->capability_tenant_id() != 0) {
            aura::serve::Fiber::bump_tenant_scope_mismatch();
            if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
                m->tenant_scope_mismatch_total.fetch_add(1, std::memory_order_relaxed);
            const bool hard =
                aura::compiler::typed_audit::production_defaults_active() || mode == 1 || mode == 2;
            if (hard) {
                aura::serve::Fiber::bump_tenant_scope_mismatch_hard();
                if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
                    m->tenant_scope_mismatch_hard_total.fetch_add(1, std::memory_order_relaxed);
                f->set_resume_had_mismatch(true);
                using ::aura::core::security_event::SecurityEventKind;
                using ::aura::core::security_event_wal::emit_security_event_durable;
                const auto epoch = ::aura::core::current_mutation_epoch();
                // Issue #3670: #3594 mid contract on the resume path — join
                // the live TypedMid/session mid via the SSOT. Production:
                // epoch 0 stays 0 (no phantom 1 to false-join mid=1
                // grant/session rows). Restricted/Strict without production
                // defaults keeps the legacy mid=1 observe stamp when nothing
                // is live.
                auto mid = typed_audit::join_audit_and_se_mid(0);
                if (!typed_audit::production_defaults_active() && mid == 0)
                    mid = 1;
                emit_security_event_durable(SecurityEventKind::IsolationDeny,
                                            ev->capability_tenant_id(), mid, epoch,
                                            /*effect_bits=*/0, /*op=*/"fiber-principal-mismatch",
                                            /*reason=*/"isolation-deny:fiber-principal-mismatch",
                                            /*denied=*/true,
                                            /*fiber_id=*/static_cast<std::int64_t>(f->id()));
                // Issue #4052: correlated row epoch = Mutation epoch.
                typed_audit::capture_security_correlated_audit(
                    mid, "fiber-principal-mismatch", epoch, /*denied=*/true,
                    /*target_node=*/0, static_cast<std::int64_t>(f->id()),
                    ev->capability_tenant_id()); // Issue #3903
            }
        }
        return;
    }
    // Mismatch detection: if the worker's ambient principal diverges
    // from the fiber's stamped tenant, bump the metric. The Scope
    // install itself still proceeds (mandate re-bind entry contract) —
    // #2839 adds production hard-face (hard counter + SE) so Agents
    // cannot treat soft-only mismatch as silent.
    if (ev->capability_tenant_id() != 0 && ev->capability_tenant_id() != assigned) {
        aura::serve::Fiber::bump_tenant_scope_mismatch();
        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
            m->tenant_scope_mismatch_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2839 AC3: production / Restricted multi-tenant hard face.
        // Soft (sandbox off already returned above; Sampled without
        // production defaults stays soft-only). production_defaults or
        // Restricted/Strict (mode 1/2) → hard counter + IsolationDeny SE
        // with reason fiber-principal-mismatch. TenantScope still
        // installs below so principal is re-bound to assigned.
        const bool hard =
            aura::compiler::typed_audit::production_defaults_active() || mode == 1 || mode == 2;
        if (hard) {
            aura::serve::Fiber::bump_tenant_scope_mismatch_hard();
            if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
                m->tenant_scope_mismatch_hard_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2883: set per-Fiber hard-face flag so side-effect entry
            // points (`require_effect*`, `check_and_record_effect`,
            // `grant_effect_*`) under production defaults deny the call
            // with SE reason `fiber-principal-mismatch` rather than
            // silently letting an ambient principal escape through.
            // TenantScope still installs below so principal is re-bound.
            f->set_resume_had_mismatch(true);
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            // Issue #3670: #3594 mid contract on the resume path — join the
            // live TypedMid/session mid via the SSOT. Production: epoch 0
            // stays 0 (no phantom 1 to false-join mid=1 grant/session
            // rows). Restricted/Strict without production defaults keeps
            // the legacy mid=1 observe stamp when nothing is live.
            auto mid = typed_audit::join_audit_and_se_mid(0);
            if (!typed_audit::production_defaults_active() && mid == 0)
                mid = 1;
            // Signature: kind, tenant, mid, epoch, effect_bits, op, reason, denied, fiber_id
            emit_security_event_durable(SecurityEventKind::IsolationDeny, assigned, mid, epoch,
                                        /*effect_bits=*/0, /*op=*/"fiber-principal-mismatch",
                                        /*reason=*/"isolation-deny:fiber-principal-mismatch",
                                        /*denied=*/true,
                                        /*fiber_id=*/static_cast<std::int64_t>(f->id()));
            // Correlated TypedMutationAudit trail join (same mid).
            // Issue #4052: correlated row epoch = Mutation epoch.
            typed_audit::capture_security_correlated_audit(
                mid, "fiber-principal-mismatch", epoch, /*denied=*/true,
                /*target_node=*/0, static_cast<std::int64_t>(f->id()),
                assigned); // Issue #3903
        }
    }
    // Issue #3668: bind the quota TLS next to the capability principal so
    // MutationBoundary consumes key the #3049 per-tenant map after
    // steal×resume — a worker with ambient TLS 0 must not charge tenant-7
    // mutate into the process-global bucket. quota_tenant_id_ is the
    // spawn-reserve key (#3049, stamped before the orch principal);
    // fall back to the assigned principal. Re-entry (keepalive / mailbox
    // deliver) re-binds the same tenant; the ambient snapshot is taken
    // only on first bind so release restores the true pre-resume tenant.
    // Off already returned above (mode==0) — zero extra under Soft.
    const auto qtid = f->quota_tenant_id() != 0 ? f->quota_tenant_id() : assigned;
    // Issue #5999: if a prior resume TenantScope is already active on this
    // thread, assigning `std::make_unique<TenantScope>(...)` directly
    // constructed the replacement before destroying the old scope, so the old
    // scope's release() overwrote the newly installed principal and quota TLS
    // with the stale ambient snapshot (usually 0).
    //
    // Same Evaluator + same assigned tenant (e.g. mailbox try_pop/recv
    // re-entry): keep the existing TenantScope intact (preserving its
    // pre-resume ambient snapshot and any live in-guard session grants) and
    // re-bind the Evaluator principal and quota TLS in place.
    if (g_fiber_tenant_scope && g_fiber_tenant_scope->evaluator() == ev &&
        g_fiber_tenant_scope->scope_tenant() == assigned) {
        ev->set_tenant_principal(assigned, /*name=*/std::string_view{},
                                 /*allow_cross=*/false);
        if (qtid != 0 && qtid != aura::serve::kUnsetTenant) {
            if (!g_fiber_quota_tenant_bound) {
                g_fiber_prev_quota_tenant = aura::core::resource_quota::current_quota_tenant();
                g_fiber_quota_tenant_bound = true;
            }
            aura::core::resource_quota::set_current_quota_tenant(qtid);
        }
        return;
    }
    // Different Evaluator or different tenant: release and destroy the prior
    // scope BEFORE snapshotting/binding quota TLS and installing the new
    // scope so the old scope's release() cannot clobber the replacement.
    if (g_fiber_tenant_scope) {
        g_fiber_tenant_scope->release();
        g_fiber_tenant_scope.reset();
        if (g_fiber_quota_tenant_bound) {
            aura::core::resource_quota::set_current_quota_tenant(g_fiber_prev_quota_tenant);
            g_fiber_quota_tenant_bound = false;
        }
    }
    if (qtid != 0 && qtid != aura::serve::kUnsetTenant) {
        if (!g_fiber_quota_tenant_bound) {
            g_fiber_prev_quota_tenant = aura::core::resource_quota::current_quota_tenant();
            g_fiber_quota_tenant_bound = true;
        }
        aura::core::resource_quota::set_current_quota_tenant(qtid);
    }
    // Install scope (any prior scope was already released above — #5999).
    // Issue #2839: re-bind principal to assigned even after mismatch
    // (steal / keepalive / mailbox deliver re-entry).
    g_fiber_tenant_scope =
        std::make_unique<Evaluator::TenantScope>(*ev, assigned, /*name=*/std::string_view{},
                                                 /*allow_cross=*/false);
    // Issue #3668 / #4279: TenantScope ctor calls set_tenant_principal(assigned),
    // which may bind quota TLS to `assigned`; re-apply explicit `qtid` if the
    // fiber's spawn-reserve quota tenant differs from `assigned`.
    if (qtid != 0 && qtid != aura::serve::kUnsetTenant && qtid != assigned) {
        aura::core::resource_quota::set_current_quota_tenant(qtid);
    }
}
extern "C" void* aura_fiber_tenant_scope_evaluator_for_test() noexcept {
    return g_fiber_tenant_scope ? static_cast<void*>(g_fiber_tenant_scope->evaluator()) : nullptr;
}
void Evaluator::release_thread_tenant_scope_for_this() noexcept {
    if (!g_fiber_tenant_scope || g_fiber_tenant_scope->evaluator() != this)
        return;
    g_fiber_tenant_scope->release();
    g_fiber_tenant_scope.reset();
    if (g_fiber_quota_tenant_bound) {
        aura::core::resource_quota::set_current_quota_tenant(g_fiber_prev_quota_tenant);
        g_fiber_quota_tenant_bound = false;
    }
}
extern "C" void aura_fiber_release_tenant_scope_after_yield() noexcept {
    // Release the scope first. Issue #4279: TenantScope::release restores
    // the quota TLS it snapshotted at enter (the post-#3668 bind). The
    // pre-resume ambient restore stays last so yield still returns to
    // that baseline instead of the scope snapshot.
    if (g_fiber_tenant_scope)
        g_fiber_tenant_scope->release();
    g_fiber_tenant_scope.reset();
    // Issue #3668: restore the pre-resume quota TLS (pairs with the
    // rebind in the resume install) so the next fiber on this worker
    // starts from the ambient tenant baseline, not the yielded tenant.
    if (g_fiber_quota_tenant_bound) {
        aura::core::resource_quota::set_current_quota_tenant(g_fiber_prev_quota_tenant);
        g_fiber_quota_tenant_bound = false;
    }
    // Issue #2883: clear per-resume hard-face flag on the yielding
    // fiber so a subsequent resume on a matching principal can run
    // side-effects without spurious deny from the previous resume's
    // mismatch state.
    if (aura::serve::g_current_fiber)
        aura::serve::g_current_fiber->set_resume_had_mismatch(false);
}
// Issue #4098: Fiber::resume calls this on the thread that is about to
// run the fiber. A foreign TLS boundary note (previous fiber, stolen
// off this worker) must not become the next Guard's session mid. A
// matching note is kept. A fiber that still carries session_mid is
// re-noted here so the destination thread joins that mid. Tenant is
// not stored on the fiber; a mismatch clear zeros it.
extern "C" void aura_fiber_reconcile_boundary_audit_on_resume(void* fiber_ptr) noexcept {
    if (!fiber_ptr)
        return;
    auto* f = static_cast<aura::serve::Fiber*>(fiber_ptr);
    const auto session = f->session_mid();
    if (typed_audit::g_tls_boundary_audit_noted &&
        typed_audit::g_tls_boundary_audit_mid != session) {
        typed_audit::clear_boundary_audit_mid();
    }
    if (session != 0 && !typed_audit::g_tls_boundary_audit_noted)
        typed_audit::note_boundary_audit_mid(session);
}
// Issue #4098: Fiber::resume calls this after swapcontext returns, on
// the worker the fiber just left. The next fiber scheduled here must
// not inherit this note.
extern "C" void aura_fiber_clear_boundary_audit_after_yield() noexcept {
    typed_audit::clear_boundary_audit_mid();
}
// Issue #2397: Fiber reclaim still-running / body-retired → OrchModuleStats.
// Strong defs override fiber_bridge weak no-ops when evaluator/orch is linked.
// Fiber owns the process-truth gauges; these mirrors feed query:orch-module-stats.
extern "C" void aura_orch_note_join_drain_reclaim_still_running() {
    aura::orch::g_orch_module_stats.join_drain_residual_still_running.fetch_add(
        1, std::memory_order_relaxed);
}
extern "C" void aura_orch_note_join_drain_reclaim_body_retired() {
    // still-running −1 already applied on Fiber; mirror both sides here.
    auto& g = aura::orch::g_orch_module_stats.join_drain_residual_still_running;
    auto cur = g.load(std::memory_order_relaxed);
    while (cur > 0 && !g.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed,
                                               std::memory_order_relaxed)) {
    }
    aura::orch::g_orch_module_stats.join_drain_residual_body_retired_total.fetch_add(
        1, std::memory_order_relaxed);
}
extern "C" void aura_orch_note_join_drain_reclaim_still_running_drop() {
    // Abandon path (~Fiber without body exit): gauge −1, no retired bump.
    auto& g = aura::orch::g_orch_module_stats.join_drain_residual_still_running;
    auto cur = g.load(std::memory_order_relaxed);
    while (cur > 0 && !g.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed,
                                               std::memory_order_relaxed)) {
    }
}
// Issue #2636: env opt-in flag for force-safepoint on mark_reclaimed.
// Weak default ON (preserve #2533 production behavior when orch not linked).
// When orch/evaluator is linked, this strong def reads the env once and
// caches the result. Set AURA_FORCE_FIBER_SAFEPOINT_ON_ORPHAN=0 for Soft /
// Off metric-only mode (cancel still fires, force-safepoint skipped).
extern "C" int aura_force_safepoint_on_orphan_enabled_default() {
    static const int cached = []() {
        const char* e =
            ::aura::config::raw(::aura::config::Key::AURA_FORCE_FIBER_SAFEPOINT_ON_ORPHAN);
        if (!e || *e == '\0')
            return 1; // default = production (preserve #2533 behavior)
        const std::string s(e);
        const bool enabled = !(s == "0" || s == "off" || s == "false" || s == "Off" || s == "OFF");
        return enabled ? 1 : 0;
    }();
    return cached;
}
// Issue #2636: residual body-age → OrchModuleStats mirror (called by
// fiber.cpp on body exit / dtor). Strong def bumps g_orch_module_stats
// body_age_ms_max via CAS + _sum + _samples.
extern "C" void aura_orch_note_residual_body_age_ms(std::uint64_t age_ms) {
    aura::orch::note_residual_body_age_ms(age_ms);
}
// Issue #2636: env-opt-in force-safepoint counter mirror (called by
// fiber.cpp mark_reclaimed when env flag is on).
extern "C" void aura_orch_bump_force_safepoint_on_orphan_total() {
    aura::orch::bump_force_safepoint_on_orphan_total();
}
// Issue #4299: live-abandon agents_active one-shot release. The Fiber
// (serve) consumes the transferred flag at the Done/reap edge
// (on_fiber_done / reap_orphans_now) and forwards here; the strong def
// pairs the spawn +1 with the shared saturating decrement. No new field /
// query key — same OrchModuleStats.agents_active as #4097.
extern "C" void aura_orch_release_agents_active_once() {
    aura::orch::release_agents_active_decrement_once();
}
// Returns 0 if deliverable, 1 if linear/StableNodeRef violation (drop message).
extern "C" int aura_evaluator_mailbox_linear_check(std::uint64_t from_fiber, std::uint64_t to_fiber,
                                                   const char* payload, std::size_t payload_len) {
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return 0; // no evaluator → pass-through (serve-only builds)
    std::string_view pv(payload ? payload : "", payload_len);
    return ev->probe_mailbox_linear_and_stable_refs(from_fiber, to_fiber, pv) ? 0 : 1;
}
// Issue #683: linear ownership enforcement on work-steal.
// Issue #1637: sole public C trampolines for panic checkpoint restore
// (void* signature). Bump bridge fallback counters then drive the real
// restore via yield_hook_evaluator() / optional ev_ptr cast. Bridge no
// longer defines the same C names (duplicate-symbol with #1746 rebuilds).
extern "C" void aura_note_steal_restore_fallback(void);
extern "C" void aura_note_compact_restore_fallback(void);
extern "C" void aura_note_hot_swap_restore_fallback(void);
extern "C" void aura_evaluator_post_steal_panic_restore(void* ev_ptr) {
    aura_note_steal_restore_fallback();
    auto* ev = static_cast<Evaluator*>(ev_ptr);
    if (!ev)
        ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        return;
    ev->bump_post_steal_checkpoint_restore_total();
    ev->restore_panic_checkpoint_on_fiber_resume_if_needed();
}
extern "C" void aura_evaluator_post_compact_panic_restore(void* ev_ptr) {
    aura_note_compact_restore_fallback();
    auto* ev = static_cast<Evaluator*>(ev_ptr);
    if (!ev)
        ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        return;
    ev->bump_post_compact_checkpoint_restore_total();
    ev->restore_panic_checkpoint_on_arena_compact_if_needed();
}
extern "C" void aura_evaluator_hot_swap_panic_restore(void* ev_ptr) {
    aura_note_hot_swap_restore_fallback();
    auto* ev = static_cast<Evaluator*>(ev_ptr);
    if (!ev)
        ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        return;
    ev->bump_post_hot_swap_checkpoint_restore_total();
    ev->restore_panic_checkpoint_on_hot_swap_if_needed();
}
// Issue #812: steal+arena+GC coordination hooks
extern "C" void aura_evaluator_bump_steal_arena_yield() {
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    ev->bump_steal_arena_yield_during_compact();
}
extern "C" void aura_evaluator_bump_steal_outermost_enforced() {
    auto* ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    ev->bump_steal_outermost_only_enforced();
}
// Issue #1641: C trampolines for Scheduler/Worker steal observability
// (serve/*.cpp cannot name Evaluator / import the module).
extern "C" void aura_evaluator_bump_boundary_held_steal_safe() {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    ev->bump_boundary_held_steal_safe_total();
}
extern "C" void aura_evaluator_bump_steal_mutation_boundary_deferred() {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    ev->bump_steal_mutation_boundary_deferred_total();
}
extern "C" void aura_evaluator_bump_starvation_mitigated_for_boundary() {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        ev = evaluator_for_scheduler_hooks();
    if (!ev)
        return;
    ev->bump_starvation_mitigated_for_boundary_count();
}
extern "C" void aura_evaluator_probe_linear_on_steal() {
    auto* ev = Evaluator::yield_hook_evaluator();
    if (!ev)
        return;
    // Issue #6040: same fiber-transition compaction hazard as
    // aura_evaluator_resume_fiber_migration; keep the steal probe linear-only.
    // Issue #1490: full linear + re-pin path (includes probe_linear).
    ev->probe_and_repin_linear_on_steal();
    ev->bump_steal_linear_probe_on_success();
    ev->bump_concurrent_safety_steal_boundary_success();
    // Issue #1127: paired snapshot under acquire fence.
    aura::util::thread_fence(std::memory_order_acquire);
    const auto defuse_v = ev->defuse_version_snapshot();
    const auto bridge_e = ev->current_bridge_epoch();
    // Issue #3813: dual-track — C-bridge and table sampled independently.
    if (aura_aot_probe_checkpoint_version(defuse_v, bridge_e, aura_aot_func_table_epoch())) {
        aura_aot_record_deopt_on_steal();
        ev->bump_concurrent_safety_aot_reload_at_guard();
    }
}
// Issue #2203 / #2314 / #2351 / #2377 / #2510 / #2546 / #2552 / #2609:
// single mandatory steal-complete entry. Called from WorkerThread::try_steal_from
// on every successful cross-worker steal (strong symbol linked). Production
// multi-worker MUST link this strong def (Issue #2377) — weak no-op / null ABI
// is fail-closed under production.
//
// ── steal-complete transaction (one atomic migration path; do not reorder) ──
//   1. Publish mutation_stack / yield-CP handoff (acquire touch)
//   2. Panic orphan clear for previous host (#2203 clear_gc_defer_for_evaluator)
//      + bit reconcile
//   3. Residual GcDefer interlock when snapshot != 0 (#2314)
//   4. LayoutStamp dual-check when stamp set (#2351 / #2510):
//        Soft mismatch → metric + deopt continue
//        Hard/production mismatch → hard-fail (cancel + Done); no Ready enqueue
//   5. Issue #2510: forced transactional restamp on success path
//        (refresh_stale_frames_after_steal + StableNodeRef provenance restamp)
//   5b. Issue #2552: type OccurrenceGoal + type_dep joint epoch fence
//        (only on success; skipped after hard-fail)
//   6. Escape-gate clear (#2507)
//   7. Linear probe + outermost-enforced metrics
//   8. Issue #2546: hard-AND residual GcDeferReason == 0 on success path
//        force_clear residual if non-zero; if still non-zero under Hard →
//        cancel + Done (same fail-closed shape as LayoutStamp hard-fail).
//        Soft: leftover metric only, no cancel. Zero cost when already 0.
//   9. Issue #2609: hard-AND residual + linear force authority + type fence
//        (extends #2546; pure evaluate_linear_type_provenance_hard_and).
//        Soft: soft-observe metric only. Zero cost when all axes clean.
// Soft: steps 3–4 free when residual zero / stamp unset (relaxed loads).
// Does NOT clear resume_layout_stamp (resume dual-check retains it — #2351).
// Does NOT reemit / SoftEnter (leave to Guard / #2114).
// Issue #2955: strong-identity marker for production ABI self-check.
// Weak stub in fiber_bridge returns 0; this strong def wins when linked.
extern "C" int aura_abi_strong_steal_complete_v(void) noexcept {
    return 1;
}
// Issue #2955: mutation boundary held is defined strong in this TU.
extern "C" int aura_abi_strong_mutation_held_v(void) noexcept {
    return 1;
}
// Issue #3275: tenant-scope resume ABI is defined strong in this TU
// (aura_fiber_install_tenant_scope_for_resume / release above). Weak stub
// in fiber_bridge returns 0; production self-check requires this marker
// == 1 so a link set that resolves the weak no-op fails at startup
// instead of silently bypassing fiber-resume principal rebind.
extern "C" int aura_abi_strong_tenant_scope_resume_v(void) noexcept {
    return 1;
}
// Issue #3343: steal linear-probe ABI is defined strong in this TU
// (aura_evaluator_probe_linear_on_steal above). Weak stub in
// fiber_bridge returns 0; production self-check requires this marker
// == 1 so a link set that resolves the empty no-op fails at startup
// instead of silently skipping ownership probe + escape clear.
extern "C" int aura_abi_strong_probe_linear_on_steal_v(void) noexcept {
    return 1;
}
// Issue #3419: JIT typed-entry ABI is defined strong in this TU (same
// home as #3343 probe-linear). Weak stubs in fiber_bridge /
// aura_jit_bridge_stub return 0; production self-check requires this
// marker == 1 so a link set that resolves only the stub fails at
// startup instead of silently treating a weak OK-return as production.
extern "C" int aura_abi_strong_ir_typed_entry_v(void) noexcept {
    return 1;
}
extern "C" void aura_evaluator_on_steal_complete(void* fiber_ptr) noexcept {
    // Always count the steal-complete entry (even with null fiber).
    // Issue #3779: single SSOT bump for Agent-visible steal_complete_total —
    // gc_hooks (process) + AdaptiveStealStats + CompilerMetrics mirror when a
    // scheduler evaluator is live. Mid-body conditional bumps removed so
    // (engine:metrics :group) cannot lag query hashes that read gc_hooks.
    aura::gc_hooks::g_steal_complete_total.fetch_add(1, std::memory_order_relaxed);
    aura::serve::metrics::adaptive_steal_stats().steal_complete_total.fetch_add(
        1, std::memory_order_relaxed);
    if (auto* ev = evaluator_for_scheduler_hooks()) {
        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
            m->steal_complete_total.fetch_add(1, std::memory_order_relaxed);
    }
    auto* fiber = static_cast<aura::serve::Fiber*>(fiber_ptr);
    // Issue #3967: mark steal even when mailbox_ is still null so the
    // attach-time held_ref walk can tell steal from a no-steal race.
    if (fiber)
        fiber->note_steal_complete_for_held_ref();
    // Issue #3048: revoke session grants bound to this fiber's captured
    // outermost mid independent of Guard lifetime (steal may cancel /
    // Done the fiber before dtor). Zero cost when mid==0 or no live
    // session grants (registry early-out, AC4). Double-revoke with
    // later Guard dtor is a no-op (AC3).
    // Issue #3799: Fiber::id required — never fiber_id=0 mid-only under
    // Restricted+MT (peer outermost collateral).
    if (fiber) {
        const auto mid = fiber->session_mid();
        if (mid != 0) {
            // Issue #3209: mark_stolen → revoke → clear victim mid under
            // registry lock so resume consume cannot observe a live grant.
            auto& reg = ::aura::core::capability::g_capability_registry();
            std::scoped_lock<std::mutex> lock(reg.mtx);
            (void)::aura::core::capability::revoke_session_grants_on_steal_or_abort_locked(
                mid, /*steal=*/true, static_cast<std::uint32_t>(fiber->id()));
            fiber->clear_session_mid();
            if (aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) ==
                mid) {
                aura::compiler::g_mutation_hold_live_session_mid.store(0,
                                                                       std::memory_order_release);
            }
        }
    }
    void* prev_eval_id = nullptr;
    if (fiber) {
        // (1) mutation_stack_storage_ handoff: fiber already carries the
        // pointer across steal (#588/#1992). Touch under acquire so the
        // thief worker observes a published storage after the push.
        (void)fiber->mutation_stack_ptr();
        (void)fiber->yield_checkpoint_ptr();
        // Prefer yield-checkpoint evaluator_id (previous host at yield).
        if (void* yp = fiber->yield_checkpoint_ptr()) {
            auto& ystack = fiber_stack_pool_detail::yield_stack_from_ptr(yp);
            if (!ystack.empty())
                prev_eval_id = ystack.back().evaluator_id;
        }
    }
    // Issue #3850: set when production early-clears prev CP so Ok-path
    // cleared_on_steal_ok_total still bumps after hard_failed is known.
    bool panic_cp_cleared_early = false;
    if (prev_eval_id != nullptr) {
        // Issue #3850: production clears live PanicCheckpoint BEFORE orphan
        // defer drain so Moving densify cannot observe defer=false + CP=true
        // (aligns with compact_sweep's has_panic_checkpoint OR-gate). Soft:
        // leave CP (observe-only leftover; Moving still soft-gates via
        // evaluator_has_panic_checkpoint_probe). clear_panic_checkpoint also
        // releases that eval's panic defer — subsequent clear_gc_defer is
        // idempotent. Later #2667/#2710/#2890 blocks remain (no-op if cleared).
        {
            const bool production_hard =
                aura::compiler::typed_audit::production_defaults_active() ||
                aura::gc_hooks::panic_contract_hard_pref_v_read() == 1;
            const auto prev_addr = reinterpret_cast<std::uintptr_t>(prev_eval_id);
            if (production_hard && prev_addr > 0x100000ull) {
                auto* prev_ev = static_cast<Evaluator*>(prev_eval_id);
                if (prev_ev->has_panic_checkpoint()) {
                    prev_ev->clear_panic_checkpoint();
                    panic_cp_cleared_early = true;
                    aura::gc_hooks::g_panic_checkpoint_cleared_on_steal_total.fetch_add(
                        1, std::memory_order_relaxed);
                    // Cross-eval only: same face as #2890 residual cleared
                    // (same-eval continuity accounted via #2710 ok_total).
                    if (prev_ev != evaluator_for_scheduler_hooks()) {
                        aura::gc_hooks::g_residual_defer_steal_checkpoint_cleared_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            }
        }
        // (2) Issue #2203 / #2296: orphan Panic clear + bit reconcile.
        const auto cleared = aura::gc_hooks::clear_gc_defer_for_evaluator(prev_eval_id);
        const auto reconciled = aura::gc_hooks::reconcile_gc_defer_bits_after_clear();
        if (cleared > 0) {
            aura::gc_hooks::g_gc_defer_orphan_cleared_on_steal_total.fetch_add(
                cleared, std::memory_order_relaxed);
            // Mirror into CompilerMetrics when a scheduler evaluator is live
            // (Agent dashboards that already read gc_defer_orphan_cleared_total).
            if (auto* ev = evaluator_for_scheduler_hooks()) {
                if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                    m->gc_defer_orphan_cleared_total.fetch_add(cleared, std::memory_order_relaxed);
                    m->gc_defer_orphan_cleared_on_steal_total.fetch_add(cleared,
                                                                        std::memory_order_relaxed);
                    // steal_complete_total: Issue #3779 entry SSOT (not here)
                    if (reconciled > 0)
                        m->mutation_boundary_residual_defer_bit_reconcile_total.fetch_add(
                            reconciled, std::memory_order_relaxed);
                }
            }
        } else if (reconciled > 0) {
            // Issue #3779: steal_complete_total already bumped at entry SSOT.
            if (auto* ev = evaluator_for_scheduler_hooks()) {
                if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
                    m->mutation_boundary_residual_defer_bit_reconcile_total.fetch_add(
                        reconciled, std::memory_order_relaxed);
            }
        }
        // (3) Issue #2314: residual defer interlock — after Panic clear,
        // if defer_reasons_snapshot() != 0, force residual clear. AC4:
        // zero cost when snapshot is zero (single relaxed load).
        // Idempotent (force_clear_residual_defer_for_evaluator is atomic).
        // Issue #3824: helper keeps MutationHold armed while another
        // fiber's outermost Guard is still live (foreign clear refuse).
        if (aura::gc_hooks::defer_reasons_snapshot() != 0) {
            if (auto* ev = evaluator_for_scheduler_hooks()) {
                const auto r = aura::gc_hooks::force_clear_residual_defer_for_evaluator(
                    static_cast<void*>(ev));
                if (r.panic_depth_cleared > 0 || r.bits_reconciled > 0 || r.hold_released) {
                    aura::gc_hooks::g_residual_defer_cleared_on_steal_total.fetch_add(
                        1, std::memory_order_relaxed);
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                        m->residual_defer_cleared_on_steal_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (r.panic_depth_cleared > 0)
                            m->gc_defer_orphan_cleared_total.fetch_add(r.panic_depth_cleared,
                                                                       std::memory_order_relaxed);
                        if (r.bits_reconciled > 0)
                            m->mutation_boundary_residual_defer_bit_reconcile_total.fetch_add(
                                r.bits_reconciled, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
    // Issue #3779: steal_complete_total already bumped at entry (gc_hooks /
    // AdaptiveStealStats / CompilerMetrics mirror) — no mid-body re-bump.
    // (4) Issue #2351 / #2510: LayoutStamp dual-check at steal-complete
    // (before fiber is pushed local / resumed). Zero cost when no stamp
    // set (single has_resume_layout_stamp load). Does NOT clear the stamp
    // — resume path (#2250) still dual-checks and clears (defense in depth).
    bool hard_failed = false;
    if (fiber) {
        if (fiber->has_resume_layout_stamp()) {
            if (auto* ev = evaluator_for_scheduler_hooks()) {
                const auto cur = ev->current_layout_stamp();
                // Issue #2519: full 8-field equality (not core-6).
                const auto stored = layout_stamp_from_fiber_resume(*fiber);
                const bool mismatch = !stored.is_fully_fresh(cur);
                if (mismatch) {
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                        m->layout_stamp_steal_mismatch_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                        if (fiber->resume_shape_version() != cur.shape_version)
                            m->shape_version_fence_reject_total.fetch_add(
                                1, std::memory_order_relaxed);
                        if (fiber->resume_ir_soa_generation() != cur.ir_soa_generation)
                            m->ir_generation_fence_hit_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    }
                    // Same fail-closed signal as resume fence (#2250): force
                    // dual-path scan + AOT deopt so generation-behind native
                    // code cannot run after steal.
                    ev->scan_live_closures_for_linear_captures(true, std::false_type{});
                    // Issue #2353: stamp mismatch implies densify may have
                    // moved objects on the previous host — run unified
                    // Linear+Type revalidate (ownership enforce + dual-path)
                    // complementary to pin verify / #2341 object-axis.
                    // AC3: only on mismatch path (matching stamp → skip).
                    (void)ev->run_post_densify_linear_type_revalidate(
                        /*had_moving_densify=*/true);
                    aura_aot_record_deopt_on_steal();
                    ev->bump_concurrent_safety_aot_reload_at_guard();
                    // Issue #2510 AC2/AC3: under Hard/production, mark fiber
                    // failed so worker must not enqueue Ready. Soft
                    // (AURA_STEAL_SNAPSHOT_SOFT=1, production Soft ignored
                    // via #2372) continues with metric + deopt only.
                    if (aura::serve::is_steal_snapshot_hard_mode()) {
                        aura::serve::Fiber::bump_steal_snapshot_hard_fail();
                        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                            m->steal_complete_layout_hard_fail_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                        fiber->request_cancel();
                        fiber->set_state(aura::serve::FiberState::Done);
                        hard_failed = true;
                    }
                }
            }
        } else {
            // AC2 observability: MB-yielded fiber expected Phase-5 stamp but
            // has none (yield checkpoint had_active_boundary or last yield
            // was MutationBoundary). Soft metric only — resume still safe.
            bool expected_stamp = false;
            if (void* yp = fiber->yield_checkpoint_ptr()) {
                auto& ystack = fiber_stack_pool_detail::yield_stack_from_ptr(yp);
                if (!ystack.empty() && ystack.back().had_active_boundary)
                    expected_stamp = true;
            }
            if (!expected_stamp &&
                fiber->last_yield_reason() == aura::serve::YieldReason::MutationBoundary)
                expected_stamp = true;
            if (expected_stamp) {
                if (auto* ev = evaluator_for_scheduler_hooks()) {
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                        m->layout_stamp_steal_missing_total.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
    // (5) Issue #2510: transactional EnvFrame + provenance restamp on the
    // success path (sole restamp entry for successful steal under strong
    // ABI). Skipped after hard-fail so generation-behind fiber never gets
    // a green restamp that would look Ready-safe. Idempotent with resume
    // refresh_after_fiber_migration (#2194). Does NOT clear layout stamp.
    // Issue #2609: track type fence application for hard-AND (vacuous true
    // when no live evaluator — Soft zero cost / no TC).
    bool type_fence_applied = true;
    if (fiber && !hard_failed) {
        if (auto* ev = evaluator_for_scheduler_hooks()) {
            type_fence_applied = false;
            const auto hint_env = fiber->resume_env_hint();
            const auto expected_epoch = fiber->resume_bridge_epoch_hint();
            (void)ev->refresh_stale_frames_after_steal(hint_env, expected_epoch);
            // Issue #2362: EnvFrameRef ownership across steal (OOB drop /
            // gen advanced → transfer_to). Soft free when live set empty.
            ev->sync_live_env_frame_refs_ownership();
            // Issue #3019: steal-complete uses the unified restamp entry.
            (void)ev->unified_restamp_after_boundary(Evaluator::UnifiedRestampSite::StealComplete);
            if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                m->steal_complete_restamp_total.fetch_add(1, std::memory_order_relaxed);
            }
            // (5b) Issue #2552: joint type freshness fence after successful
            // LayoutStamp/provenance restamp. Soft free when no live TC.
            // Hard-fail path above skips this (AC2: goals preserved).
            ev->note_type_freshness_after_steal_or_densify();
            type_fence_applied = true; // fence entry ran (same-epoch advance ok)
        }
    }
    // (6) Issue #2507 / #3171: invalidate OwnershipEscapeSummary / MoveOp
    // elision gate for the stolen eval (and previous host when known).
    // Steal may leave a live summary under an un-advanced cache_epoch —
    // clear by metrics* identity (all cow_gen) so next lower cannot
    // stale-elide. unified_restamp already dropped this eval's keys
    // (#3171); this site still bumps the #2507 path counter and covers
    // prev_eval_id (cross-eval handoff). Soft: single map walk; free
    // when no matching entries.
    //
    // Production yield checkpoints store a live Evaluator* as evaluator_id.
    // Opaque GC-key tokens (tests / foreign arms) must NOT be cast to
    // Evaluator* — only clear escape-gate when prev equals a live hooks
    // evaluator or when prev is the current hooks host (already handled).
    {
        auto clear_for_ev = [](Evaluator* ev) noexcept {
            if (!ev)
                return;
            if (void* m = ev->compiler_metrics())
                aura::compiler::note_escape_gate_clear_on_steal(m);
        };
        auto* live = evaluator_for_scheduler_hooks();
        if (live)
            clear_for_ev(live);
        // Previous host: only safe when checkpoint stored a real Evaluator*
        // that is still the live hooks evaluator (same process host). When
        // prev is a distinct live host it is still an Evaluator* under the
        // production contract; cast only when non-null and not already live.
        if (prev_eval_id != nullptr && prev_eval_id != static_cast<void*>(live)) {
            // Best-effort: production hosts are real Evaluators. Skip if the
            // pointer is clearly non-heap (low canonical addresses used as
            // synthetic GC keys in tests, e.g. 0x2203A00x).
            const auto addr = reinterpret_cast<std::uintptr_t>(prev_eval_id);
            if (addr > 0x100000ull)
                clear_for_ev(static_cast<Evaluator*>(prev_eval_id));
        }
    }
    // (7) Fold linear + outermost metrics into the same transaction so
    // worker never needs the legacy N-call residual-less path under a
    // full link (#2377). Weak stubs remain for light binaries only.
    // Skip on hard-fail — fiber is Done, no Ready run.
    if (!hard_failed) {
        aura_evaluator_probe_linear_on_steal();
        aura_evaluator_bump_steal_outermost_enforced();
    }
    // (8) Issue #2546: hard-AND residual GcDeferReason == 0 on success path.
    // After LayoutStamp dual-check + restamp + linear probe, residual must
    // be clear under Hard/production (same fail-closed shape as LayoutStamp
    // mismatch / pin_contract_held). Soft / AURA_STEAL_SNAPSHOT_SOFT: metric
    // only — no cancel. Happy path (already zero): one relaxed load.
    // Next to existing #2314 residual clear (step 3) — final re-check after
    // recovery work may re-arm bits under concurrent pressure.
    if (fiber && !hard_failed) {
        // Issue #2546 + #2846: residual hard-AND + residual-after-exit closed
        // loop. Production/Hard force-clears via close_residual_defer_after_exit;
        // Soft observes leftover. Zero cost when residual already 0.
        if (aura::gc_hooks::residual_defer_leftover()) {
            void* clear_id = prev_eval_id;
            if (auto* ev = evaluator_for_scheduler_hooks()) {
                if (clear_id == nullptr)
                    clear_id = static_cast<void*>(ev);
                const bool production_force = aura::serve::is_steal_snapshot_hard_mode();
                // #2846 sole residual-after-exit gate on steal-complete
                // (force_clear + after-exit counter when residual seen).
                // Issue #2975: leftover predicate shared with outermost exit.
                const auto after =
                    aura::gc_hooks::close_residual_defer_after_exit(clear_id, production_force);
                // #2931: after-exit detections are production-only (Soft
                // observe lands in residual_defer_steal_soft_leftover_total
                // in the re-check below).
                if (production_force && after.residual_seen) {
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
                        m->residual_defer_after_exit_total.fetch_add(1, std::memory_order_relaxed);
                }
                // #2546 / #2931 closed loop: count the clear when the
                // production clear RAN, not only when it did work — a
                // concurrent drain between the residual snapshot and the
                // force-clear would otherwise leave a production detection
                // unmatched by any clear (soak-gate flake). Did-work
                // sub-accounting stays keyed on the individual fields.
                if (production_force) {
                    aura::gc_hooks::g_residual_defer_cleared_on_steal_total.fetch_add(
                        1, std::memory_order_relaxed);
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                        m->residual_defer_cleared_on_steal_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (after.clear.panic_depth_cleared > 0)
                            m->gc_defer_orphan_cleared_total.fetch_add(
                                after.clear.panic_depth_cleared, std::memory_order_relaxed);
                        if (after.clear.bits_reconciled > 0)
                            m->mutation_boundary_residual_defer_bit_reconcile_total.fetch_add(
                                after.clear.bits_reconciled, std::memory_order_relaxed);
                    }
                }
            }
        }
        // Hard-AND: residual still non-zero after force_clear?
        // Issue #2975: same leftover predicate as outermost Guard exit.
        if (aura::gc_hooks::residual_defer_leftover()) {
            if (aura::serve::is_steal_snapshot_hard_mode()) {
                // Production / Hard: cancel fiber — worker must not enqueue Ready.
                aura::gc_hooks::g_residual_defer_steal_hard_fail_total.fetch_add(
                    1, std::memory_order_relaxed);
                if (auto* ev = evaluator_for_scheduler_hooks()) {
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                        m->residual_defer_steal_hard_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        // Feed lifetime / mutation-concurrency health residual axis.
                        m->mutation_boundary_residual_defer_hard_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        // Issue #2609: combined hard-AND residual axis.
                        m->steal_densify_linear_type_hard_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        m->steal_densify_linear_type_fail_residual_total.fetch_add(
                            1, std::memory_order_relaxed);
                        m->steal_densify_linear_type_last_fail_axis.store(
                            static_cast<std::uint8_t>(
                                Evaluator::LinearTypeProvenanceAxis::ResidualGcDefer),
                            std::memory_order_relaxed);
                    }
                }
                fiber->request_cancel();
                fiber->set_state(aura::serve::FiberState::Done);
                hard_failed = true;
            } else {
                // Soft: residual left uncleared — metric only, no cancel (AC3).
                aura::gc_hooks::g_residual_defer_steal_soft_leftover_total.fetch_add(
                    1, std::memory_order_relaxed);
                if (auto* ev = evaluator_for_scheduler_hooks()) {
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
                        m->steal_densify_linear_type_soft_observe_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
        }
        // Issue #2667: production / Hard path — clear live PanicCheckpoint
        // on the residual Eval + release panic defer so GC is not
        // permanently armed across the steal boundary. Mirrors the
        // PanicCheckpointGuard dtor #1727 cross-evaluator clear path.
        // Soft / dev_off: no action (preserve Soft semantics; panic defer
        // stays armed — observed via PanicDeferDensifyAudit #2598).
        // Issue #2710: production / AURA_PANIC_CONTRACT=hard also clears
        // on the Ok path (steal successfully enqueued) — closes the
        // residual half-open loop where a stolen fiber with a live
        // PanicCheckpoint could enqueue Ready without clearing the
        // previous Eval's GC arm. Bumps g_panic_checkpoint_cleared_on_steal_ok_total
        // (additive) on Ok path; existing g_panic_checkpoint_cleared_on_steal_total
        // continues to bump on the hard_failed path (regression on #2667).
        if (prev_eval_id != nullptr) {
            const bool production_hard =
                aura::compiler::typed_audit::production_defaults_active() ||
                aura::gc_hooks::panic_contract_hard_pref_v_read() == 1;
            if (auto* ev = evaluator_for_scheduler_hooks()) {
                if (ev->has_panic_checkpoint()) {
                    if (production_hard) {
                        ev->clear_panic_checkpoint();
                        aura::gc_hooks::g_panic_checkpoint_cleared_on_steal_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (!hard_failed) {
                            aura::gc_hooks::g_panic_checkpoint_cleared_on_steal_ok_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                    // Soft / dev_off / unset: no action — preserve Soft
                    // ergonomics; panic defer stays armed (observed via
                    // PanicDeferDensifyAudit #2598).
                }
            }
            // Issue #3850: early production CP clear still needs Ok-path
            // accounting once hard_failed is known (#2710 ok_total).
            if (panic_cp_cleared_early && !hard_failed) {
                aura::gc_hooks::g_panic_checkpoint_cleared_on_steal_ok_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            // Issue #2890: cross-fiber steal residual — the stolen fiber's
            // PanicCheckpointHost lives on the PREVIOUS host evaluator
            // (prev_eval_id), not necessarily the current scheduler eval
            // (which the #2667/#2710 block above clears). Under production
            // (#2853 residual policy lock / production defaults / panic
            // contract hard) force-clear the previous host's checkpoint +
            // release panic defer so GC is not permanently armed across the
            // steal boundary (no starvation until a later residual path).
            // Soft / no checkpoint / opaque non-Evaluator prev id: zero
            // extra work (AC2 observe-only). Transfer accounting: when the
            // checkpoint survives because the prev host IS the current
            // scheduler eval (same-eval steal continuity), bump the
            // transfer counter instead of double-clearing (AC3 no
            // double-clear — the #2667 block already handled that case).
            {
                const bool residual_policy_locked =
                    aura::serve::production_residual_policy_locked();
                const bool production_force =
                    aura::compiler::typed_audit::production_defaults_active() ||
                    aura::gc_hooks::panic_contract_hard_pref_v_read() == 1 ||
                    residual_policy_locked;
                const auto prev_addr = reinterpret_cast<std::uintptr_t>(prev_eval_id);
                if (production_force && prev_addr > 0x100000ull) {
                    auto* prev_ev = static_cast<Evaluator*>(prev_eval_id);
                    auto* cur_ev = evaluator_for_scheduler_hooks();
                    if (prev_ev != cur_ev && prev_ev->has_panic_checkpoint()) {
                        prev_ev->clear_panic_checkpoint();
                        aura::gc_hooks::g_residual_defer_steal_checkpoint_cleared_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (auto* sm = static_cast<CompilerMetrics*>(prev_ev->compiler_metrics()))
                            sm->residual_defer_after_exit_total.fetch_add(
                                1, std::memory_order_relaxed);
                    } else if (prev_ev == cur_ev && prev_ev->has_panic_checkpoint()) {
                        // Same-eval steal continuity: the #2667/#2710 block
                        // above already cleared + accounted; do NOT
                        // double-clear (AC3). Record the transfer so Agents
                        // see the checkpoint crossed the steal boundary
                        // intact (additive observability).
                        aura::gc_hooks::g_residual_defer_steal_checkpoint_transfer_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
    // (9) Issue #2609: hard-AND residual (already 0 here) + linear force
    // authority + type fence. Extends #2546 so steal-complete cannot leave
    // half-green linear sticky / skipped type fence under Hard/production.
    // Soft: observe-only (align #2546 Soft leftover). Zero cost when clean.
    if (fiber && !hard_failed) {
        if (auto* ev = evaluator_for_scheduler_hooks()) {
            const bool residual_zero = !aura::gc_hooks::residual_defer_leftover();
            const auto axis =
                ev->evaluate_linear_type_provenance_hard_and(residual_zero, type_fence_applied);
            if (axis != Evaluator::LinearTypeProvenanceAxis::Ok) {
                if (aura::serve::is_steal_snapshot_hard_mode()) {
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
                        m->steal_densify_linear_type_hard_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        m->steal_densify_linear_type_last_fail_axis.store(
                            static_cast<std::uint8_t>(axis), std::memory_order_relaxed);
                        if (axis == Evaluator::LinearTypeProvenanceAxis::LinearForcePending)
                            m->steal_densify_linear_type_fail_linear_total.fetch_add(
                                1, std::memory_order_relaxed);
                        else if (axis == Evaluator::LinearTypeProvenanceAxis::TypeFenceMiss)
                            m->steal_densify_linear_type_fail_type_fence_total.fetch_add(
                                1, std::memory_order_relaxed);
                        else if (axis == Evaluator::LinearTypeProvenanceAxis::ResidualGcDefer)
                            m->steal_densify_linear_type_fail_residual_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                    fiber->request_cancel();
                    fiber->set_state(aura::serve::FiberState::Done);
                    hard_failed = true;
                } else {
                    if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics()))
                        m->steal_densify_linear_type_soft_observe_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
        }
    }
    // Issue #3438 / #4031 (refines Issue #3249 steal hard-fail drain): steal
    // mid-Guard hard-fail abandons the victim stack and drains SCOPED —
    // same single audit face as post-join reclaim
    // (unpin_linear_roots_scoped_for_fiber): the victim's outermost-Guard
    // enter keep (still armed — its dtor never ran) preserves sibling
    // fibers' live linear roots. Happy-path steal: fiber still live —
    // Guard dtor owns the drain. No victim fiber: owner-scoped nullptr
    // only (#4031 — never process-wide).
    if (hard_failed) {
        if (fiber)
            (void)aura::serve::unpin_linear_roots_scoped_for_fiber(fiber);
        else
            (void)aura::core::lifetime::unpin_linear_roots_owned_by(nullptr);
    }
    // Issue #3111: post-steal re-validate held_ref messages in this fiber's
    // mailbox. Under production + a stolen fiber that owns (or is attached
    // to) a mailbox with held_ref messages, the post-steal generation may
    // not match the token that was stamped at push time — re-validate or
    // force the message back through the handoff gate so consumers see
    // HandoffRequired instead of a silent stale StableNodeRef (AC1).
    // Soft / sandbox=off: counter bumps only; may still deliver (AC3).
    // Quiet path: zero new cost (single atomic load on
    // held_ref_post_steal_check_total).
    if (aura::compiler::typed_audit::production_defaults_active() && fiber_ptr) {
        // Issue #3369: actual walk now wired (was counter-only). Walks the
        // fiber's primary mailbox under mu_, clears handoff_completed per
        // pending held_ref message, and bumps held_ref_stale_after_steal_total
        // (one per cleared message). The post-steal state may have moved
        // the fiber's execution context (new worker / new Evaluator), so
        // any pre-steal held_ref token is potentially stale. Issue #3565:
        // recv/pop now refuse a successful payload when the stamp is
        // clear (push-only gate was not enough). Quiet path: mailbox()
        // null or empty queue → walk is a single lock + range-for with
        // no body.
        // Issue #4506: the walk must also see the mailbox the fiber is
        // parked on — a per-ask reply mailbox is never attach()ed, so
        // Fiber::mailbox_ stays the body mailbox (or null) and a held_ref
        // reply already queued there kept its stamp through the steal;
        // agent_ask then returned the stale stable-ref as ok. Same clear
        // + counter as the primary walk; a post-steal push with a fresh
        // stamp stays deliverable (the walk only clears what was queued
        // when on_steal_complete ran). Soft / Off: block not reached.
        auto clear_pending_held_ref_stamp = [](auto& m) {
            if (m.handoff_completed) {
                m.handoff_completed = false;
                ::aura::serve::mf_mailbox::bump_held_ref_stale_after_steal();
            }
        };
        auto* primary_mb = fiber->mailbox();
        if (primary_mb)
            primary_mb->for_each_pending_held_ref_for_fiber(fiber, clear_pending_held_ref_stamp);
        if (auto* parked_mb = aura::serve::mf_mailbox::fiber_parked_mailbox(fiber->id());
            parked_mb && parked_mb != primary_mb)
            parked_mb->for_each_pending_held_ref_for_fiber(fiber, clear_pending_held_ref_stamp);
        ::aura::serve::mf_mailbox::revalidate_held_ref_after_steal();
    }
}
// Issue #2203: test-only helper — seed fiber yield-checkpoint evaluator_id
// (previous host) then invoke steal-complete. Production steal path gets
// evaluator_id from checkpoint_yield_boundary at real yield time.
extern "C" void aura_evaluator_test_seed_yield_cp_and_steal_complete(void* fiber_ptr,
                                                                     void* eval_id) noexcept {
    auto* fiber = static_cast<aura::serve::Fiber*>(fiber_ptr);
    if (!fiber)
        return;
    auto* stack = fiber_stack_pool_detail::ensure_yield_stack_ptr(fiber);
    if (!stack)
        return;
    Evaluator::YieldBoundaryCheckpoint cp;
    cp.evaluator_id = eval_id;
    cp.had_active_boundary = true;
    cp.thread_id = std::this_thread::get_id();
    stack->push_back(std::move(cp));
    aura_evaluator_on_steal_complete(fiber);
}
// Issue #2310: per-CompilerMetrics force-deopt bumper. Mirrors the
// C ABI hook in aura_jit_bridge.cpp + strong def in this TU.
void Evaluator::bump_steal_snapshot_mismatch_force_deopt_total() noexcept {
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        m->steal_snapshot_mismatch_force_deopt_total.fetch_add(1, std::memory_order_relaxed);
    }
}
std::uint64_t Evaluator::steal_snapshot_mismatch_force_deopt_total() noexcept {
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        return m->steal_snapshot_mismatch_force_deopt_total.load(std::memory_order_relaxed);
    }
    return 0;
}
// Issue #2310: fail-closed force-deopt on steal snapshot inconsistency.
// Strong def here bumps per-CompilerMetrics counter when scheduler
// evaluator is live + runs refresh_after_fiber_migration on the fiber
// under exclusive recovery. Production default; opt-out via
// AURA_STEAL_SNAPSHOT_SOFT=1 at call sites (worker.cpp + this TU's
// refresh AC2 re-sample). aura_jit_bridge.cpp provides file-level
// atomic fallback for light binaries (test_concurrent / test_issue_*
// without evaluator TU linked). fiber_bridge.cpp weak no-op is the
// third tier. In production the strong def wins (fiber_bridge.cpp
// weak loses).
extern "C" void aura_force_deopt_on_steal_snapshot_mismatch(void* fiber_ptr) noexcept {
    // Always bump the per-CompilerMetrics counter (when Evaluator linked).
    if (auto* ev = evaluator_for_scheduler_hooks()) {
        if (auto* m = static_cast<CompilerMetrics*>(ev->compiler_metrics())) {
            m->steal_snapshot_mismatch_force_deopt_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Mirror into Fiber::bump_steal_snapshot_mismatch_force_deopt for
    // process-wide aggregate (also bumped by aura_jit_bridge.cpp fallback).
    aura::serve::Fiber::bump_steal_snapshot_mismatch_force_deopt();
    // Refresh under exclusive recovery: run the unified refresh on the
    // fiber to repair state (LayoutStamp fence + dual-check + orphan GC
    // defer clear + linear repin). This is the defense-in-depth path —
    // generation-behind code MUST NOT silently resume.
    auto* fiber = static_cast<aura::serve::Fiber*>(fiber_ptr);
    if (fiber) {
        if (auto* ev = evaluator_for_scheduler_hooks()) {
            ev->refresh_after_fiber_migration(fiber);
        }
    }
}
// Issue #1490 / #1631: refresh EnvFrame.version_ / bridge_epoch after fiber
// steal. Walks live closures, refreshes stale frames, repairs dual-path
// drift, optionally compact. Bridge drift triggers JIT active-closure walk
// (deopt / safe_fallback — not silent restamp) so apply_closure cannot
// continue with a dangling bridge after steal + concurrent mutate.
std::size_t Evaluator::refresh_stale_frames_after_steal(std::uint64_t hint_env_id,
                                                        std::uint64_t expected_epoch) noexcept {
    post_steal_refresh_count_.fetch_add(1, std::memory_order_relaxed);
    const auto current_defuse = defuse_version_snapshot();
    const auto current_bridge = current_bridge_epoch();
    const auto epoch_target = expected_epoch != 0 ? expected_epoch : current_bridge;
    std::size_t refreshed = 0;
    std::size_t version_mismatch = 0;
    std::size_t bridge_mismatch = 0;
    std::size_t invalid_or_oob = 0;
    bool need_compact = false;
    // Issue #4286: non-lasting pointers are bound after the shard locks
    // drop. Densify walks those shards while holding the #3210 inventory
    // mutex (on_arena_compact_hook); binding under the locks would invert
    // that order.
    std::vector<void*> steal_elevate_bind;
    {
        // Shared locks while inspecting; refresh_stale_frame_in_walk needs
        // the env shared lock held by the caller contract.
        std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::shared_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> ef_lock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            ef_lock[ef_i] =
                std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
        // Issue #1903: track the IDs of refreshed frames so the caller
        // (complete_post_resume_steal_refresh) can run a final
        // ensure_dual_path_consistent pass on each. Doing it here would
        // require an outer vector to outlive the lock scope; deferring
        // to the caller keeps the lock window tight.
        std::vector<EnvId> refreshed_ids;
        refreshed_ids.reserve(::aura::scale::kBits16);
        auto consider_frame = [&](EnvId id) {
            if (id == NULL_ENV_ID)
                return;
            if (id >= env_frames_.size()) {
                ++invalid_or_oob;
                need_compact = true;
                return;
            }
            const EnvFrame& fr = env_frames_[id];
            if (fr.version_ == INVALID_VERSION) {
                ++invalid_or_oob;
                need_compact = true;
                return;
            }
            if (fr.version_ < current_defuse) {
                // Issue #4099: count the mismatch. Do not wash version_
                // or enqueue the frame as refreshed — that walked the
                // old cell indexes under a current stamp.
                ++version_mismatch;
                refresh_stale_frame_in_walk(id, "refresh_stale_frames_after_steal");
            }
        };
        if (hint_env_id != 0 && hint_env_id != static_cast<std::uint64_t>(NULL_ENV_ID))
            consider_frame(static_cast<EnvId>(hint_env_id));
        for (const auto& cl_sh : closures_shards_)
            for (const auto& [cid, cl] : cl_sh.map) {
                (void)cid;
                // Issue #1631: detect bridge_epoch drift vs live and vs fiber
                // yield-time hint (expected_epoch). Count only — repair is via
                // JIT walk + apply_closure safe_fallback, not silent restamp.
                if (is_bridge_stale(cl.bridge_epoch, current_bridge) ||
                    (expected_epoch != 0 && is_bridge_stale(cl.bridge_epoch, epoch_target)))
                    ++bridge_mismatch;
                consider_frame(cl.env_id);
            }
        // Issue #1903: dual-path consistency on frames whose bindings
        // were rewritten to this defuse. Issue #4099: a merely-behind
        // frame is not in refreshed_ids, so this walk does not touch
        // its pre-defuse cells. Routed through env_frames_ directly
        // (still under the shared lock held above).
        for (const EnvId rid : refreshed_ids) {
            if (rid < env_frames_.size()) {
                const_cast<EnvFrame&>(env_frames_[rid]).ensure_dual_path_consistent();
                bump_envframe_post_steal_dual_synced();
            }
        }
        // Issue #2632 AC3. Issue #3479: post-steal elevation of EnvFrame
        // cell/closure identities. Dummy StableNodeRef was not cover.
        // Production walks EvalValue cell/closure variants. Issue #4286:
        // lasting pointers (Evaluator members, closures_ slot values
        // #3647, EnvFrame.pool_ #4144) return — densify entry already
        // covers them, and a nullptr-slot note left a #3210 canary with
        // no unnote (#3368 dual-note, #3857 soft-gate). Any other pointer
        // is recorded and bound after the shard locks drop (#4124).
        // Real Closure.body_id goes through handoff_ref (no dummy).
        // Soft / empty bindings: zero extra walk (AC2).
        if (refreshed > 0 && workspace_flat_ &&
            aura::compiler::typed_audit::production_defaults_active()) {
            auto lasting_member_ptr = [&](void* p) noexcept {
                const auto* vp = static_cast<const void*>(p);
                if (vp == static_cast<const void*>(workspace_flat_) ||
                    vp == static_cast<const void*>(workspace_pool_) ||
                    vp == static_cast<const void*>(current_flat()) ||
                    vp == static_cast<const void*>(current_pool()) ||
                    vp == static_cast<const void*>(mutate_target_flat_) ||
                    vp == static_cast<const void*>(mutate_target_pool_))
                    return true;
                for (const auto& cl_sh : closures_shards_)
                    for (const auto& kv : cl_sh.map)
                        if (vp == static_cast<const void*>(kv.second.flat) ||
                            vp == static_cast<const void*>(kv.second.pool))
                            return true;
                for (const auto& fr : env_frames_)
                    if (vp == static_cast<const void*>(fr.pool_))
                        return true;
                return false;
            };
            auto elevate_ptr = [&](void* p) noexcept {
                if (!p || lasting_member_ptr(p))
                    return; // #3368: do not dual-note a lasting slot value
                steal_elevate_bind.push_back(p);
            };
            auto elevate_closure = [&](const types::EvalValue& v) {
                if (!types::is_closure(v))
                    return;
                const auto cid = static_cast<ClosureId>(types::as_closure_id(v));
                auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
                if (it == closures_shards_[closures_shard_index(cid)].map.end())
                    return;
                auto& cl = it->second;
                elevate_ptr(cl.flat);
                elevate_ptr(cl.pool);
                if (cl.body_id != ast::NULL_NODE)
                    (void)handoff_ref(make_stamped_ref(cl.body_id));
            };
            auto elevate_value = [&](const types::EvalValue& v) {
                elevate_closure(v);
                if (!types::is_cell(v))
                    return;
                const auto idx = types::as_cell_id(v);
                if (idx < cells_.size())
                    elevate_closure(cells_[idx]);
            };
            for (const EnvId rid : refreshed_ids) {
                if (rid >= env_frames_.size())
                    continue;
                const auto& fr = env_frames_[rid];
                if (fr.bindings_symid_.empty() && fr.bindings_.empty())
                    continue;
                if (!fr.bindings_symid_.empty()) {
                    for (const auto& b : fr.bindings_symid_)
                        elevate_value(b.second);
                } else {
                    for (const auto& b : fr.bindings_)
                        elevate_value(b.second);
                }
            }
        }
    }
    // Issue #4286 / #4124: bind outside the shard locks, then RAII-unnote
    // before this refresh returns. Soft / !moving: bind notes nothing.
    for (void* p : steal_elevate_bind) {
        bool noted = false;
        void* bound = aura::ast::bind_temporary_moving_live_ptr_any_arena(p, &noted);
        if (!noted)
            continue;
        aura::ast::TemporaryMovingLivePtrCanary guard;
        guard.own_noted(bound);
    }
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics());
    if (version_mismatch > 0 || bridge_mismatch > 0) {
        if (m) {
            m->envframe_version_mismatch_post_steal_total.fetch_add(
                version_mismatch + bridge_mismatch, std::memory_order_relaxed);
            if (bridge_mismatch > 0)
                m->bridge_epoch_drift_post_steal_total.fetch_add(bridge_mismatch,
                                                                 std::memory_order_relaxed);
            if (refreshed > 0)
                m->envframe_dualpath_repair_total.fetch_add(refreshed, std::memory_order_relaxed);
            if (invalid_or_oob > 0)
                m->envframe_cross_fiber_stale_total.fetch_add(invalid_or_oob,
                                                              std::memory_order_relaxed);
        }
        bump_envframe_concurrent_steal_resync();
    }
    // Issue #1631: bridge drift → force active-closure walk (deopt/rebuild
    // fallback). Weak/stub no-ops when JIT is not linked.
    if (bridge_mismatch > 0) {
        const auto deopted = aura_jit_walk_active_closures(current_bridge);
        if (m && deopted > 0)
            m->bridge_epoch_deopt_walk_post_steal_total.fetch_add(deopted,
                                                                  std::memory_order_relaxed);
        if (deopted > 0)
            aura_aot_record_deopt_on_steal();
    }
    // Heavy path: reclaim dead frames / rewrite orphan env_ids when
    // OOB or INVALID frames were observed (true drift, not soft stale).
    // Issue #1889: compact_env_frames itself dual-epoch bumps under its
    // interlock (no public primitive Guard here — internal steal repair;
    // public surface is evaluator:compact-env-frames with Guard #1842).
    if (need_compact) {
        (void)compact_env_frames();
        if (m)
            m->envframe_dualpath_repair_total.fetch_add(1, std::memory_order_relaxed);
    }
    return refreshed;
}
void Evaluator::probe_and_repin_linear_on_steal() noexcept {
    probe_linear_ownership_on_fiber_steal();
    (void)re_pin_cow_children_from_snapshot();
    // Issue #3058: steal-adjacent restamp uses the same unified entry
    // (StealComplete). restamp_pinned_stable_refs-only was a residual
    // path split vs abort / boundary / densify. Atomic-batch stables
    // still restamp inside the triad.
    (void)unified_restamp_after_boundary(UnifiedRestampSite::StealComplete);
}
// Issue #1612: MacroIntroduced-specific marker + provenance refresh.
// Called from complete_post_resume_steal_refresh (Fiber::resume / steal)
// and on_arena_compact_hook (GC compact). Walks workspace MacroIntroduced
// nodes for expansion-provenance consistency; restamps pinned StableNodeRefs
// that target MacroIntroduced so steal/GC cannot drop hygiene.
std::size_t Evaluator::refresh_stale_macro_frames(std::uint64_t /*hint_env_id*/,
                                                  std::uint64_t /*expected_epoch*/) noexcept {
    macro_refresh_invoke_count_.fetch_add(1, std::memory_order_relaxed);
    auto* ws = workspace_flat();
    if (!ws || ws->size() == 0)
        return 0;
    std::size_t repaired = 0;
    std::size_t stale_prevented = 0;
    constexpr auto kExpansion =
        static_cast<std::uint8_t>(aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion);
    // Workspace scan: MacroIntroduced nodes must keep the expansion bit
    // (detect drift after concurrent mutate / compact).
    // Issue #4309: a User node that merely has kMacroExpansion is not
    // promoted. Provenance relink below uses this pre-promotion is_macro.
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (!ws->is_live_node(id))
            continue;
        const bool is_macro = ws->is_macro_introduced(id);
        const auto md = ws->macro_dirty(id);
        const bool has_expansion = (md & kExpansion) != 0;
        if (is_macro && !has_expansion) {
            // Issue #4291: MacroIntroduced without kMacroExpansion is
            // drift. Re-OR the expansion bit (same fetch_or as
            // restamp_macro_introduced_generations). Count the repair
            // so agents still observe the steal/GC race.
            ws->apply_macro_dirty_bits(id, kExpansion);
            ++stale_prevented;
            ++repaired;
        }
        // Zero provenance on MacroIntroduced: re-link source node id as weak
        // provenance stamp (node id itself) when provenance is empty.
        if (is_macro && ws->provenance(id) == 0) {
            ws->set_provenance(id, static_cast<std::uint32_t>(id == 0 ? 1 : id));
            ++repaired;
        }
    }
    // Pinned StableNodeRefs targeting MacroIntroduced: force refresh_if_stale.
    auto restamp_macro_pins = [&](std::vector<aura::ast::FlatAST::StableNodeRef>& pins) {
        for (auto& ref : pins) {
            const auto nid = ref.id;
            if (nid == aura::ast::NULL_NODE || nid >= ws->size())
                continue;
            if (!ws->is_macro_introduced(nid))
                continue;
            if (ref.refresh_if_stale(*ws)) {
                ++repaired;
                ++stale_prevented;
            }
        }
    };
    restamp_macro_pins(atomic_batch_pinned_refs_);
    {
        std::scoped_lock<std::mutex> lock(cow_boundary_pins_mtx_);
        restamp_macro_pins(cow_boundary_pinned_refs_);
    }
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        if (stale_prevented > 0)
            m->macro_stale_ref_prevented_total.fetch_add(stale_prevented,
                                                         std::memory_order_relaxed);
        m->macro_refresh_invoke_total.fetch_add(1, std::memory_order_relaxed);
    }
    return repaired;
}
void Evaluator::probe_and_repin_macro_provenance() noexcept {
    auto* ws = workspace_flat();
    if (!ws)
        return;
    std::size_t repinned = 0;
    auto repin = [&](std::vector<aura::ast::FlatAST::StableNodeRef>& pins) {
        for (auto& ref : pins) {
            const auto nid = ref.id;
            if (nid == aura::ast::NULL_NODE || nid >= ws->size())
                continue;
            // Prefer MacroIntroduced targets; also refresh any pin that is
            // already stale (steal/GC safety).
            const bool is_macro =
                nid < ws->size() && ws->is_live_node(nid) && ws->is_macro_introduced(nid);
            if (!is_macro && ref.is_valid_in(*ws))
                continue;
            if (ensure_valid_or_refresh(ref, /*auto_refresh=*/true).has_value())
                ++repinned;
            else if (ref.refresh_if_stale(*ws))
                ++repinned;
        }
    };
    repin(atomic_batch_pinned_refs_);
    {
        std::scoped_lock<std::mutex> lock(cow_boundary_pins_mtx_);
        repin(cow_boundary_pinned_refs_);
    }
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        if (repinned > 0)
            m->macro_provenance_repin_total.fetch_add(repinned, std::memory_order_relaxed);
        m->macro_provenance_probe_total.fetch_add(1, std::memory_order_relaxed);
    }
}
extern "C" {
std::uint64_t aura_per_fiber_stack_pool_hits() {
    return aura::serve::metrics::per_fiber_stack_pool_stats().pool_hits.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_per_fiber_stack_pool_lazy_allocs() {
    return aura::serve::metrics::per_fiber_stack_pool_stats().lazy_allocs.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_per_fiber_stack_pool_max_depth() {
    return aura::serve::metrics::per_fiber_stack_pool_stats().max_depth.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_per_fiber_stack_pool_churn_reductions() {
    return aura::serve::metrics::per_fiber_stack_pool_stats().churn_reductions.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_per_fiber_stack_pool_size_mismatches() {
    return aura::serve::metrics::per_fiber_stack_pool_stats().size_mismatches_caught.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_per_fiber_stack_pool_growth_warnings() {
    return aura::serve::metrics::per_fiber_stack_pool_stats().growth_warnings.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_per_fiber_stack_pool_restamps() {
    return aura::serve::metrics::per_fiber_stack_pool_stats().restamps.load(
        std::memory_order_relaxed);
}
// Issue #4890: mutation + yield stacks currently held by fibers.
std::int64_t aura_per_fiber_stack_pool_live_stacks() {
    return aura::serve::metrics::per_fiber_stack_pool_stats().live_stacks.load(
        std::memory_order_relaxed);
}
}
} // namespace aura::compiler
