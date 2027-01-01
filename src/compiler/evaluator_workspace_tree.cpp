// evaluator_workspace_tree.cpp — P1-h: workspace tree lifecycle + policy hash
// aura.compiler.evaluator module partition. #1566: tenant isolation gates.

module;
#include "core/scale_constants.hh"

#include "runtime_shared.h"
#include "hash_meta.h" // FNV constants (#901)
#include "observability_metrics.h"
#include "core/gc_hooks.h" // gc panic-checkpoint notes (#3850 family)
#include "core/workspace_isolation.hh"
#include "core/self_healing_hooks.h"
#include "security_capabilities.h"
#include "aura_jit_bridge.h" // Issue #2091: aura_set_aot_live_env_frame_version / linear_state_fingerprint
#include <chrono>
#include <cstdio>

module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.core.ast_unparse;
import aura.compiler.value;

namespace aura::compiler {

using types::EvalValue;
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

// Build a 6-key policy hash from a MemoryPolicy. Interned in string_heap_.
// Defined as a member function (not a local lambda) so it can be referenced
// from std::function-captured primitives without dangling.
EvalValue Evaluator::build_policy_hash(const MemoryPolicy& p) {
    std::vector<std::pair<std::string, EvalValue>> kv;
    kv.push_back({"auto-gc", make_bool(p.auto_gc)});
    kv.push_back({"warn-pct", make_int(p.warn_pct)});
    kv.push_back({"critical-pct", make_int(p.critical_pct)});
    kv.push_back({"sample-every", make_int(static_cast<std::int64_t>(p.sample_every))});
    kv.push_back({"cooldown-evals", make_int(static_cast<std::int64_t>(p.cooldown_evals))});
    kv.push_back(
        {"recent-gc-temp-window", make_int(static_cast<std::int64_t>(p.recent_gc_temp_window))});
    auto* ht = FlatHashTable::create(8);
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
        auto kidx = string_heap_.mint(k);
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
        std::scoped_lock hlock(hash_tables_mutex());
        std::scoped_lock slock(alloc_storage_lock_);
        hidx = g_hash_tables.size();
        g_hash_tables.push_back(ht);
        aura_hash_stamp_new_table_owner();
    }
    return make_hash(hidx);
}

EvalValue
Evaluator::build_ast_lifecycle_hash(std::span<const std::pair<std::string, EvalValue>> kv) {
    auto* ht = FlatHashTable::create(::aura::scale::kBits16);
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
        auto kidx = string_heap_.mint(k);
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
        std::scoped_lock hlock(hash_tables_mutex());
        std::scoped_lock slock(alloc_storage_lock_);
        hidx = g_hash_tables.size();
        g_hash_tables.push_back(ht);
        aura_hash_stamp_new_table_owner();
    }
    return make_hash(hidx);
}

// eval_in(ast::Expr*) removed — all evaluation uses eval_flat(FlatAST&) now


void* Evaluator::create_workspace_tree() {
    auto tree = std::make_unique<WorkspaceTree>();
    WorkspaceNode root;
    root.name = "root";
    root.is_root = true;
    root.has_own_flat = true;
    root.flat = nullptr;
    root.pool = nullptr;
    tree->nodes_.push_back(std::move(root));
    return tree.release(); // owned by the caller's slot; freed by destroy_workspace_tree
}

void Evaluator::destroy_workspace_tree(void* wt) {
    if (!wt)
        return;
    const std::unique_ptr<WorkspaceTree> tree{static_cast<WorkspaceTree*>(wt)};
    // Delete owned flats (child workspaces that had COW triggered)
    for (auto& node : tree->nodes_) {
        if (!node.is_root && node.has_own_flat) {
            std::unique_ptr<aura::ast::FlatAST>{node.flat}.reset();
            std::unique_ptr<aura::ast::StringPool>{node.pool}.reset();
            node.flat = nullptr;
            node.pool = nullptr;
        }
    }
}

// Issue #141 AC: lazy COW trigger. Called by mutate:* primitives
// before they modify workspace_flat_. If the active workspace is a
// child that still shares parent's flat, clone it now (COW) so the
// mutation doesn't pollute the parent. No-op for root, already-
// cloned, or read-only workspaces (those return false).
bool Evaluator::trigger_lazy_cow(void* wt) {
    // Issue #1566: COW clone is a mutate-side effect — enforce isolation.
    // Issue #5086: that check denies tenant 0 + Mutate under Restricted
    // (#2385) before the root short-circuit below, so a child layer came
    // back as cow-refused even when workspace 0 mutate:rebind was allowed
    // (#4322, including --preset dev). Issue #5162: evo:trial creates that
    // tree, then switches back to workspace 0. The same check used to
    // refuse the parent's next mutate:rebind ("COW refused (read-only
    // layer)") even though the live source was unchanged and set-code
    // still installed defines. The kernel's own single-tenant tree takes
    // the same exemption require_effect already uses, on the child and
    // again on the parent after the trial returns. Strict, multi-tenant,
    // and a foreign principal stay on the isolation check.
    {
        using aura::compiler::security::kEffectMutate;
        const bool own = kernel_self_workspace_mutate("mutate:rebind", /*ref_tenant=*/0);
        if (!own && !check_workspace_isolation(capability_tenant_id(), capability_tenant_id(),
                                               kEffectMutate, "workspace:cow")) {
            return false;
        }
    }
    if (!wt)
        return true; // no tree yet, nothing to clone
    auto* tree = static_cast<WorkspaceTree*>(wt);
    auto idx = tree->active_idx();
    if (idx == 0 || idx >= tree->size())
        return true; // root, nothing to do
    auto& node = tree->nodes_[idx];
    if (node.has_own_flat)
        return true; // already cloned
    if (node.read_only)
        return false; // can't clone read-only
    const bool cloned = tree->ensure_local_flat(idx);
    if (cloned && tree->nodes_[idx].has_own_flat) {
        auto& node = tree->nodes_[idx];
        if (node.flat) {
            node.flat->set_workspace_cow_epoch(node.cow_epoch);
            node.flat->reset_boundary_observability_counters();
        }
        // Issue #1257: auto-remap + pin COW boundary refs into the child layer.
        const auto pins_before = cow_boundary_pinned_ref_count();
        propagate_cow_pins_after_clone(idx, node.cow_epoch);
        const auto pins_after = cow_boundary_pinned_ref_count();
        const auto remapped = pins_after > pins_before ? pins_after - pins_before : 0;
        bump_stable_ref_cross_layer_validation();
        bump_stable_ref_cow_boundary_pin();
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
            m->workspace_provenance_auto_remapped.fetch_add(remapped, std::memory_order_relaxed);
            m->workspace_cross_layer_validations_on_merge.fetch_add(1, std::memory_order_relaxed);
            if (remapped > 0)
                m->workspace_merge_mismatch_prevented.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (!cloned) {
        // Issue #978: budget-exceeded / refuse path — surface a diagnostic
        // so the mutation is not silently dropped (cow_refused_count alone
        // was invisible to --serve / agent callers).
        auto& refused = tree->nodes_[idx];
        if (refused.cow_refused_count > 0) {
            // Prefer stderr with fixed prefix (no logger in this TU).
            std::fprintf(stderr,
                         "[aura:cow] trigger_lazy_cow refused workspace idx=%u "
                         "(budget exceeded or read-only; cow_refused_count=%llu)\n",
                         idx, static_cast<unsigned long long>(refused.cow_refused_count));
        }
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->workspace_merge_mismatch_prevented.fetch_add(1, std::memory_order_relaxed);
    }
    return cloned;
}

// After trigger_lazy_cow, the active workspace's flat/pool may have
// been reallocated. Call this to refresh the pointers without
// exposing the WorkspaceTree type to callers defined before the type.
bool Evaluator::refresh_active_flat_pool(void* wt, void** out_flat, void** out_pool) {
    if (!wt)
        return false;
    auto* tree = static_cast<WorkspaceTree*>(wt);
    auto* node = tree->active();
    if (!node)
        return false;
    if (out_flat)
        *out_flat = node->flat;
    if (out_pool)
        *out_pool = node->pool;
    return true;
}

// ── Panic auto-rollback (Issue #39) ────────────────────────────
bool Evaluator::save_panic_checkpoint() {
    if (!workspace_flat_ || !workspace_pool_)
        return false;
    // Issue #4598: set-code / restore already stamped the full workspace
    // text. Copy that when the generation still matches so a boundary
    // enter does not unparse. A miss unparses workspace_flat_ into
    // panic_safe_source_ (restore set-codes that string, #4267).
    if (workspace_source_text_valid_ && !workspace_source_text_.empty() &&
        workspace_source_text_generation_ == workspace_flat_->generation()) {
        bool newly_live = false;
        {
            std::scoped_lock alloc_lock(alloc_storage_lock_);
            newly_live = panic_safe_source_.empty();
            panic_safe_source_ = workspace_source_text_;
            panic_safe_string_heap_size_ = string_heap_.size();
            // Issue #5476: cells_/pairs_ are append-only pmr vectors that
            // another body grows under this lock; snapshot their sizes here
            // so a reallocation cannot race the read.
            panic_safe_cells_size_ = cells_.size();
            panic_safe_pairs_size_ = pairs_.size();
        }
        if (newly_live)
            aura::gc_hooks::note_panic_checkpoint_live();
        // Issue #5476: env_frames_ grows under per-shard locks; the
        // published size is the atomic watermark safe to read.
        panic_safe_env_frames_size_ = env_frames_published_size_.load(std::memory_order_acquire);
        // Issue #4717: publish liveness AFTER the source is installed so a
        // body's has_panic_checkpoint() probe (acquire) either sees no
        // checkpoint or a fully installed one — never a string mid-write.
        panic_checkpoint_live_.store(true, std::memory_order_release);
        arm_gc_defer_for_pending_panic();
        bump_panic_checkpoint_save_count();
        bump_longrunning_checkpoint_success();
        return true;
    }
    // Issue #4267: restore set-codes this string as the whole workspace.
    // Unparse workspace_flat_ itself (the :workspace face). The bare
    // (current-source) face is the transient per-eval form; set-coding
    // that back malformed the flat. Do not mint the text onto
    // string_heap_: that vector sits on the monotonic runtime arena, so
    // one checkpoint per mutate:rebind never returned (#4583).
    auto src =
        aura::ast::unparse_to_string(*workspace_flat_, *workspace_pool_, workspace_flat_->root, {});
    if (src.empty())
        return false;
    // Issue #4519: the size snapshot stays under alloc_storage_lock_.
    // The live-CP note is an atomic bump and the cells_/pairs_/env_frames_
    // snapshots do not touch the heap, so they stay outside the lock.
    bool newly_live = false;
    {
        std::scoped_lock alloc_lock(alloc_storage_lock_);
        // Issue #3850: bump live-CP depth only on empty→live transition
        // (re-save of an already-live checkpoint must not double-count).
        newly_live = panic_safe_source_.empty();
        panic_safe_source_ = std::move(src);
        panic_safe_string_heap_size_ = string_heap_.size();
        // Issue #5476: same size snapshot as the cached-source branch.
        panic_safe_cells_size_ = cells_.size();
        panic_safe_pairs_size_ = pairs_.size();
    }
    if (newly_live)
        aura::gc_hooks::note_panic_checkpoint_live();
    // Issue #242 / #1360: snapshot append-only arena sizes so
    // restore_panic_checkpoint can truncate them back (including
    // env_frames_ — append-only EnvId keeps pre-checkpoint ids valid).
    panic_safe_env_frames_size_ = env_frames_published_size_.load(std::memory_order_acquire);
    // Issue #4717: publish liveness after the source install (see above).
    panic_checkpoint_live_.store(true, std::memory_order_release);
    // Issue #1489: arm process-wide GC defer for the recovery window
    // (commit/restore releases). Protects pinned COW / StableNodeRef /
    // EnvFrame from compact_sweep while checkpoint is live.
    arm_gc_defer_for_pending_panic();
    // Issue #548: bump panic_checkpoint_save_count_ so
    // (query:panic-checkpoint-lifecycle-stats) can report
    // the lifetime save count.
    bump_panic_checkpoint_save_count();
    bump_longrunning_checkpoint_success();
    return true;
}

bool Evaluator::restore_panic_checkpoint() {
    if (panic_safe_source_.empty())
        return false;
    auto set_fn = primitives_.lookup("set-code");
    if (!set_fn)
        return false;
    // Issue #4400: this set-code reinstalls panic_safe_source_, the
    // workspace the runtime already saved. It is not a caller install.
    // The Mutate choke stays for every other entry.
    struct PanicReinstallScope {
        PanicReinstallScope() noexcept {
            ++aura::compiler::security::panic_checkpoint_reinstall_depth();
        }
        PanicReinstallScope(const PanicReinstallScope&) = delete;
        PanicReinstallScope& operator=(const PanicReinstallScope&) = delete;
        PanicReinstallScope(PanicReinstallScope&&) = delete;
        PanicReinstallScope& operator=(PanicReinstallScope&&) = delete;
        ~PanicReinstallScope() {
            auto& depth = aura::compiler::security::panic_checkpoint_reinstall_depth();
            if (depth > 0)
                --depth;
        }
    } panic_reinstall_scope;
    // Issue #1583: high-resolution recovery latency (stall budget SLO).
    const auto t0 = std::chrono::steady_clock::now();
    // Issue #4519: the size read + push_back must be atomic under
    // alloc_storage_lock_ — an unlocked reservation can interleave with
    // another fiber's push_string_heap (idx lands on a foreign slot) and
    // the push itself reallocates the pmr::vector under concurrent
    // readers (f64vector-ref/-dot hold const refs into the heap).
    std::size_t idx = 0;
    {
        std::scoped_lock alloc_lock(alloc_storage_lock_);
        idx = string_heap_.mint(panic_safe_source_);
    }
    auto result = (*set_fn)({make_string(idx)});
    bool ok = types::is_bool(result) && types::as_bool(result);
    // Issue #548: bump the lifecycle counters regardless of
    // success — restore attempts (failed or succeeded) count
    // toward the lifetime restore counter. Successful restores
    // additionally bump rollback_success_on_panic_.
    bump_panic_checkpoint_restore_count();
    if (ok) {
        bump_rollback_success_on_panic();
        bump_longrunning_heal_triggers();
        bump_concurrent_safety_recovery_success();
        bump_linear_postmutate_post_rollback_revalidate();
        // Issue #1582: recoverable panic restore feeds the self-heal engine.
        if (aura::core::self_heal::run_self_heal_engine(
                {.kind = "recoverable-panic",
                 .message = "panic-restore",
                 .code = static_cast<std::uint64_t>(panic_safe_cells_size_)}))
            bump_runtime_self_heal();
    }
    if (ok) {
        // Issue #242 / #1360: truncate append-only arenas back to
        // checkpoint sizes — including env_frames_ (append-only
        // EnvId: pre-checkpoint indices stay valid; post ones OOB).
        //
        // The source string we just pushed back is at idx; we
        // resize string_heap_ to idx+1 (= pre-save size + 1) so
        // the source string is preserved while everything added
        // AFTER the save (idx+1 onwards) is truncated away.
        // Issue #4519: the resize reallocates/frees the heap tail, so it
        // must hold alloc_storage_lock_ — a concurrent reader holding a
        // const ref into the heap (f64vector-ref / f64vector-dot) would
        // otherwise walk the vector mid-shrink. string_slot_tenants_ is
        // parallel to the heap and its writers hold the same lock (#4428).
        // Issue #4542: alloc_storage_lock_ is scoped to the arena resizes
        // only. truncate_env_frames_to_checkpoint() below runs a nested
        // MutationBoundaryGuard whose dtor takes mutate_target_mu_ and then
        // (densify fill) alloc_storage_lock_ — holding alloc_storage_lock_
        // across it closed an alloc_storage_lock_ ⇄ mutate_target_mu_ cycle
        // (TSan lock-order-inversion, exposed once the closures/env cycle
        // was fixed). The truncate touches env frames + closures, not the
        // value arenas.
        {
            std::scoped_lock alloc_lock_resize(alloc_storage_lock_);
            std::size_t new_string_heap_size = idx + 1;
            if (new_string_heap_size <= string_heap_.size()) {
                string_heap_.resize(new_string_heap_size);
                // Issue #4428: a reused index must not keep the truncated slot's owner.
                if (string_slot_tenants_.size() > string_heap_.size())
                    string_slot_tenants_.resize(string_heap_.size());
            }
            if (panic_safe_cells_size_ > 0 && panic_safe_cells_size_ <= cells_.size()) {
                cells_.resize(panic_safe_cells_size_);
                truncate_cell_nil_marks(cells_.size()); // Issue #4789
            }
            if (panic_safe_pairs_size_ > 0 && panic_safe_pairs_size_ <= pairs_.size()) {
                {
                    std::scoped_lock storage_lock(alloc_storage_lock_);
                    drain_all_pair_tlabs_locked();
                }
                if (panic_safe_pairs_size_ < pairs_.size())
                    detach_eval_pair_mirrors_range(panic_safe_pairs_size_, pairs_.size(),
                                                   types::make_void().val);
                pairs_.resize(panic_safe_pairs_size_);
                // Issue #5856 stage 11: clear the dropped tail so a bulk
                // append over it starts from zero bits.
                pairs_.clear_freelist_from(pairs_.size());
                pair_workspace_reachable_.clear_from(pairs_.size());
                // Issue #4298: a reused index must not keep the truncated slot's owner.
                if (pair_slot_tenants_.size() > pairs_.size())
                    pair_slot_tenants_.resize(pairs_.size());
            }
            // Issue #425: post-truncate size verification. The
            // mutation stack may have been re-entered between save
            // and restore (e.g. fiber yield + nested Guard stack),
            // in which case the cells_/pairs_ sizes recorded at
            // save time might be deeper than the current values
            // (truncating past 0 would corrupt the arena). Bump a
            // observability counter when the recorded size exceeds
            // the current size — this signals that the snapshot was
            // taken in a different transactional state than the
            // restore. The fix is a future issue (likely: capture
            // a (snapshot_id, generation) pair at save and refuse
            // restore if generation drift exceeds a threshold).
            // For now: don't truncate past current size; bump a
            // counter for observability.
            if (panic_safe_cells_size_ > cells_.size()) {
                bump_panic_checkpoint_size_mismatch();
            }
            if (panic_safe_pairs_size_ > pairs_.size()) {
                bump_panic_checkpoint_size_mismatch();
            }
            // Issue #592: post-restore arena size assert — after a
            // successful truncate the live arena sizes must match the
            // checkpoint snapshot (partial state would break hygiene /
            // reflection invariants on fiber resume).
            if (panic_safe_cells_size_ > 0 && cells_.size() != panic_safe_cells_size_) {
                bump_panic_checkpoint_size_mismatch();
            }
            if (panic_safe_pairs_size_ > 0 && pairs_.size() != panic_safe_pairs_size_) {
                bump_panic_checkpoint_size_mismatch();
            }
            // Issue #4459: resize drops the tail. Freelist ids past the new
            // sizes would mint into the truncated buffer.
            note_file_heap_truncated(pairs_.size(), cells_.size());
        }
        // Issue #1360: actually truncate env_frames_ (was mark-only
        // INVALID_VERSION in #356 — leaked ~8MB/day under panic load).
        // truncate_env_frames_to_checkpoint also soft-marks doomed
        // frames and bumps envframe_post_rollback_invalidations_.
        (void)truncate_env_frames_to_checkpoint();
        // Clear checkpoint after successful restore
        // Issue #4717: has_panic_checkpoint() answers from the liveness atomic
        // (panic_checkpoint_live_), not from the source string. This path
        // clears the fields inline (it keeps #1667's release-gc-defer-last
        // order instead of calling clear_panic_checkpoint()) and never
        // published the clear, so after a successful restore
        // has_panic_checkpoint() stayed TRUE forever: a steal/GC/compact probe
        // believed a checkpoint was still armed, save_panic_checkpoint() could
        // not observe the empty→live transition for note_panic_checkpoint_live(),
        // and the process-wide GC-defer depth the clear released disagreed with
        // the published liveness. Publish the clear BEFORE the source is
        // dropped, the same publication order clear_panic_checkpoint() uses.
        panic_checkpoint_live_.store(false, std::memory_order_release);
        // Issue #3850: pair note_panic_checkpoint_live from save (restore
        // clears fields without clear_panic_checkpoint()).
        if (!panic_safe_source_.empty())
            aura::gc_hooks::note_panic_checkpoint_cleared();
        panic_safe_source_.clear();
        panic_safe_cells_size_ = 0;
        panic_safe_pairs_size_ = 0;
        panic_safe_string_heap_size_ = 0;
        panic_safe_env_frames_size_ = 0;
        // Issue #1489 / #1667: recovery complete — restore GC scheduling.
        // Release after clearing checkpoint fields so a mid-restore
        // exception before this line is still recovered by ~Evaluator
        // (#1667). On success path we release here; on failure path
        // the checkpoint remains live and defer stays armed.
        release_gc_defer_for_pending_panic();
    }
    // Issue #1583: always sample restore latency (success or fail attempt
    // after set-code) so stall budget violations are visible under load.
    {
        const auto t1 = std::chrono::steady_clock::now();
        const auto us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
        record_recovery_latency_us(us, RecoveryLatencyKind::PanicRestore);
    }
    return ok;
}

// Issue #1637: full closed-loop restore on fiber resume. The original
// (Issue #596) only bumped two counters when restore_panic_checkpoint()
// returned true. The hardened version additionally runs the truncate
// + generation + invalidate + walk_active_closures + clear sequence so
// that after a fiber steal + concurrent mutate the live env_frames_,
// closures_, and bridge_epoch tracking are coherent with the
// checkpoint-snapshot, not the post-mutation state. Pairs with
// restore_panic_checkpoint_on_arena_compact_if_needed() + _on_hot_swap_
// below via the shared run_post_restore_lifecycle_close() helper.
void Evaluator::restore_panic_checkpoint_on_fiber_resume_if_needed() noexcept {
    if (!has_panic_checkpoint() ||
        !outermost_mutation_success_flag_.load(std::memory_order_acquire))
        return;
    if (MutationBoundaryGuard::success_flag_load(
            outermost_mutation_success_flag_.load(std::memory_order_acquire)))
        return;
    if (!panic_auto_rollback_)
        return;
    bump_post_steal_checkpoint_restore_total();
    if (!restore_panic_checkpoint())
        return;
    run_post_restore_lifecycle_close(/*safe_total_event=*/true);
}

// Issue #1637: GC compact variant — same body as the resume path but
// without the outermost-flag check (the arena compact hook fires
// independent of the Guard dtor state) and with a path-specific
// counter bumped (post_compact_checkpoint_restore_total). Closed-loop
// restore guarantees that a pending panic checkpoint survives a GC
// compact without leaving env_frames_ / closures_ in a state where a
// later guard dtor commits against the wrong snapshot.
void Evaluator::restore_panic_checkpoint_on_arena_compact_if_needed() noexcept {
    if (!has_panic_checkpoint() ||
        !outermost_mutation_success_flag_.load(std::memory_order_acquire))
        return;
    if (!panic_auto_rollback_)
        return;
    bump_post_compact_checkpoint_restore_total();
    if (!restore_panic_checkpoint())
        return;
    run_post_restore_lifecycle_close(/*safe_total_event=*/false);
}

// Issue #1637: hot-swap deopt variant — invoked from the
// (mutate :hot-swap-fn "name" "new-source") primitive's post-callback path via
// aura_evaluator_hot_swap_panic_restore() trampoline. Bumps
// post_hot_swap_checkpoint_restore_total so re-deopt + recover
// sequences are observable without conflating with steal/compact.
void Evaluator::restore_panic_checkpoint_on_hot_swap_if_needed() noexcept {
    if (!has_panic_checkpoint() ||
        !outermost_mutation_success_flag_.load(std::memory_order_acquire))
        return;
    if (!panic_auto_rollback_)
        return;
    bump_post_hot_swap_checkpoint_restore_total();
    if (!restore_panic_checkpoint())
        return;
    run_post_restore_lifecycle_close(/*safe_total_event=*/false);
}

// Issue #1637: shared body of the three restore_<event>_if_needed()
// variants. truncate_env_frames_to_checkpoint collapses env_frames_
// back to panic_safe_env_frames_size_ (defensive even though
// restore_panic_checkpoint() should already have done the equivalent
// for the underlying heaps). env_generation_ += 1 forces any closure
// captured under the previous generation to see drift on its next
// access. invalidate_post_rollback_env_frames marks bumped frames as
// stale so is_env_frame_stale() returns true (forcing callers to
// re-resolve via the next post-steal refresh). walk_active_closures
// refreshes stale bridge_epoch stamps on the live closures (the
// dual-epoch rebound per #1631). clear_panic_checkpoint releases the
// process-wide GC defer per #1489 / #1667.
//
// On the fiber resume path only, also bumps
// mutation_boundary_steal_safe_total when a boundary was held at the
// moment of restore, so the observability surface distinguishes
// "steal happened" (post_steal_checkpoint_restore_total) from "steal
// happened safely under a held boundary". Pairs with the existing
// mutation_boundary_cross_thread_migration_total from #1373.
void Evaluator::run_post_restore_lifecycle_close(bool safe_total_event) noexcept {
    (void)truncate_env_frames_to_checkpoint();
    env_generation_ = env_generation_ + 1;
    // Issue #4109: the post-restore env_generation_ bump re-definitions
    // nothing (truncate already dropped the doomed frames) — restamp
    // survivor stamps so the env_gen fence (always-empty on mismatch)
    // does not strand captures across the restore close (#2579 module
    // captures). Same critical section as the bump.
    for (auto& fr : env_frames_) {
        if (fr.env_gen_stamp_ != 0)
            fr.env_gen_stamp_ = env_generation_;
    }
    // Issue #2091 / #3267: post-restore does not hold env_frames_mtx_
    // (truncate released it). Shared-lock publish covers the scan.
    publish_live_env_linear_to_bridge();
    invalidate_post_rollback_env_frames();
    walk_active_closures([this](ClosureId /*id*/, Closure& cl) {
        if (is_bridge_stale(cl.bridge_epoch, current_bridge_epoch()))
            cl.bridge_epoch = current_bridge_epoch();
    });
    clear_panic_checkpoint();
    bump_guard_panic_reflect_restores_on_resume();
    bump_macro_hygiene_panic_restamp_from_workspace();

    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        m->cross_fiber_panic_heal_success.fetch_add(1, std::memory_order_relaxed);
        if (safe_total_event && (mutation_boundary_held() || any_active_mutation_boundary()))
            m->mutation_boundary_steal_safe_total.fetch_add(1, std::memory_order_relaxed);
    }
}

// Issue #1638: mutation_log compact at boundary exit success path.
// Delegates to FlatAST::compact_mutation_log() (shrink_to_fit on
// mutation_log_) and bumps mutation_log_compact_bytes_saved by
// the bytes saved. No-op when no workspace_flat_ is wired or the
// log is empty (shrink_to_fit on an empty pmr vector is free; the
// metric stays monotonically meaningful because we only bump on a
// non-zero delta). Cheap when the log is under the compact
// threshold (called from exit_mutation_boundary success path on
// every boundary exit — the threshold check is in the caller).
void Evaluator::compact_mutation_log() noexcept {
    if (!workspace_flat_)
        return;
    const std::size_t saved = workspace_flat_->compact_mutation_log();
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        // Issue #2201: Guard-exit / explicit shrink path observability.
        m->mutation_log_guard_compact_total.fetch_add(1, std::memory_order_relaxed);
        m->mutation_log_last_compact_bytes.store(static_cast<std::uint64_t>(saved),
                                                 std::memory_order_relaxed);
    }
    if (saved > 0)
        bump_mutation_log_compact_bytes_saved(static_cast<std::uint64_t>(saved));
}

// Issue #1638: dual-path consistency gate for EnvFrame dual-path
// (bindings_ vs bindings_symid_ + bindings_linear_ownership_state_)
// access sites. Called from materialize_call_env /
// lookup_by_symid_chain / walk_env_frames / GCEnvWalkFn / JIT Apply
// prologue to verify the frame is not stale (version drift vs
// defuse_version). Returns true when the frame is safe to use;
// false when stale (caller decides whether to fall back to the
// symid path or refuse the access).
//
// On stale detection:
//   - env_frame_version_drift_prevented bumps always (positive control
//     — every detection is counted).
//   - dual_path_stale_fallback_total bumps when `attempt_recover` is
//     true AND the caller-side fallback would be engaged (caller
//     passes `attempt_recover=false` for read-only paths that simply
//     refuse to use a stale frame).
//
// `site` is a free-form string for log/metric attribution.
bool Evaluator::ensure_env_frame_dual_path_consistent(EnvId id, const char* /*site*/) noexcept {
    if (id == NULL_ENV_ID)
        return true;
    // Issue #4529: the range check + version read are authoritative under
    // the frame's shard lock — restore_panic_checkpoint truncates the
    // deque under the same shard uniques, and the previous unlocked
    // check-then-index could assert past the shrunken size on a
    // background fiber. Lock scope ends before is_env_frame_stale (it
    // takes the same shard's shared lock itself).
    {
        std::shared_lock<std::shared_mutex> rlock(
            env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
        if (id >= env_frames_.size()) {
            // OOB — treat as drift (defensive; callers should not pass OOB).
            bump_env_frame_version_drift_prevented();
            return false;
        }
        const EnvFrame& fr = env_frames_[id];
        if (fr.version_ == INVALID_VERSION) {
            bump_env_frame_version_drift_prevented();
            return false;
        }
    }
    if (is_env_frame_stale(id)) {
        bump_env_frame_version_drift_prevented();
        bump_dual_path_stale_fallback_total();
        return false;
    }
    return true;
}

void Evaluator::update_shared_tree_root() {
    if (!workspace_tree_)
        return;
    auto* wt = static_cast<WorkspaceTree*>(workspace_tree_);
    if (wt->size() > 0) {
        auto active = wt->active_idx();
        if (active < wt->size()) {
            wt->nodes_[active].flat = workspace_flat_;
            wt->nodes_[active].pool = workspace_pool_;
            // Issue #2789: do NOT set has_own_flat=true here. That flag means
            // "this layer owns a COW clone and must delete flat/pool" (#1770 /
            // ensure_local_flat). Forcing it on every active non-root made
            // workspace:delete free the shared evaluator workspace_flat_
            // (invalid free / double-free). Only ensure_local_flat may set it.
        }
    }
    // Issue #1405 Option 1: bump workspace_flat_->generation so any
    // fiber that captured the previous generation sees drift on its
    // next eval_flat check. Cheap atomic increment — no extra
    // synchronization cost (the active_node mutation above is
    // already under whatever lock owns workspace_tree_).
    //
    // MUST restamp live node_gen_ after the bump. is_valid(id)
    // requires node_gen_[id] == generation_; bump alone leaves every
    // existing NodeId stale, so (eval-current) after (workspace :create)
    // + (set-code ...) aborts at contract_assert(f->is_valid) —
    // suite/edsl_self_test synthesize:optimize path.
    //
    // The fiber-side check (Option 2 follow-up) still sees the new
    // generation() value; restamp only keeps local NodeIds live for
    // the current evaluator thread.
    if (workspace_flat_) {
        workspace_flat_->bump_generation();
        workspace_flat_->restamp_all_node_generations();
    }
}

void Evaluator::ensure_stable_ref_workspace_consistency() const noexcept {
    // Issue #424: verify WorkspaceTree layer flat/pool pointers
    // stay aligned with the evaluator's active workspace after
    // COW clones, workspace:switch, and update_shared_tree_root.
    // Issue #1566: also count isolation boundary checks (read-only).
    {
        using namespace aura::core::workspace_isolation;
        // Const path: soft check only (does not deny), keeps metrics warm.
        // Issue #2659: check_boundary_ex takes caller_principal + target +
        // ref_tenant + allow_cross_tenant + effects + strict + op + restricted.
        (void)g_workspace_isolation().check_boundary_ex(
            capability_tenant_id_, /*target=*/capability_tenant_id_,
            /*ref_tenant=*/0, /*allow_cross_tenant=*/false, /*required_effects=*/0,
            /*sandbox_strict=*/false, "workspace:consistency",
            /*sandbox_restricted=*/false);
    }
    if (!workspace_tree_)
        return;

    auto bump_violation = [&]() noexcept {
        stable_ref_workspace_tree_violations_.fetch_add(1, std::memory_order_relaxed);
    };

    auto* wt = static_cast<WorkspaceTree*>(workspace_tree_);
    if (wt->active_idx() >= wt->size())
        bump_violation();

    const auto active = wt->active_idx();
    if (active < wt->size()) {
        const auto& node = wt->nodes_[active];
        if (node.flat != workspace_flat_)
            bump_violation();
        if (node.pool != workspace_pool_)
            bump_violation();
    }

    if (!wt->nodes_.empty()) {
        const auto& root = wt->nodes_[0];
        if (root.is_root && root.flat != nullptr && workspace_flat_ != nullptr && active == 0 &&
            root.flat != workspace_flat_) {
            bump_violation();
        }
    }

    for (std::uint32_t idx = 1; idx < wt->size(); ++idx) {
        const auto& node = wt->nodes_[idx];
        if (node.has_own_flat && node.flat == nullptr)
            bump_violation();
        if (node.has_own_flat && node.pool == nullptr)
            bump_violation();
    }
}

Env* Evaluator::copy_env(const Env& e, ast::ASTArena* target) {
    contract_assert(arena_ != nullptr);
    auto* ar = target ? target : arena_;
    Env* env = nullptr;
    // Issue #4070: &env dies when copy_env returns. The caller holds the
    // pointer value. EXEMPT so the arena does not keep the stack slot.
    if (ar)
        env = ar->create_with_cover<Env>(nullptr, "stack-cover-dies-at-return", e);
    return env;
}

} // namespace aura::compiler
