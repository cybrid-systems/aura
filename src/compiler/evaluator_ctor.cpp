// evaluator_ctor.cpp — P1-p: Evaluator construction / teardown
// aura.compiler.evaluator module partition.
module;
#include "core/scale_constants.hh"
#include "core/allocator_reclaim.hh"
#include "core/region_heap.hh"
#include "messaging_bridge.h"
#include "core/gc_hooks.h" // Issue #3850: note_panic_checkpoint_cleared at teardown
#include "core/perf_obs.hh"
#include "compiler/locked_string_heap.hh"
#include "observability_metrics.h"
#include "primitives_detail.h"
#include "primitives_meta.h"
#include "prim_heap_quota.hh"         // Issue #5841: ext container quota message
#include "compiler/aura_jit_bridge.h" // Issue #1367: aura_cleanup_aot_state
// Issue #2078: cleanup_orch_agents() joins outstanding orch agents via
// aura::orch::join_agent on drained AgentHandle entries. The orch header
// is a plain include (not a module); evaluator module pulls it into
// purview so AgentNameTable member + cleanup method can use it.
#include "orch/agent_spawn.h"
// Issue #3437: session teardown drops the per-Evaluator AgentScope
// (g_evaluator_agent_scopes map in agent_scope.h; that header includes
// agent_spawn.h — include here keeps plain-header purview rules).
#include "orch/agent_scope.h"
// Issue #2078: header-only AgentNameTable definition (see .h for why
// not in evaluator.ixx's global fragment).
#include "compiler/agent_name_table.h"
#include "compiler/handoff_token_stash.hh"
#include "core/ownership.hh"     // #4936 opaque_ptr
#include "core/startup_arena.hh" // Issue #6107: explicit startup phase
module aura.compiler.evaluator;
import std;
import aura.core.ast;
import aura.core.type;
import aura.compiler.value;
namespace aura::compiler {
// Nested Evaluator last-writer-wins for g_heap_mutex (captures `this`).
// Restore the previous function on teardown so ~inner does not leave a
// dangling lambda over a destroyed heap_mutex_.
static thread_local std::vector<aura::messaging::HeapMutexFn> g_heap_mutex_stack;
using EvalValue = types::EvalValue;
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
void Evaluator::init_pair_primitives() {
    register_all_primitives();
}
void Evaluator::build_primitive_slots() {
    // No longer needed — Primitives manages ordering internally
}
// Issue #5518 phase 2: the JIT allocation seam calls back into the live
// evaluator's sweep (opt-in root mode). The pointer is cleared in the
// destructor below, so a dangling hook can never run a collection.
extern "C" void aura_set_pair_gc_hook(void (*fn)());
extern "C" void aura_set_pair_gc_incremental_hook(void (*fn)());
extern "C" void aura_ext_unregister_host(void* strings) noexcept;
namespace {
    Evaluator* g_pair_gc_evaluator = nullptr;
    void pair_gc_hook() {
        if (g_pair_gc_evaluator)
            (void)g_pair_gc_evaluator->reclaim_tw_unreachable_now();
    }
    void pair_gc_incremental_hook() {
        if (!g_pair_gc_evaluator)
            return;
        // Issue #5739 / #6161: Drive a bounded incremental GC slice when
        // incremental GC is enabled so JIT pair allocation bursts respect the
        // pacer pause budget instead of injecting an unbudgeted full STW pause.
        const char* raw_inc = ::aura::config::raw(::aura::config::Key::AURA_GC_INCREMENTAL);
        const bool inc_enabled =
            raw_inc == nullptr || raw_inc[0] == '\0' ||
            (std::string_view(raw_inc) != "0" && std::string_view(raw_inc) != "false" &&
             std::string_view(raw_inc) != "FALSE" && std::string_view(raw_inc) != "off" &&
             std::string_view(raw_inc) != "OFF");
        if (inc_enabled) {
            (void)g_pair_gc_evaluator->reclaim_tw_step_incremental(
                /*sched_mode=*/-1, /*budget_override_us=*/0);
            return;
        }
        (void)g_pair_gc_evaluator->reclaim_tw_unreachable_now();
    }
    // Issue #5739: scheduler-cooperative incremental GC hook (yield/idle slices).
    // Shared/unique lock ensures ~Evaluator() never races a worker running a slice.
    std::shared_mutex g_sched_gc_eval_mu;
    Evaluator* g_sched_gc_evaluator = nullptr;
    bool sched_gc_step_hook(int mode, std::uint64_t budget_us) noexcept {
        std::shared_lock<std::shared_mutex> lk(g_sched_gc_eval_mu, std::try_to_lock);
        if (!lk.owns_lock() || g_sched_gc_evaluator == nullptr)
            return false;
        return g_sched_gc_evaluator->reclaim_tw_step_incremental(mode, budget_us);
    }
    // Issue #6317: low-frequency idle-GC reclaim + forced region scavenge + allocator purge.
    bool sched_gc_idle_reclaim_hook() noexcept {
        std::shared_lock<std::shared_mutex> lk(g_sched_gc_eval_mu, std::try_to_lock);
        if (!lk.owns_lock() || g_sched_gc_evaluator == nullptr)
            return false;
        const bool swept = g_sched_gc_evaluator->reclaim_tw_unreachable_now();
        (void)aura::region_heap::global_heap().scavenge_free_regions(/*force_all=*/true);
        aura_jit_drain_retired_code_if_quiescent();
        aura::memory::reclaim_allocator_pages_force();
        return swept;
    }
} // namespace
// Issue #5518 phase 2: called from ~Evaluator so the runtime hook never
// outlives the evaluator it points at.
extern "C" void aura_pair_gc_hook_forget(const Evaluator* ev) {
    if (g_pair_gc_evaluator == ev) {
        g_pair_gc_evaluator = nullptr;
        aura_set_pair_gc_hook(nullptr);
        aura_set_pair_gc_incremental_hook(nullptr);
    }
    {
        std::unique_lock<std::shared_mutex> lk(g_sched_gc_eval_mu);
        if (g_sched_gc_evaluator == ev) {
            g_sched_gc_evaluator = nullptr;
            aura_gc_set_scheduler_step_hook(nullptr);
            aura_gc_set_scheduler_idle_reclaim_hook(nullptr);
            aura_gc_set_scheduler_work_pending(false);
        }
    }
}
Evaluator::Evaluator() {
    if (::aura::core::startup_phase_active()) {
        startup_phase_touched_.store(true, std::memory_order_release);
        startup_arena_.begin_phase();
    }
    // Issue #6111: mirror cell pins into the CellHeap slab header pin bits.
    gc_pin_registry_->attach_mirror(this, &Evaluator::pin_mirror_thunk);
    // Issue #5518 phase 2: publish this evaluator to the allocation-time
    // collection hook (a no-op unless AURA_PAIR_GC arms root mode).
    g_pair_gc_evaluator = this;
    aura_set_pair_gc_hook(&pair_gc_hook);
    aura_set_pair_gc_incremental_hook(&pair_gc_incremental_hook);
    {
        std::unique_lock<std::shared_mutex> lk(g_sched_gc_eval_mu);
        g_sched_gc_evaluator = this;
        aura_gc_set_scheduler_step_hook(&sched_gc_step_hook);
        aura_gc_set_scheduler_idle_reclaim_hook(&sched_gc_idle_reclaim_hook);
    }
    // Issue #5736: AURA_GC_VERIFY arms the missed-promotion checker in the
    // shared barrier word once per process, so marking pays one bit test.
    if (::aura::config::raw(::aura::config::Key::AURA_GC_VERIFY) != nullptr)
        g_aura_gc_barrier_flags.fetch_or(kAuraGcBarrierVerify, std::memory_order_release);
    // Issue #5736: measurement-only. AURA_GC_BARRIER_FORCE_SATB sets the
    // SATB bit with no marking cycle, so tests/bench/barrier_write.py can
    // time the flag-set dispatch against the idle fast path. The recorder
    // early-returns while g_aura_gc_satb_active is 0, so this exercises the
    // branch + call, not the enqueue. Never a correctness mode.
    if (::aura::config::raw(::aura::config::Key::AURA_GC_BARRIER_FORCE_SATB) != nullptr) {
        g_aura_gc_barrier_force_satb.store(true, std::memory_order_relaxed);
        g_aura_gc_barrier_flags.fetch_or(kAuraGcBarrierSatb, std::memory_order_release);
    }
    // Issue #4854: live for the per-fiber slab body-exit release.
    fiber_slab_owner_register();
    fiber_string_owner_register();
    // Issue #3554: self-upgrade lock_order mode + hold-budget reject
    // when host environment signals production_defaults_expected() but
    // embedder / third-party container skipped apply_production_security_defaults()
    // and apply_production_lock_order_default(). Embedder-skip-init leaves
    // g_lock_order_mode at 1 (observe-only) and mutation_hold_budget_reject_enabled
    // at false — production face silently degrades to metric-only. Without
    // this wire, lock-order inversions are only counted (never interrupted)
    // and hold-budget is observe-only. Soft / Off / single-eval MVP path:
    // production_defaults_expected() returns false → single atomic load + env
    // getenv + branch → zero-extra (no set, no upgrade, no reject enable).
    if (aura::compiler::lock_order::production_defaults_expected()) {
        // Issue #5148: apply_production_lock_order_default stores mode 2
        // for AURA_LOCK_ORDER_AUDIT=soft and then sets the production-soft
        // gauge, which makes production_defaults_expected() true. Promoting
        // that mode to 3 made "soft" abort. Mode 2 is already soft. Mode
        // still 0/1 with the env set is the same request, unread so far.
        // Embedder skip-init (mode 0/1, no soft env) still upgrades (#3554).
        const int mode =
            aura::compiler::lock_order::g_lock_order_mode.load(std::memory_order_acquire);
        const bool keep_soft =
            mode == 2 || aura::compiler::lock_order::explicit_soft_audit_requested();
        if (mode < 3 && !keep_soft) {
            aura::compiler::lock_order::g_lock_order_mode.store(3, std::memory_order_release);
            aura::compiler::lock_order::g_lock_order_canary_enabled.store(
                1, std::memory_order_release);
        }
        if (!aura::compiler::mutation_hold_budget_reject_enabled()) {
            (void)aura::compiler::mutation_hold_budget_reject_enabled_set(true);
        }
        // Issue #3861: keep the typed_audit latch consistent with the
        // #3554 self-upgrade — some typed / restamp-lag Hard faces gate on
        // production_defaults_active() (#3319/#3556); an embedder that
        // satisfies expected() (env / lock-order default) while skipping
        // apply_production_audit_defaults() would leave those faces Soft
        // observe-only while ops read "production". Self-apply mirrors the
        // #3554 pattern; Soft / sandbox=off never reaches this branch
        // (expected() is false without host production signals).
        if (!aura::compiler::typed_audit::production_defaults_active()) {
            aura::compiler::typed_audit::apply_production_audit_defaults();
        }
    }
    // Issue #2078: per-Evaluator orch agent name table. The unique_ptr
    // member is only forward-declared in evaluator.ixx so std::make_unique
    // here needs the full AgentNameTable definition (included above from
    // agent_name_table.h, which itself pulls in orch headers — evaluator
    // module's other TUs include this header too; evaluator.ixx does NOT
    // to keep orch → serve/fiber.h out of its global fragment).
    agent_names_ = std::make_unique<AgentNameTable>();
    handoff_tokens_ = std::make_unique<HandoffTokenStash>();
    // Issue #1746: monotonic instance id for TLS maps (depth slot).
    // Never recycled; independent of heap address reuse.
    static std::atomic<std::uint64_t> next_instance_id{1};
    instance_id_ = next_instance_id.fetch_add(1, std::memory_order_relaxed);
    // Issue #1352: retain process-wide terminal buffer registry for this Evaluator.
    primitives_detail::retain_terminal_buffer_registry();
    g_heap_mutex_stack.push_back(aura::messaging::g_heap_mutex);
    aura::messaging::g_heap_mutex = [this]() -> std::mutex& { return heap_mutex(); };
    top_.set_primitives(&primitives_);
    top_.set_owner(this);
    top_.mark_workspace_root(); // Issue #5532
    top_.mark_shared_top();     // Issue #5838
    top_.set_parent_id(alloc_env_frame(NULL_ENV_ID /* no parent */, &primitives_));
    // Issue #4543 / #4428: every mint stamps the tenant record under
    // alloc_storage_lock_ (LockedStringHeap::mint runs the hook in its
    // critical section).
    string_heap_.set_mint_hook(
        [](void* ctx, std::size_t idx) noexcept {
            static_cast<Evaluator*>(ctx)->note_inrange_string_mint(idx);
        },
        this);
    string_heap_.set_publish_hook(
        [](void* ctx, std::uint64_t idx) noexcept {
            static_cast<Evaluator*>(ctx)->inc_gc_note_string_mint(static_cast<std::size_t>(idx));
        },
        this);
    string_heap_.set_arena_owned_hook(
        [](void* ctx, std::uint64_t idx) noexcept {
            return static_cast<const Evaluator*>(ctx)->is_string_arena_owned(
                static_cast<std::size_t>(idx));
        },
        this);
    // Issue #4714 Row 2: measure every lock acquisition on the shared heap
    // (the Guard counts only a mutex that is really taken). The Row 2 proof
    // is a delta of this counter across a steady-state mint window: the
    // per-fiber slab claims a batch once, then mints with no acquisition.
    string_heap_.set_lock_observer(&string_heap_lock_total_);
    primitives_.set_string_heap(&string_heap_);
    primitives_.set_error_sink(&error_values_, &primitive_error_count_);
    // Issue #5924: register this store's free list before the first cause;
    // the inline push helper only receives the vector.
    primitive_error_state_ = primitives_detail::register_primitive_error_store(&error_values_);
    // Issue #4841: reserve the append-only error-cause store once so a
    // concurrent reader never sees a reallocation; slot 0 is the immortal
    // default cause (make_void), also used as the overflow slot.
    (void)primitives_detail::push_error_cause(error_values_, make_void());
    // Issue #2652: reserve string slot 0 as the immortal empty string so
    // make_string(0) / default error causes stay a stable empty sentinel
    // (never confused with a corrupted non-empty key that became "").
    // Use push_string_heap (not bare push_back) — #1668 dead-heap audit.
    if (string_heap_.empty())
        (void)push_string_heap("");
    // Issue #6133: error slot 0 is the explicit capacity-exhaustion cause
    // (rooted by all collectors), so JIT pair-capacity errors and error-store
    // overflow never look like an empty legal value.
    if (!error_values_.empty()) {
        const auto exhausted_sidx =
            push_string_heap("resource exhausted: allocation capacity exhausted");
        std::scoped_lock lock(primitives_detail::primitive_error_store_mutex());
        error_values_[0] = types::make_string(static_cast<std::uint64_t>(exhausted_sidx));
    }
    arena_group_ = std::make_unique<aura::ast::ArenaGroup>();
    init_pair_primitives();
    // Issue #3176: C FFI c-* names are deferred until (require "std/ffi").
    // ffi:pin-buffer / ffi:unpin-buffer / ffi:opaque-stats stay on boot.
    {
        auto boot_add = prim_registrar();
        ffi_runtime_.register_primitives(
            [this, boot_add](std::string name, PrimFn fn) {
                // Issue #5699: ext:* installs with c-* on (require "std/ffi").
                if (name.starts_with("c-") || name.starts_with("ext:")) {
                    defer_std_host_prim(std::move(name), std::move(fn));
                    return;
                }
                boot_add(std::move(name), std::move(fn));
            },
            &string_heap_, &opaque_heap_, &coverage_counters_);
        // Issue #4386: lambdas run later. Null gate keeps the unlocked push.
        ffi_runtime_.set_opaque_heap_moving_gate(&alloc_storage_lock_, &densify_rewrite_mu_,
                                                 &densify_moved_rewrite_);
        // Issue #4396: c-struct probes this Evaluator, the same id Phase-5
        // and the auto-arm store in the densify-in-flight slot.
        ffi_runtime_.set_densify_eval_id(this);
        // Issue #4597: c-opaque->int of a recycled slot raises. The lambdas
        // run later; the sink is empty only for a bare FFIRuntime.
        ffi_runtime_.set_opaque_raise([this](std::string msg) {
            return primitives_detail::make_primitive_error(string_heap_, error_values_, msg,
                                                           primitive_error_counter_ptr());
        });
        // Issue #5841: aura_ext make_vector / make_list mint through the same
        // heaps (and quotas) as the vector / list primitives.
        ffi_runtime_.set_ext_container(
            [this](std::span<const EvalValue> items, bool as_list) -> EvalValue {
                const auto denied = [this](PrimHeapDim dim) {
                    return primitives_detail::make_primitive_error(
                        string_heap_, error_values_, std::string(prim_heap_quota_exceeded_msg(dim)),
                        primitive_error_counter_ptr());
                };
                if (!as_list) {
                    const auto idx = mint_vector(std::vector<EvalValue>(items.begin(), items.end()),
                                                 /*check_quota=*/true);
                    if (idx == kFileHeapMintDenied)
                        return denied(PrimHeapDim::Vectors);
                    return types::make_vector(idx);
                }
                if (items.empty())
                    return types::make_void();
                ListCtorLockHold hold(*this);
                // Issue #5856: one batch mint for the whole list.
                const auto out = mint_pair_run(items, types::make_void(), /*check_quota=*/true);
                if (!out)
                    return denied(PrimHeapDim::Pairs);
                bump_pair_alloc_count_n(static_cast<std::uint64_t>(items.size()));
                return *out;
            });
        // Issue #5856: aura_ext make_string. Unique slot, not entered in the
        // content index (mint_csv_table's rule, #5543); the mint hook's two
        // jobs are done here: the reclaim count, or the tenant stamp when
        // stamps are observable.
        ffi_runtime_.set_ext_string([this](std::string_view text) -> EvalValue {
            std::scoped_lock lock(alloc_storage_lock_);
            const auto sid = string_heap_.mint_locked_bulk(text);
            // Issue #6006: root registration is unconditional; tenant stamping
            // is the only part gated by tenant_stamps_observable().
            note_sticky_young_string_alloc();
            note_inrange_string_mint(static_cast<std::size_t>(sid));
            return types::make_string(sid);
        });
        // Issue #5856: aura_ext make_rows — nrows lists of ncols values each,
        // in a list, all under one lock hold.
        auto rows_of = [this](std::span<const EvalValue> cells, std::size_t ncols) -> EvalValue {
            if (cells.empty() || ncols == 0)
                return types::make_void();
            const std::size_t nrows = cells.size() / ncols;
            const auto denied = [this] {
                return primitives_detail::make_primitive_error(
                    string_heap_, error_values_,
                    std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Pairs)),
                    primitive_error_counter_ptr());
            };
            ListCtorLockHold hold(*this);
            const auto out = mint_pair_rows(cells, ncols, true);
            if (!out)
                return denied();
            bump_pair_alloc_count_n(static_cast<std::uint64_t>(cells.size() + nrows));
            return *out;
        };
        ffi_runtime_.set_ext_rows(rows_of);
        // Issue #5856: aura_ext make_rows_typed. Strings in one lock hold
        // (unique, unindexed slots as above), the float vectors, then the rows.
        ffi_runtime_.set_ext_rows_typed([this,
                                         rows_of](std::span<EvalValue> cells,
                                                  std::span<const FFIRuntime::ExtTypedString> strs,
                                                  std::span<const FFIRuntime::ExtTypedVector> vecs,
                                                  std::size_t ncols,
                                                  std::size_t float_mints) -> EvalValue {
            // one hold for strings, vectors and rows: no collection
            // between minting a cell and linking it into its row
            ListCtorLockHold hold(*this);
            {
                std::vector<std::size_t> sids;
                sids.reserve(strs.size());
                std::vector<std::string_view> views;
                views.reserve(strs.size());
                std::size_t sbytes = 0;
                for (const auto& s : strs) {
                    views.push_back(s.text);
                    sbytes += sizeof(aura::compiler::StringSlot) + s.text.size();
                }
                std::vector<std::uint64_t> ids(strs.size());
                const std::size_t minted = string_heap_.mint_views_bulk(views, ids);
                for (std::size_t k = minted; k < strs.size(); ++k)
                    ids[k] = string_heap_.mint_locked_bulk_silent(views[k]);
                for (std::size_t k = 0; k < strs.size(); ++k) {
                    sids.push_back(static_cast<std::size_t>(ids[k]));
                    cells[strs[k].index] = types::make_string(ids[k]);
                }
                if (!strs.empty()) {
                    note_sticky_young_string_alloc();
                    aura::perf_obs::record_alloc_n(aura::perf_obs::AllocType::String,
                                                   sbytes / static_cast<std::uint64_t>(strs.size()),
                                                   static_cast<std::uint64_t>(strs.size()));
                }
                // Issue #6006: every minted id gets its GC root/arena record;
                // tenant stamps are gated inside note_inrange_string_mints.
                note_inrange_string_mints(sids);
                if (float_mints != 0)
                    file_heap_allocs_since_reclaim_.fetch_add(float_mints,
                                                              std::memory_order_relaxed);
            }
            if (!vecs.empty()) {
                std::vector<std::span<const EvalValue>> items(vecs.size());
                std::vector<std::size_t> ids(vecs.size());
                for (std::size_t k = 0; k < vecs.size(); ++k)
                    items[k] = vecs[k].items;
                if (!mint_vectors_bulk(items, ids, true))
                    return primitives_detail::make_primitive_error(
                        string_heap_, error_values_,
                        std::string(prim_heap_quota_exceeded_msg(PrimHeapDim::Vectors)),
                        primitive_error_counter_ptr());
                for (std::size_t k = 0; k < vecs.size(); ++k)
                    cells[vecs[k].index] = types::make_vector(ids[k]);
            }
            return rows_of(cells, ncols);
        });
    }
    adt_runtime_.register_primitives(prim_registrar(), &string_heap_, &opaque_heap_,
                                     &coverage_counters_);
    build_primitive_slots();
    // Issue #2626: render FFI effect stamp block removed with c-render-*.
    primitives_detail::register_network_primitives(prim_registrar(), *this);
    // Issue #2625/#2626: render3d:* and tui:* surfaces removed from core.
    primitives_detail::register_type_primitives(prim_registrar(), *this);
    install_defuse_subsystem();
    primitives_detail::register_hot_swap_primitives(prim_registrar(), *this);
    primitives_detail::register_compile_primitives(prim_registrar(), *this);
    primitives_detail::register_messaging_primitives(prim_registrar(), *this);
    primitives_detail::register_synthesize_primitives(
        prim_registrar(), *this, [this]() { defuse_index_destroy(&defuse_index_); });
    primitives_detail::register_strategy_primitives(prim_registrar(), *this);
    primitives_detail::register_memory_primitives(
        prim_registrar(), *this, [this]() { defuse_index_destroy(&defuse_index_); });
    primitives_detail::register_jit_arena_primitives(prim_registrar(), *this);
    primitives_detail::register_policy_primitives(prim_registrar(), *this);
    // Issue #697: backfill SV/EDA PrimMeta after compile partition registers
    // eda:run-verification-feedback and eda:demo-sv-self-evolution.
    // Issue #1416: tier-assign the 7 EDSL escape-hatch primitives
    // (Part 4 #1396) to kPrimSecPrivileged so the dispatch-site
    // capability gate in invoke_prim_with_telemetry can deny
    // unauthorized calls.
    backfill_capability_tiers();
    // Issue #5006: the agent / EDSL groups above registered after
    // register_all_primitives(), so flag the retired public names here too
    // (idempotent sweep; meta only, hot table comes next).
    retire_public_surface_names();
    // Issue #1356: rebuild HotTierTable after all registrations + meta backfill.
    primitives_.finalize_hot_table();
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->prim_hot_table_size.store(static_cast<std::uint64_t>(primitives_.hot_table_size()),
                                     std::memory_order_relaxed);
        m->prim_hot_tier_active.store(1, std::memory_order_relaxed);
    }
    // Issue #3562: mirror process sandbox onto this Evaluator's legacy
    // bool so string gates (mutate :workspace-delete / fiber:spawn / load /
    // read-file deny_io) engage when apply_production_security_defaults
    // already set Restricted without calling set_effect_sandbox_mode
    // (which would rewrite the process SSOT). Do NOT call set_mode here.
    // Soft/Off: effect_sandbox_mode()==0 → bool stays false (one load).
    sandbox_mode_ = (effect_sandbox_mode() != 0);
    // Issue #6135: register built-in GC root providers for this Evaluator.
    init_gc_root_providers();
}
// Issue #1416 / #3172: the 7 EDSL compile: dirty escape hatches
// (mark/clear block+instruction+macro+narrowing+upward) are sunk from the public PrimRegistrar.
// Capability gates remain on the retained C++ bodies (sink_compile_prim).
// No PrimMeta backfill — names are absent from query:primitives-meta.
void Evaluator::backfill_capability_tiers() {
    // Issue #3172: public compile: surface is snapshot + relower-strategy.
    // Sunk names: compile:mark-block-dirty! / clear-block-dirty! /
    // mark-dirty-upward-fast / mark-instruction-dirty! /
    // clear-instruction-dirty! / clear-macro-dirty! /
    // mark-narrowing-dirty!.
    (void)this;
}
void Evaluator::set_type_registry(void* reg) {
    // Issue #911: drop owned registry before adopting external.
    // Issue #1837 / Issue #6352: rebind is only supported under eval
    // quiescence (see evaluator.ixx contract). The pointer is atomic relaxed
    // so the formal data race with pin/snapshot readers is gone.
    // Issue #1898: bump type_registry_gen_ so pin revalidation detects rebind.
    // Re-wiring our own registry keeps ownership (it used to be dropped and
    // leaked).
    if (type_registry_.load(std::memory_order_relaxed) != reg)
        type_registry_owned_.reset();
    type_registry_.store(reg, std::memory_order_relaxed);
    type_registry_gen_.fetch_add(1, std::memory_order_release);
}
void* Evaluator::ensure_type_registry() {
    // Issue #911/#912: single ownership path for TypeRegistry.
    // Issue #1898 / Issue #6352: bump gen when first allocating owned registry;
    // pointer store is relaxed with the generation release publish.
    void* cur = type_registry_.load(std::memory_order_relaxed);
    if (cur == nullptr) {
        auto owned = std::make_unique<aura::core::TypeRegistry>();
        cur = owned.get();
        type_registry_owned_ = aura::core::adopt_opaque(std::move(owned));
        type_registry_.store(cur, std::memory_order_relaxed);
        type_registry_gen_.fetch_add(1, std::memory_order_release);
    }
    return cur;
}
// Issue #5518 phase 2: clear the JIT allocation-time collection hook when it
// points at this evaluator (no collection may run on a destroyed one).
extern "C" void aura_pair_gc_hook_forget(const Evaluator* ev);
void Evaluator::pin_mirror_thunk(void* ctx, std::size_t slot, bool set) noexcept {
    auto* ev = static_cast<Evaluator*>(ctx);
    if (set)
        (void)ev->cells_.pin_slot(slot);
    else
        (void)ev->cells_.unpin_slot(slot);
}
Evaluator::~Evaluator() {
    // Issue #6135: unregister built-in GC root providers before member teardown.
    teardown_gc_root_providers();
    // Issue #6111: detach the pin mirror before CellHeap teardown; the
    // shared_ptr registry may outlive this Evaluator.
    if (gc_pin_registry_)
        gc_pin_registry_->detach_mirror();
    // Fiber TenantScope lifecycle: a resume scope left in thread_local
    // storage by a direct hook call (or host-thread fiber) must be released
    // while this Evaluator is still alive; otherwise the next scope install
    // destroys the stale object and writes its saved tenant through a
    // dangling Evaluator* into the new stack object (e.g. granted_capabilities_).
    release_thread_tenant_scope_for_this();
    aura_ext_unregister_host(&string_heap_);
    if (tenant_scope_alive_)
        tenant_scope_alive_->store(false, std::memory_order_release);
    // Issue #5924: the inline error push may not see this store once the
    // members start tearing down; drop the registry entry first.
    primitives_detail::unregister_primitive_error_store(&error_values_);
    drop_call_env_memo();
    aura_pair_gc_hook_forget(this);
    // Issue #4854: no body-exit hook may touch this Evaluator from here on.
    fiber_slab_owner_unregister();
    fiber_string_owner_unregister();
    // Issue #4859: the (eval ...) programs are owned by the closures /
    // macros that name them, so they are reclaimed with their last holder
    // — nothing to release here (the #4359 Evaluator-lifetime retention
    // table is gone).
    // Drop live EnvFrameRef slots without drop() scans — those walk
    // closures_/env_frames_ that are about to be destroyed.
    {
        std::scoped_lock<std::mutex> lock(live_env_frame_refs_mtx_);
        live_env_frame_ref_slots_.clear();
    }
    if (!g_heap_mutex_stack.empty()) {
        aura::messaging::g_heap_mutex = std::move(g_heap_mutex_stack.back());
        g_heap_mutex_stack.pop_back();
    } else {
        aura::messaging::g_heap_mutex = nullptr;
    }
    // Issue #2144 / #2180 / #2220: tear down long-lived Guard-exit
    // InferenceEngine, commit TypeChecker, and persistent TypeChecker
    // before type_registry_ / arenas are destroyed.
    destroy_guard_infer_engine();
    destroy_commit_type_checker();
    destroy_persistent_typechecker();
    // Issue #1667: release process-wide PanicCheckpoint GC defer if this
    // Evaluator still holds the arm (save without commit/restore, or
    // exception mid-window). Without this, g_gc_defer_pending_panic_depth
    // leaks until process exit and every request_gc_safepoint defers.
    // Mirrors #63723 / #1662 teardown hygiene for process-wide / owner links.
    // release is idempotent (no-op when not armed) and noexcept.
    // Issue #3850: drop live-CP process depth if checkpoint fields still set
    // (defer may already have been orphan-cleared by steal while CP remained).
    if (!panic_safe_source_.empty())
        aura::gc_hooks::note_panic_checkpoint_cleared();
    release_gc_defer_for_pending_panic();
    // Issue #3394: join outstanding thread-fiber workers (the fiber:spawn
    // CLI thread backend captured `this` by reference) before arena/
    // workspace teardown. Bounded best-effort — same contract as
    // cleanup_orch_agents below (a stuck body cannot stall teardown).
    drain_thread_fibers();
    // Issue #2078: drain per-Evaluator orch agent name table + best-effort
    // join outstanding agents before arena teardown. AgentHandle
    // destructors (when the local vector inside cleanup_orch_agents goes
    // out of scope) release any remaining arena reservation. Best-effort
    // join — a misbehaving agent body can't stall Evaluator teardown.
    cleanup_orch_agents();
    // Issue #4922: no body can still use this Evaluator's fds here, so hand
    // back every fd it minted through sys-open / tcp-*. The fd owner table is
    // process-wide; without this a tenant that never calls sys-close holds
    // both the OS fd and its owner row until process exit. The release is a
    // no-op when the owner face never stamped (Soft / Off), and it skips a
    // number that was closed and re-minted under another owner.
    primitives_detail::release_minted_fds(*this);
    // Issue #4386: drop a value-slot arm while arena_group_ is still alive.
    if (densify_unstable_slots_armed_.load(std::memory_order_acquire))
        (void)commit_unstable_densify_root_remap(false);
    // Issue #1662 (P0): clear arena owner + compact hooks FIRST so a
    // surviving ASTArena cannot UAF into this dying Evaluator via
    // allocate_raw (quota callback) or on_compact_hook. set_arena /
    // set_temp_arena install `this` as arena_owner_; ~Evaluator must
    // clear those links before any further teardown (same hygiene as
    // g_yield_hook_evaluator / g_query_evaluator below).
    // Issue #1663: hold arena_set_mtx_ so concurrent set_arena cannot
    // interleave with teardown.
    {
        std::scoped_lock<std::mutex> lock(arena_set_mtx_);
        if (arena_) {
            arena_->clear_arena_owner();
            arena_->set_on_compact_hook(nullptr);
            arena_->set_root_remap_callback(nullptr); // Issue #2294
            // Issue #3370: drop known-roots hook with the prior arena
            // (same UAF avoidance as compact + root_remap hooks above).
            arena_->set_known_roots_hook(nullptr);
            arena_->set_unstable_remap_commit_hook(nullptr);
            arena_->set_live_container_rewrite_hook(nullptr);
            arena_ = nullptr;
        }
        if (temp_arena_) {
            temp_arena_->clear_arena_owner();
            temp_arena_ = nullptr;
        }
        if (arena_group_) {
            arena_group_->set_default_live_container_rewrite_hook(nullptr, nullptr);
            arena_group_->clear_default_arena_owner();
        }
    }
    // Issue #63723: clear all thread-local Evaluator* slots
    // that might still point at this dying instance. Without
    // this, when the fiber's stack frame is reused after the
    // closure returns, the worker thread's g_yield_hook_evaluator
    // / g_query_evaluator / g_scheduler_stats_evaluator still
    // point at the dead stack — and the next
    // aura_evaluator_bump_mutation_steal_attempt() / work-steal
    // path dereferences a use-after-return (verified by ASan:
    // stack-use-after-return in bump_mutation_steal_attempt at
    // evaluator.ixx:3130). This is what caused test_issue_226
    // to hang on t.join() — the worker's steal code called
    // bump_mutation_steal_attempt on a dead Evaluator and
    // crashed/hung inside the atomic fetch_add.
    //
    // Use the public member function unbind_yield_hook_evaluator
    // for the g_yield_hook_evaluator slot. The other two slots
    // (g_query_evaluator + g_scheduler_stats_evaluator) are
    // exposed via a similar helper in evaluator_fiber_mutation.cpp.
    unbind_yield_hook_evaluator();
    unbind_query_evaluator();
    // Issue #3177 follow-up (ASAN stack-use-after-scope): clear the
    // process-wide g_aot_metrics pointer if it points to this dying
    // Evaluator's CompilerMetrics. CompilerService declares
    // `evaluator_` before `metrics_` (service.ixx ~11503 / ~13793), so
    // C++ destroys `metrics_` FIRST (reverse declaration order) —
    // by the time ~Evaluator() runs, the metrics object is already
    // dead. aura_cleanup_aot_state → aot_invalidate_all_stale_slots_for_eval_impl
    // calls aot_metrics() (reads g_aot_metrics) and bumps
    // aot_reload_fall_back_slot_invalidate_total via fetch_add on
    // dead stack memory, which ASan catches as
    // stack-use-after-scope at aura_jit_bridge.cpp:2124. Clear
    // g_aot_metrics here (BEFORE aura_cleanup_aot_state) so the
    // metric bumps short-circuit on nullptr.
    aura_clear_aot_metrics_for_eval(compiler_metrics_);
    // Issue #1367: drop per-evaluator AotState (region/module masks)
    aura_cleanup_aot_state(this);
    // Issue #1352: drop process-wide terminal buffers when the last Evaluator
    // is destroyed (refcount). Concurrent multi-CS tests share the registry.
    primitives_detail::release_terminal_buffer_registry();
    defuse_index_destroy(&defuse_index_);
    detach_all_export_tables();
    top_.clear_export_views();
    modules_.clear();
    module_cache_.clear();
    module_arena_ptrs_.clear();
    module_names_.clear();
    bump_closures_apply_epoch(); // Issue #3832
    for (auto& cl_sh : closures_shards_) {
        cl_sh.map.clear();
        cl_sh.param_tags.clear();
    }
    detach_pair_tlabs();
    cells_.clear();
    pairs_.clear();
    pair_slot_tenants_.clear(); // Issue #4298: drop owner records with the slots
    primitives_detail::clear_error_cause_store(error_values_);
    error_locations_.clear();  // Issue #5924: parallel to error_values_
    error_kind_marks_.clear(); // Issue #4909
    (void)primitives_detail::push_error_cause(error_values_, make_void());
    opaque_heap_.clear();
    ffi_runtime_.forget_native_slots(); // Issue #4556
    string_heap_.clear();
    string_slot_tenants_.clear(); // Issue #4428: drop owner records with the slots
    clear_sym_intern();
    {
        // Issue #1720: strategies_ guarded for concurrent fiber access.
        std::unique_lock<std::shared_mutex> lk(strategies_mtx_);
        strategies_.clear();
    }
    // Issue #911: free Evaluator-owned TypeRegistry
    if (type_registry_owned_) {
        type_registry_owned_.reset();
        type_registry_.store(nullptr, std::memory_order_relaxed);
    }
}
// Issue #5633: between offload jobs on a reused CompilerService. The
// primitive table, string heap, and symbol intern stay. Arena objects are
// dropped by the caller's arena reset, so every pointer into them is
// cleared here first.
void Evaluator::discard_offload_job_state() {
    invalidate_persistent_typechecker();
    invalidate_typecheck_report_cache();
    invalidate_workspace_source_text();
    last_eval_current_result_.reset();
    guard_infer_engine_opaque_.reset();
    top_.clear_user_bindings();
    note_top_binding_changed();
    {
        std::unique_lock<std::shared_mutex> module_lock(module_mtx_, std::defer_lock);
        std::unique_lock<std::shared_mutex> workspace_lock(workspace_mtx_, std::defer_lock);
        std::lock(module_lock, workspace_lock);
        defuse_index_destroy(&defuse_index_);
        detach_all_export_tables();
        top_.clear_export_views();
        modules_.clear();
        module_cache_.clear();
        module_arena_ptrs_.clear();
        module_names_.clear();
        module_base_dirs_.clear();
        loading_stack_.clear();
        macros_.clear();
        bump_macro_gen();
        macro_history.clear();
        current_flat_.store(nullptr, std::memory_order_relaxed);
        current_pool_.store(nullptr, std::memory_order_relaxed);
        workspace_flat_ = nullptr;
        workspace_pool_ = nullptr;
        {
            std::scoped_lock<std::mutex> memo(hyg_call_memo_mtx);
            hyg_call_memo.clear();
        }
        {
            std::scoped_lock<std::mutex> mutate(mutate_target_mu_);
            mutate_target_flat_ = nullptr;
            mutate_target_pool_ = nullptr;
        }
    }
    declared_type_sigs_.clear();
    module_templates_.clear();
    functor_instance_cache_.clear();
    {
        std::scoped_lock<std::mutex> gens(define_closure_gens_mu_);
        define_closure_gens_.clear();
    }
    bump_closures_apply_epoch();
    for (auto& cl_sh : closures_shards_) {
        cl_sh.map.clear();
        cl_sh.param_tags.clear();
    }
    {
        std::scoped_lock<std::mutex> heap(heap_mutex());
        std::scoped_lock storage_lock(alloc_storage_lock_);
        drain_all_pair_tlabs_locked();
        cells_.clear();
        truncate_cell_nil_marks(0);
        pairs_.clear();
        pair_reuse_freelist_.clear();
        pairs_.clear_all_freelist();
        pair_workspace_reachable_.clear_all();
        pairs_.clear_owners();
        pair_slot_tenants_.clear();
        vector_heap_.clear();
        vector_slot_tenants_.clear();
        primitives_detail::clear_error_cause_store(error_values_);
        error_locations_.clear(); // Issue #5924: parallel to error_values_
        error_kind_marks_.clear();
        (void)primitives_detail::push_error_cause(error_values_, make_void());
    }
    {
        std::scoped_lock<std::mutex> patterns(pattern_parse_cache_mu_);
        pattern_parse_cache_.clear();
    }
    if (arena_group_)
        arena_group_->reset_all();
}
// Issue #2078: drain per-Evaluator orch agent name table + best-effort
// join outstanding agents. Called from ~Evaluator before arena teardown.
// AgentHandle destructors (when the local vector goes out of scope at
// end of this function) release any remaining arena reservation — so
// AC3 (no dangling fibers / no leaked arena reservations) is satisfied
// even when an agent body is still running past the 100ms join timeout.
// Best-effort join: a misbehaving agent body cannot stall Evaluator
// teardown. The process-static scheduler still owns the fiber and
// cleans up at process exit / OrchSchedHolder teardown.
void Evaluator::cleanup_orch_agents() noexcept {
    if (handoff_tokens_) {
        auto hashes = handoff_tokens_->drain_hashes();
        aura::compiler::g_handoff_token_stash.unroute_all(hashes);
    }
    auto handles = agent_names_->drain_for_cleanup();
    for (auto& h : handles) {
        // Issue #3930 / #4756: an import proxy only observes the source-owned
        // fiber; the source Evaluator / AgentScope owns its lifetime. Calling
        // request_cancel here dereferences a fiber the source may already have
        // reclaimed, which corrupts the heap at ~Evaluator (free(): invalid
        // next size, CI x86 test_agent_name_table_isolation rc=134).
        if (h.ok && h.fiber && !h.import_proxy) {
            h.fiber->request_cancel(); // Issue #4831 teardown cancel
            // 100ms short timeout — agent bodies should complete quickly.
            // If they don't, the AgentHandle destructor still releases
            // the arena reservation when `handles` goes out of scope.
            (void)aura::orch::join_agent(h, std::optional<std::uint64_t>{::aura::scale::kHundred});
        }
    }
    // handles goes out of scope; AgentHandle destructors run and release
    // any remaining arena reservation via release_reservation_if_any().
    // Issue #3437: session teardown must also drop the per-Evaluator
    // AgentScope (identity plane B — g_evaluator_agent_scopes). A host
    // that orch:scope-spawns and destroys this Evaluator without
    // orch:scope-join-all would otherwise leave a unique_ptr<AgentScope>
    // keyed by a dangling Evaluator* (fiber / mailbox / reservation /
    // Scheduler-observer leak until process exit; an address-recycled
    // Evaluator could inherit the foreign scope tree). ~AgentScope
    // cancels + drains + releases reservations; the erase is
    // unconditional session cleanup (Soft/Off same path, #3437 AC3) and
    // idempotent with orch:scope-join-all drop-if-empty (#2588 AC4).
    (void)aura::orch::drop_agent_scope(static_cast<void*>(this));
}
// Issue #1720: concurrent-safe timeline / intend-history API.
void Evaluator::timeline_clear() {
    std::unique_lock<std::shared_mutex> lk(timeline_mtx_);
    timeline_.clear();
}
void Evaluator::timeline_push(std::string line) {
    std::unique_lock<std::shared_mutex> lk(timeline_mtx_);
    timeline_.push_back(std::move(line));
}
std::string Evaluator::timeline_snapshot() const {
    std::shared_lock<std::shared_mutex> lk(timeline_mtx_);
    std::string result;
    for (std::size_t i = 0; i < timeline_.size(); ++i)
        result += std::to_string(i) + ":" + timeline_[i] + "\n";
    return result;
}
std::string Evaluator::timeline_tail(std::size_t max_n) const {
    std::shared_lock<std::shared_mutex> lk(timeline_mtx_);
    if (timeline_.empty())
        return "  (empty)\n";
    std::string out;
    std::size_t start = timeline_.size() > max_n ? timeline_.size() - max_n : 0;
    for (std::size_t i = start; i < timeline_.size(); ++i)
        out += "  " + std::to_string(i) + ":" + timeline_[i] + "\n";
    return out;
}
void Evaluator::intend_history_push(IntendRecord rec) {
    std::unique_lock<std::shared_mutex> lk(intend_history_mtx_);
    rec.record_id = next_record_id_++;
    intend_history_.push_back(std::move(rec));
    if (intend_history_.size() > MAX_HISTORY_SIZE)
        intend_history_.erase(intend_history_.begin());
}
} // namespace aura::compiler