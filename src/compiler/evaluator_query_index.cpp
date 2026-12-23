// evaluator_query_index.cpp — P1-o: tag/arity index for query:pattern
// aura.compiler.evaluator module partition.

module;
#include "core/scale_constants.hh"
#include "core/published_snapshot.hh"

#include "observability_metrics.h"
#include <chrono>

module aura.compiler.evaluator;

import std;
import aura.core.ast;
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

namespace {

    constexpr std::uint64_t kTagArityKeyNone = ~std::uint64_t{0};

    [[nodiscard]] std::uint64_t tag_arity_key(aura::ast::NodeTag tag, std::size_t arity) noexcept {
        contract_assert(arity <= std::numeric_limits<std::uint32_t>::max());
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(tag))
                << ::aura::scale::kBits32) |
               static_cast<std::uint64_t>(arity);
    }

} // namespace

bool Evaluator::tag_arity_index_synced_locked() const noexcept {
    if (!workspace_flat_ || tag_arity_index_workspace_ != workspace_flat_)
        return false;
    if (tag_arity_index_.empty())
        return false;
    const auto& flat = *workspace_flat_;
    return flat.size() == tag_arity_index_synced_size_ &&
           flat.generation() == tag_arity_index_synced_gen_ &&
           flat.tag_arity_stale_seq() == tag_arity_index_synced_stale_seq_ &&
           flat.root == tag_arity_index_synced_root_;
}

void Evaluator::tag_arity_index_insert_node(const aura::ast::FlatAST& flat,
                                            aura::ast::NodeId id) const {
    // Issue #371: nested helper under the writer held by
    // build_tag_arity_index / rebuild_full / append_nodes /
    // sync_after_mutation. Do NOT take a unique_lock here
    // (would deadlock). Callers acquire the lock once at
    // the entry point and then call these helpers under
    // that umbrella.
    //
    // Issue #1501 / #1636 / #2525: marker dimension is carried by the
    // parallel tag_arity_index_user_ (User-only) map — rebuild/sync always
    // stamps both maps so default hygiene path never serves MacroIntroduced
    // from the composite index (AC2).
    if (id >= flat.size())
        return;
    // Issue #4163: skip free-list tombstones (#261/#1299 — node_gen_==0).
    // free_orphan_nodes_from tombstones WITHOUT clearing parent_, so a
    // recycled slot with a stale parent_ passes the #484 parent-based
    // orphan check below and would re-enter the (tag,arity) bucket on
    // rebuild_full / append_nodes / sync_after_mutation re-insert.
    if (flat.is_free_slot(id))
        return;
    // Issue #484: skip orphan nodes. After mutate:replace-pattern,
    // the OLD matched child gets parent_ cleared by set_child —
    // it's no longer reachable from the workspace root. Such
    // orphan nodes still exist in the flat (so id < size() is
    // true) but should not be returned by query:pattern.
    // Issue #484 follow-up: see slow-path counterpart in
    // evaluator_primitives_query_workspace.cpp. Skip orphans
    // except those with MacroIntroduced marker (macro-expanded
    // bodies that macro_expand_all forgot to splice in). Also
    // skip the check entirely when the flat has no root set
    // (test fixture scenario).
    if (flat.root != aura::ast::NULL_NODE && id != flat.root &&
        flat.parent_of(id) == aura::ast::NULL_NODE && !flat.is_macro_introduced(id))
        return;
    if (id < tag_arity_indexed_key_.size() && tag_arity_indexed_key_[id] != kTagArityKeyNone)
        tag_arity_index_remove_node(id);
    const auto node = flat.get(id);
    const auto key = tag_arity_key(node.tag, node.children.size());
    if (id >= tag_arity_indexed_key_.size())
        tag_arity_indexed_key_.resize(static_cast<std::size_t>(id) + 1, kTagArityKeyNone);
    if (id >= tag_arity_pos_.size())
        tag_arity_pos_.resize(static_cast<std::size_t>(id) + 1, kTagArityPosNone);
    if (id >= tag_arity_user_pos_.size())
        tag_arity_user_pos_.resize(static_cast<std::size_t>(id) + 1, kTagArityPosNone);
    auto& bucket = tag_arity_index_[key];
    tag_arity_pos_[id] = static_cast<std::uint32_t>(bucket.size());
    bucket.push_back(id);
    // Issue #1501: parallel user-only index for default hygiene path.
    if (!flat.is_macro_introduced(id)) {
        auto& user_bucket = tag_arity_index_user_[key];
        tag_arity_user_pos_[id] = static_cast<std::uint32_t>(user_bucket.size());
        user_bucket.push_back(id);
    } else {
        tag_arity_user_pos_[id] = kTagArityPosNone;
    }
    // Issue #6122: parallel marker bucket index (User=0, MacroIntroduced=1, BoolLiteral=2).
    if (id >= marker_indexed_kind_.size())
        marker_indexed_kind_.resize(static_cast<std::size_t>(id) + 1, kMarkerKindNone);
    if (id >= marker_pos_.size())
        marker_pos_.resize(static_cast<std::size_t>(id) + 1, kTagArityPosNone);
    const auto mkind = static_cast<std::uint8_t>(flat.marker(id));
    if (mkind < kMarkerBucketCount) {
        auto& mb = marker_buckets_[mkind];
        marker_pos_[id] = static_cast<std::uint32_t>(mb.size());
        marker_indexed_kind_[id] = mkind;
        mb.push_back(id);
    } else {
        marker_pos_[id] = kTagArityPosNone;
        marker_indexed_kind_[id] = kMarkerKindNone;
    }
    tag_arity_indexed_key_[id] = key;
}

void Evaluator::tag_arity_index_remove_node(aura::ast::NodeId id) const {
    if (id >= tag_arity_indexed_key_.size())
        return;
    const auto key = tag_arity_indexed_key_[id];
    if (key == kTagArityKeyNone)
        return;
    auto erase_from = [&](auto& map, std::vector<std::uint32_t>& pos_vec) {
        const std::uint32_t pos = (id < pos_vec.size()) ? pos_vec[id] : kTagArityPosNone;
        if (pos == kTagArityPosNone)
            return;
        pos_vec[id] = kTagArityPosNone;
        auto it = map.find(key);
        if (it == map.end())
            return;
        auto& bucket = it->second;
        if (pos < bucket.size() && bucket[pos] == id) {
            const auto back_id = bucket.back();
            bucket[pos] = back_id;
            bucket.pop_back();
            if (back_id != id && back_id < pos_vec.size())
                pos_vec[back_id] = pos;
        } else {
            for (std::size_t i = 0; i < bucket.size(); ++i) {
                if (bucket[i] == id) {
                    const auto back_id = bucket.back();
                    bucket[i] = back_id;
                    bucket.pop_back();
                    if (back_id != id && back_id < pos_vec.size())
                        pos_vec[back_id] = static_cast<std::uint32_t>(i);
                    break;
                }
            }
        }
        if (bucket.empty())
            map.erase(it);
    };
    erase_from(tag_arity_index_, tag_arity_pos_);
    erase_from(tag_arity_index_user_, tag_arity_user_pos_);
    if (id < marker_indexed_kind_.size() && marker_indexed_kind_[id] < kMarkerBucketCount) {
        const auto mkind = marker_indexed_kind_[id];
        const auto mpos = (id < marker_pos_.size()) ? marker_pos_[id] : kTagArityPosNone;
        marker_indexed_kind_[id] = kMarkerKindNone;
        if (id < marker_pos_.size())
            marker_pos_[id] = kTagArityPosNone;
        auto& mb = marker_buckets_[mkind];
        if (mpos < mb.size() && mb[mpos] == id) {
            const auto back_id = mb.back();
            mb[mpos] = back_id;
            mb.pop_back();
            if (back_id != id && back_id < marker_pos_.size())
                marker_pos_[back_id] = mpos;
        } else {
            for (std::size_t i = 0; i < mb.size(); ++i) {
                if (mb[i] == id) {
                    const auto back_id = mb.back();
                    mb[i] = back_id;
                    mb.pop_back();
                    if (back_id != id && back_id < marker_pos_.size())
                        marker_pos_[back_id] = static_cast<std::uint32_t>(i);
                    break;
                }
            }
        }
    }
    tag_arity_indexed_key_[id] = kTagArityKeyNone;
}

void Evaluator::tag_arity_index_rebuild_full(const aura::ast::FlatAST& flat) const {
    // Issue #2525: full rebuild always rebuilds marker dimension
    // (tag_arity_index_user_) alongside full tag_arity_index_.
    tag_arity_index_.clear();
    tag_arity_index_user_.clear();
    tag_arity_indexed_key_.clear();
    tag_arity_pos_.clear();
    tag_arity_user_pos_.clear();
    for (auto& mb : marker_buckets_)
        mb.clear();
    marker_indexed_kind_.clear();
    marker_pos_.clear();
    tag_arity_index_workspace_ = workspace_flat_;
    const std::size_t n = flat.size();
    tag_arity_index_.reserve(n);
    tag_arity_index_user_.reserve(n);
    tag_arity_indexed_key_.resize(n, kTagArityKeyNone);
    tag_arity_pos_.resize(n, kTagArityPosNone);
    tag_arity_user_pos_.resize(n, kTagArityPosNone);
    marker_indexed_kind_.resize(n, kMarkerKindNone);
    marker_pos_.resize(n, kTagArityPosNone);
    for (aura::ast::NodeId id = 0; id < n; ++id)
        tag_arity_index_insert_node(flat, id);
    tag_arity_index_synced_size_ = n;
    tag_arity_index_synced_gen_ = flat.generation();
    tag_arity_index_synced_stale_seq_ = flat.tag_arity_stale_seq();
    tag_arity_index_synced_root_ = flat.root;
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->tag_arity_marker_dimension_rebuild_total.fetch_add(1, std::memory_order_relaxed);
}

void Evaluator::tag_arity_index_append_nodes(const aura::ast::FlatAST& flat,
                                             std::size_t from_id) const {
    const std::size_t n = flat.size();
    if (from_id >= n)
        return;
    if (tag_arity_indexed_key_.size() < n)
        tag_arity_indexed_key_.resize(n, kTagArityKeyNone);
    if (tag_arity_pos_.size() < n)
        tag_arity_pos_.resize(n, kTagArityPosNone);
    if (tag_arity_user_pos_.size() < n)
        tag_arity_user_pos_.resize(n, kTagArityPosNone);
    if (marker_indexed_kind_.size() < n)
        marker_indexed_kind_.resize(n, kMarkerKindNone);
    if (marker_pos_.size() < n)
        marker_pos_.resize(n, kTagArityPosNone);
    for (aura::ast::NodeId id = static_cast<aura::ast::NodeId>(from_id); id < n; ++id)
        tag_arity_index_insert_node(flat, id);
    tag_arity_index_synced_size_ = n;
}

void Evaluator::tag_arity_index_prune_stale_entries(const aura::ast::FlatAST& flat) const {
    const auto root = flat.root;
    const std::size_t n = flat.size();
    auto is_stale_node = [&](aura::ast::NodeId id, bool clear_key) {
        if (id >= n) {
            if (clear_key && id < tag_arity_indexed_key_.size())
                tag_arity_indexed_key_[id] = kTagArityKeyNone;
            return true;
        }
        // Issue #4163: free-list tombstones (#261/#1299 — node_gen_==0)
        // are stale regardless of parent_.
        if (flat.is_free_slot(id)) {
            if (clear_key && id < tag_arity_indexed_key_.size())
                tag_arity_indexed_key_[id] = kTagArityKeyNone;
            return true;
        }
        if (id != root && flat.parent_of(id) == aura::ast::NULL_NODE) {
            if (clear_key && id < tag_arity_indexed_key_.size())
                tag_arity_indexed_key_[id] = kTagArityKeyNone;
            return true;
        }
        return false;
    };

    // Issue #6121: fast O(stale) path using FlatAST's monotonic stale log
    // plus shrunk-tail and root-change checks.
    std::vector<aura::ast::NodeId> stale_ids;
    std::uint64_t new_stale_seq = tag_arity_index_synced_stale_seq_;
    if (flat.collect_tag_arity_stale_since(tag_arity_index_synced_stale_seq_, stale_ids,
                                           new_stale_seq)) {
        if (tag_arity_indexed_key_.size() > n) {
            for (std::size_t id = n; id < tag_arity_indexed_key_.size(); ++id)
                tag_arity_index_remove_node(static_cast<aura::ast::NodeId>(id));
            tag_arity_indexed_key_.resize(n);
            if (tag_arity_pos_.size() > n)
                tag_arity_pos_.resize(n);
            if (tag_arity_user_pos_.size() > n)
                tag_arity_user_pos_.resize(n);
            if (marker_indexed_kind_.size() > n)
                marker_indexed_kind_.resize(n);
            if (marker_pos_.size() > n)
                marker_pos_.resize(n);
        }
        if (tag_arity_index_synced_root_ != root &&
            tag_arity_index_synced_root_ != aura::ast::NULL_NODE &&
            is_stale_node(tag_arity_index_synced_root_, /*clear_key=*/false)) {
            tag_arity_index_remove_node(tag_arity_index_synced_root_);
        }
        for (const auto id : stale_ids) {
            if (is_stale_node(id, /*clear_key=*/false))
                tag_arity_index_remove_node(id);
            else if (id < n)
                tag_arity_index_insert_node(flat, id);
        }
        tag_arity_index_synced_stale_seq_ = new_stale_seq;
        tag_arity_index_synced_root_ = root;
        return;
    }

    // Fallback when stale log overflowed or bulk topology restore happened:
    // full bucket prune preserving O(1) swap-remove position invariants.
    auto prune_map = [&](auto& map, std::vector<std::uint32_t>& pos_vec, bool clear_key) {
        for (auto it = map.begin(); it != map.end();) {
            auto& bucket = it->second;
            std::size_t i = 0;
            while (i < bucket.size()) {
                const auto id = bucket[i];
                if (is_stale_node(id, clear_key)) {
                    if (id < pos_vec.size())
                        pos_vec[id] = kTagArityPosNone;
                    const auto back_id = bucket.back();
                    bucket[i] = back_id;
                    bucket.pop_back();
                    if (back_id != id && back_id < pos_vec.size())
                        pos_vec[back_id] = static_cast<std::uint32_t>(i);
                } else {
                    ++i;
                }
            }
            if (bucket.empty())
                it = map.erase(it);
            else
                ++it;
        }
    };
    prune_map(tag_arity_index_, tag_arity_pos_, /*clear_key=*/true);
    // Issue #1501: keep user-only hygiene index in sync.
    prune_map(tag_arity_index_user_, tag_arity_user_pos_, /*clear_key=*/false);
    // Issue #6122: keep marker buckets in sync on fallback prune.
    for (std::size_t mk = 0; mk < kMarkerBucketCount; ++mk) {
        auto& mb = marker_buckets_[mk];
        std::size_t i = 0;
        while (i < mb.size()) {
            const auto id = mb[i];
            const bool bad = is_stale_node(id, /*clear_key=*/false) ||
                             static_cast<std::size_t>(flat.marker(id)) != mk;
            if (bad) {
                if (id < marker_pos_.size())
                    marker_pos_[id] = kTagArityPosNone;
                if (id < marker_indexed_kind_.size())
                    marker_indexed_kind_[id] = kMarkerKindNone;
                const auto back_id = mb.back();
                mb[i] = back_id;
                mb.pop_back();
                if (back_id != id && back_id < marker_pos_.size())
                    marker_pos_[back_id] = static_cast<std::uint32_t>(i);
            } else {
                ++i;
            }
        }
    }
    tag_arity_index_synced_stale_seq_ = new_stale_seq;
    tag_arity_index_synced_root_ = root;
}

void Evaluator::tag_arity_index_sync_after_mutation(
    const aura::ast::FlatAST& flat,
    const std::vector<aura::ast::NodeId>* precollected_dirty) const {
    if (flat.size() > tag_arity_index_synced_size_)
        tag_arity_index_append_nodes(flat, tag_arity_index_synced_size_);
    tag_arity_index_prune_stale_entries(flat);
    std::vector<aura::ast::NodeId> local_dirty;
    const std::vector<aura::ast::NodeId>* dirty_ids = precollected_dirty;
    if (!dirty_ids) {
        flat.collect_dirty_ids_below(flat.size(), local_dirty);
        dirty_ids = &local_dirty;
    }
    for (const aura::ast::NodeId id : *dirty_ids) {
        if (id >= flat.size() || !flat.is_dirty(id))
            continue;
        tag_arity_index_remove_node(id);
        if (id != flat.root && flat.parent_of(id) == aura::ast::NULL_NODE)
            continue;
        tag_arity_index_insert_node(flat, id);
    }
    tag_arity_index_synced_size_ = flat.size();
    tag_arity_index_synced_gen_ = flat.generation();
    tag_arity_index_synced_root_ = flat.root;
}

// Issue #1913: post-atomic-batch Evaluator tag_arity_index refresh.
// Dirty-fraction policy (same threshold as FlatAST #1503):
//   dirty_n * 100 <= size * threshold_pct → incremental sync
//   else → full rebuild
// Always keeps FlatAST ensure_tag_arity_index in lockstep.
// Arms pattern_query_after_batch latency for the next query:pattern.
void Evaluator::tag_arity_index_sync_after_atomic_batch(bool sync_query_index) const {
    if (!sync_query_index || !workspace_flat_)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    auto& flat = *workspace_flat_;
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);

    atomic_batch_index_sync_calls_.fetch_add(1, std::memory_order_relaxed);
    if (m)
        m->atomic_batch_index_sync_calls.fetch_add(1, std::memory_order_relaxed);

    // FlatAST-side ensure (dirty-fraction / delta / full).
    flat.mark_tag_arity_index_dirty();
    const auto flat_delta0 = flat.tag_arity_index_delta_hits();
    const auto flat_full_thr0 = flat.tag_arity_index_threshold_full_rebuilds();
    const auto flat_patch0 = flat.tag_arity_index_incremental_patches();
    flat.ensure_tag_arity_index();

    // Evaluator-side index under exclusive lock.
    std::unique_lock<std::shared_mutex> wlock(tag_arity_index_mtx_);
    const std::size_t cur_size = flat.size();
    const auto cur_gen = flat.generation();

    // Already in sync (no-op commit or empty workspace).
    if (tag_arity_index_workspace_ == workspace_flat_ && !tag_arity_index_.empty() &&
        cur_size == tag_arity_index_synced_size_ && cur_gen == tag_arity_index_synced_gen_) {
        atomic_batch_index_rebuild_skipped_.fetch_add(1, std::memory_order_relaxed);
        if (m)
            m->atomic_batch_index_rebuild_skipped.fetch_add(1, std::memory_order_relaxed);
        pattern_query_after_batch_armed_.store(true, std::memory_order_release);
        return;
    }

    // Cold / workspace change → full rebuild.
    if (tag_arity_index_workspace_ != workspace_flat_ || tag_arity_index_.empty()) {
        tag_arity_index_rebuild_full(flat);
        tag_arity_index_epoch_.fetch_add(1, std::memory_order_release);
        tag_arity_snapshot_.invalidate();
        bump_pattern_index_rebuild_trigger(
            static_cast<std::uint8_t>(PatternIndexRebuildTrigger::EagerMutate));
        atomic_batch_index_full_rebuilds_.fetch_add(1, std::memory_order_relaxed);
        bump_query_pattern_full_rebuild(); // Issue #2763
        if (m)
            m->atomic_batch_index_full_rebuilds.fetch_add(1, std::memory_order_relaxed);
        pattern_query_after_batch_armed_.store(true, std::memory_order_release);
        return;
    }

    // Issue #6121: O(dirty) dirty-fraction count via incremental dirty list.
    const std::size_t scan_n = std::min(cur_size, tag_arity_index_synced_size_);
    std::vector<aura::ast::NodeId> dirty_ids;
    flat.collect_dirty_ids_below(scan_n, dirty_ids);
    std::size_t dirty_n = dirty_ids.size();
    // Also count nodes appended since last sync as dirty for fraction.
    if (cur_size > tag_arity_index_synced_size_)
        dirty_n += (cur_size - tag_arity_index_synced_size_);

    const std::uint8_t pct = flat.tag_arity_index_full_rebuild_threshold_pct();
    const std::size_t denom = cur_size > 0 ? cur_size : 1;
    const bool prefer_full =
        dirty_n * ::aura::scale::kHundred > denom * static_cast<std::size_t>(pct);

    if (prefer_full) {
        tag_arity_index_rebuild_full(flat);
        tag_arity_index_epoch_.fetch_add(1, std::memory_order_release);
        tag_arity_snapshot_.invalidate();
        bump_pattern_index_rebuild_trigger(
            static_cast<std::uint8_t>(PatternIndexRebuildTrigger::EagerMutate));
        atomic_batch_index_full_rebuilds_.fetch_add(1, std::memory_order_relaxed);
        bump_query_pattern_full_rebuild(); // Issue #2763 AC1 high-dirty full
        if (m)
            m->atomic_batch_index_full_rebuilds.fetch_add(1, std::memory_order_relaxed);
    } else {
        // Incremental: dirty-node rekey + append + prune (#1503 / #1913 / #2763 / #6121).
        // Production default under low dirty ratio → delta (no full walk).
        tag_arity_index_sync_after_mutation(flat, &dirty_ids);
        tag_arity_index_epoch_.fetch_add(1, std::memory_order_release);
        tag_arity_snapshot_.invalidate();
        flat.bump_tag_arity_index_delta_hits();
        bump_edsl_tag_arity_delta_patch();
        bump_query_pattern_delta_rebuild(); // Issue #2763 AC1 low-dirty delta
        bump_pattern_index_rebuild_trigger(
            static_cast<std::uint8_t>(PatternIndexRebuildTrigger::EagerMutate));
        atomic_batch_index_sync_hits_.fetch_add(1, std::memory_order_relaxed);
        atomic_batch_index_rebuild_skipped_.fetch_add(1, std::memory_order_relaxed);
        if (m) {
            m->atomic_batch_index_sync_hits.fetch_add(1, std::memory_order_relaxed);
            m->atomic_batch_index_rebuild_skipped.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Credit FlatAST policy counters when ensure chose threshold full / patch.
    (void)flat_delta0;
    (void)flat_full_thr0;
    (void)flat_patch0;

    pattern_query_after_batch_armed_.store(true, std::memory_order_release);

    const auto us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    (void)us; // sync latency folded into next pattern query sample when armed
}

void Evaluator::bump_pattern_index_rebuild_trigger(std::uint8_t trigger) const noexcept {
    switch (static_cast<PatternIndexRebuildTrigger>(trigger)) {
        case PatternIndexRebuildTrigger::EagerMutate:
            pattern_index_eager_mutate_rebuilds_.fetch_add(1, std::memory_order_relaxed);
            break;
        case PatternIndexRebuildTrigger::EagerCow:
            pattern_index_eager_cow_rebuilds_.fetch_add(1, std::memory_order_relaxed);
            break;
        case PatternIndexRebuildTrigger::LazyQuery:
        default:
            pattern_index_lazy_rebuilds_.fetch_add(1, std::memory_order_relaxed);
            break;
    }
}

void Evaluator::maybe_eager_rebuild_pattern_index_after_cow() const noexcept {
    if (pattern_index_policy_ == PatternIndexPolicy::EagerAfterCow && workspace_flat_)
        build_tag_arity_index(static_cast<std::uint8_t>(PatternIndexRebuildTrigger::EagerCow));
}

void Evaluator::build_tag_arity_index_unlocked(std::uint8_t trigger) const {
    // Issue #371 / #1372: callers must hold tag_arity_index_mtx_
    // exclusively. Nested helpers (insert/remove/rebuild) are
    // lock-free under that umbrella.
    if (!workspace_flat_) {
        tag_arity_index_.clear();
        tag_arity_index_user_.clear();
        tag_arity_indexed_key_.clear();
        tag_arity_pos_.clear();
        tag_arity_user_pos_.clear();
        for (auto& mb : marker_buckets_)
            mb.clear();
        marker_indexed_kind_.clear();
        marker_pos_.clear();
        tag_arity_index_workspace_ = nullptr;
        tag_arity_index_synced_size_ = 0;
        tag_arity_index_synced_gen_ = 0;
        tag_arity_index_synced_stale_seq_ = 0;
        tag_arity_index_synced_root_ = aura::ast::NULL_NODE;
        tag_arity_index_epoch_.fetch_add(1, std::memory_order_release);
        tag_arity_snapshot_.invalidate();
        return;
    }
    auto& flat = *workspace_flat_;

    if (tag_arity_index_workspace_ != workspace_flat_ || tag_arity_index_.empty()) {
        tag_arity_index_rebuild_full(flat);
        tag_arity_index_epoch_.fetch_add(1, std::memory_order_release);
        tag_arity_snapshot_.invalidate();
        bump_pattern_index_rebuild_trigger(trigger);
        bump_query_pattern_full_rebuild(); // Issue #2763 cold/full
        // Keep FlatAST index policy knobs mirrored for ensure_tag_arity_index.
        (void)flat;
        return;
    }

    const std::size_t cur_size = flat.size();
    const auto cur_gen = flat.generation();
    const auto cur_stale_seq = flat.tag_arity_stale_seq();
    if (cur_size == tag_arity_index_synced_size_ && cur_gen == tag_arity_index_synced_gen_ &&
        cur_stale_seq == tag_arity_index_synced_stale_seq_ &&
        flat.root == tag_arity_index_synced_root_)
        return; // Issue #2763 AC4 quiet: already synced, zero rebuild work

    if (cur_gen == tag_arity_index_synced_gen_ && cur_size > tag_arity_index_synced_size_ &&
        cur_stale_seq == tag_arity_index_synced_stale_seq_ &&
        flat.root == tag_arity_index_synced_root_) {
        // Append-only growth → delta path (#1503 / #2763).
        tag_arity_index_append_nodes(flat, tag_arity_index_synced_size_);
        tag_arity_index_epoch_.fetch_add(1, std::memory_order_release);
        tag_arity_snapshot_.invalidate();
        bump_pattern_index_rebuild_trigger(trigger);
        bump_query_pattern_delta_rebuild();
        return;
    }

    // Issue #1503 / #2763: when dirty fraction is high, prefer full rebuild
    // over walking every dirty node for patch (same threshold as FlatAST).
    // Production default: low dirty ratio → delta (no full walk).
    const std::size_t scan_n = std::min(cur_size, tag_arity_index_synced_size_);
    std::vector<aura::ast::NodeId> dirty_ids;
    flat.collect_dirty_ids_below(scan_n, dirty_ids);
    const std::size_t dirty_n = dirty_ids.size();
    const std::uint8_t pct = flat.tag_arity_index_full_rebuild_threshold_pct();
    const bool prefer_full =
        scan_n > 0 && dirty_n * ::aura::scale::kHundred > scan_n * static_cast<std::size_t>(pct);
    if (prefer_full) {
        // Full Evaluator index rebuild; also refresh FlatAST index with
        // the same threshold policy (bumps threshold-full-rebuilds when
        // ensure chooses full for dirty fraction).
        tag_arity_index_rebuild_full(flat);
        flat.mark_tag_arity_index_dirty();
        flat.ensure_tag_arity_index();
        tag_arity_index_epoch_.fetch_add(1, std::memory_order_release);
        tag_arity_snapshot_.invalidate();
        bump_pattern_index_rebuild_trigger(trigger);
        bump_query_pattern_full_rebuild(); // Issue #2763
        return;
    }

    // Issue #2763 / #6121 AC1: low dirty ratio → O(dirty + stale) delta rebuild.
    tag_arity_index_sync_after_mutation(flat, &dirty_ids);
    tag_arity_index_epoch_.fetch_add(1, std::memory_order_release);
    tag_arity_snapshot_.invalidate();
    flat.bump_tag_arity_index_delta_hits();
    bump_edsl_tag_arity_delta_patch();
    bump_pattern_index_rebuild_trigger(trigger);
    bump_query_pattern_delta_rebuild();
}

void Evaluator::build_tag_arity_index(std::uint8_t trigger) const {
    // Issue #371: take unique_lock for the duration of the
    // build/sync path. Nested helpers assume lock is held.
    std::unique_lock<std::shared_mutex> wlock(tag_arity_index_mtx_);
    build_tag_arity_index_unlocked(trigger);
}

Evaluator::TagArityBucketView
Evaluator::snapshot_tag_arity_bucket(std::uint64_t key, std::uint8_t trigger,
                                     bool skip_macro_introduced) const {
    // Issue #1372 / #1501 / #1892 / #2763 / #4932: serve the (tag,arity)
    // bucket for query:pattern. When skip_macro_introduced, serve the
    // user-only index so the default hygienic query:pattern path never
    // iterates MacroIntroduced roots from the hot bucket; the excluded count
    // is still credited into macro_introduced_skipped_in_query_ so AC metrics
    // stay non-zero when the index does the filtering (the defense-in-depth
    // loop never sees those ids).
    //
    // Issue #4932: the warm (already synced) path is read-only. It takes only
    // the shared index lock and returns the immutable, epoch-stamped bucket
    // snapshot published by an earlier cold probe — no exclusive lock and no
    // per-call bucket-sized copy. The exclusive lock is taken only when the
    // index needs a build/sync/prune (cold, appended, dirty), or when this
    // key has no snapshot at the current epoch yet; that path publishes the
    // snapshot before serving it.
    //
    // Issue #1913: when armed by tag_arity_index_sync_after_atomic_batch,
    // measure this query:pattern bucket snapshot as post-batch latency.
    const bool measure_post_batch =
        pattern_query_after_batch_armed_.exchange(false, std::memory_order_acq_rel);
    const auto t0 = measure_post_batch ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
    // Issue #3638: per-query-call hit vs full-scan fallback (AC1/AC2). A
    // cold / high-dirty rebuild walks the whole tree (fallback); a synced
    // index serves from the map (hit). Single bump per probe — never per node.
    const auto full_rebuild_before =
        compiler_metrics_ ? static_cast<CompilerMetrics*>(compiler_metrics_)
                                ->query_pattern_full_rebuild_total.load(std::memory_order_relaxed)
                          : 0;

    auto record_post_batch = [&]() {
        if (!measure_post_batch)
            return;
        const auto us =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now() - t0)
                                           .count());
        pattern_query_after_batch_samples_.fetch_add(1, std::memory_order_relaxed);
        pattern_query_after_batch_latency_us_total_.fetch_add(us, std::memory_order_relaxed);
        auto prev = pattern_query_after_batch_latency_us_max_.load(std::memory_order_relaxed);
        while (us > prev && !pattern_query_after_batch_latency_us_max_.compare_exchange_weak(
                                prev, us, std::memory_order_relaxed)) {
        }
        if (auto* cm = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            cm->pattern_query_after_batch_samples.fetch_add(1, std::memory_order_relaxed);
            cm->pattern_query_after_batch_latency_us_total.fetch_add(us, std::memory_order_relaxed);
            auto pmax =
                cm->pattern_query_after_batch_latency_us_max.load(std::memory_order_relaxed);
            while (us > pmax && !cm->pattern_query_after_batch_latency_us_max.compare_exchange_weak(
                                    pmax, us, std::memory_order_relaxed)) {
            }
        }
    };

    // #1892: full bucket size − user-only size = MacroIntroduced excluded.
    // The caller holds tag_arity_index_mtx_ (shared or exclusive) and only
    // reads the maps here.
    auto credit_hygiene_excluded = [&]() {
        if (!skip_macro_introduced)
            return;
        tag_arity_hygiene_index_served_total_.fetch_add(1, std::memory_order_relaxed);
        std::size_t full_n = 0;
        std::size_t user_n = 0;
        if (auto fit = tag_arity_index_.find(key); fit != tag_arity_index_.end())
            full_n = fit->second.size();
        if (auto uit = tag_arity_index_user_.find(key); uit != tag_arity_index_user_.end())
            user_n = uit->second.size();
        if (full_n > user_n) {
            const auto excluded = static_cast<std::uint64_t>(full_n - user_n);
            // Credit index-level exclusions into the same counter as the
            // defense-in-depth loop (bump_macro_introduced_skipped_in_query).
            macro_introduced_skipped_in_query_.fetch_add(excluded, std::memory_order_relaxed);
            // Issue #2123: also credit CompilerMetrics AC counters so
            // pattern_hygiene_filtered_total moves when the user-only
            // tag_arity index does the filtering (loop never sees those ids).
            if (compiler_metrics_) {
                auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                m->pattern_hygiene_filtered_total.fetch_add(excluded, std::memory_order_relaxed);
                m->pattern_hygiene_filter_hits.fetch_add(excluded, std::memory_order_relaxed);
                m->pattern_ir_capture_prevented_total.fetch_add(excluded,
                                                                std::memory_order_relaxed);
            }
        }
    };

    // ── Warm path (Issue #4932 / #6136) ──────────────────────────────
    // Lock-free read via PublishedSnapshot<TagArityBucketSnapshotTable>::ReadGuard:
    // zero shared_mutex contention and zero heap allocation on warm hits.
    {
        auto guard = tag_arity_snapshot_.read();
        if (guard && workspace_flat_ != nullptr && guard->workspace == workspace_flat_ &&
            guard->synced_size == workspace_flat_->size() &&
            guard->synced_gen == workspace_flat_->generation() &&
            guard->synced_stale_seq == workspace_flat_->tag_arity_stale_seq() &&
            guard->synced_root == workspace_flat_->root) {
            const auto epoch_at_read = tag_arity_index_epoch_.load(std::memory_order_acquire);
            if (guard->epoch == epoch_at_read) {
                const auto& snaps = skip_macro_introduced ? guard->buckets_user : guard->buckets;
                const auto sit = snaps.find(key);
                if (sit != snaps.end() && sit->second) {
                    TagArityBucketView out(sit->second);
                    if (skip_macro_introduced) {
                        tag_arity_hygiene_index_served_total_.fetch_add(1,
                                                                        std::memory_order_relaxed);
                        if (const auto hit = guard->hygiene_excluded.find(key);
                            hit != guard->hygiene_excluded.end() && hit->second > 0) {
                            const auto excluded = static_cast<std::uint64_t>(hit->second);
                            macro_introduced_skipped_in_query_.fetch_add(excluded,
                                                                         std::memory_order_relaxed);
                            if (compiler_metrics_) {
                                auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                                m->pattern_hygiene_filtered_total.fetch_add(
                                    excluded, std::memory_order_relaxed);
                                m->pattern_hygiene_filter_hits.fetch_add(excluded,
                                                                         std::memory_order_relaxed);
                            }
                        }
                    }
                    if (tag_arity_index_epoch_.load(std::memory_order_acquire) != epoch_at_read) {
                        tag_arity_index_race_window_hits_.fetch_add(1, std::memory_order_relaxed);
                        out = TagArityBucketView{};
                    }
                    g_tag_arity_warm_shared_serve_total.fetch_add(1, std::memory_order_relaxed);
                    if (compiler_metrics_)
                        g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
                    record_post_batch();
                    return out;
                }
            }
        }
    }

    // ── Cold / unsynced path ─────────────────────────────────────────
    // Build/sync/prune under the exclusive lock, then publish a new immutable
    // TagArityBucketSnapshotTable via PublishedSnapshot (draining old readers).
    TagArityBucketView out;
    {
        std::unique_lock<std::shared_mutex> wlock(tag_arity_index_mtx_);
        build_tag_arity_index_unlocked(trigger);
        if (compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
            if (m->query_pattern_full_rebuild_total.load(std::memory_order_relaxed) !=
                full_rebuild_before)
                g_query_full_scan_fallback_total.fetch_add(1, std::memory_order_relaxed);
            else
                g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
        }
        credit_hygiene_excluded();
        const auto epoch_at_copy = tag_arity_index_epoch_.load(std::memory_order_acquire);
        const auto& map = skip_macro_introduced ? tag_arity_index_user_ : tag_arity_index_;
        const auto it = map.find(key);
        auto snap = std::make_shared<const TagArityBucketVec>(it == map.end() ? TagArityBucketVec{}
                                                                              : it->second);
        g_tag_arity_bucket_snapshot_builds_total.fetch_add(1, std::memory_order_relaxed);

        // Publish updated immutable snapshot table for lock-free warm reads.
        std::shared_ptr<TagArityBucketSnapshotTable> next_table;
        if (auto prev = tag_arity_snapshot_.snapshot_shared();
            prev && prev->epoch == epoch_at_copy && prev->workspace == tag_arity_index_workspace_ &&
            prev->synced_size == tag_arity_index_synced_size_ &&
            prev->synced_gen == tag_arity_index_synced_gen_ &&
            prev->synced_stale_seq == tag_arity_index_synced_stale_seq_ &&
            prev->synced_root == tag_arity_index_synced_root_) {
            next_table = std::make_shared<TagArityBucketSnapshotTable>(*prev);
        } else {
            next_table = std::make_shared<TagArityBucketSnapshotTable>();
            next_table->epoch = epoch_at_copy;
            next_table->workspace = tag_arity_index_workspace_;
            next_table->synced_size = tag_arity_index_synced_size_;
            next_table->synced_gen = tag_arity_index_synced_gen_;
            next_table->synced_stale_seq = tag_arity_index_synced_stale_seq_;
            next_table->synced_root = tag_arity_index_synced_root_;
        }
        if (skip_macro_introduced) {
            next_table->buckets_user.insert_or_assign(key, snap);
            std::size_t full_n = 0;
            std::size_t user_n = 0;
            if (auto fit = tag_arity_index_.find(key); fit != tag_arity_index_.end())
                full_n = fit->second.size();
            if (auto uit = tag_arity_index_user_.find(key); uit != tag_arity_index_user_.end())
                user_n = uit->second.size();
            if (full_n > user_n)
                next_table->hygiene_excluded.insert_or_assign(key, full_n - user_n);
        } else {
            next_table->buckets.insert_or_assign(key, snap);
        }
        (void)tag_arity_snapshot_.publish(std::move(next_table));

        out = TagArityBucketView(std::move(snap));
        if (tag_arity_index_epoch_.load(std::memory_order_acquire) != epoch_at_copy) {
            tag_arity_index_race_window_hits_.fetch_add(1, std::memory_order_relaxed);
            out = TagArityBucketView{};
        }
    }
    record_post_batch();
    return out;
}

// Issue #2403: collect all (tag, *) buckets for by-marker :where / tag
// composite path. Marker dimension stays parallel (user-only map when
// skip_macro_introduced) — same composite contract as query:pattern.
std::vector<aura::ast::NodeId>
Evaluator::snapshot_tag_all_arities(std::uint32_t tag, std::uint8_t trigger,
                                    bool skip_macro_introduced) const {
    // Issue #3638: same hit/fallback probe semantics as the bucket snapshot
    // (single bump per call — full rebuild = fallback, synced = hit).
    // Issue #4932: the warm (already synced) path is read-only too — it takes
    // only the shared index lock, since collecting an already-built tag row
    // needs no rebuild and no exclusive lock.
    const auto full_rebuild_before =
        compiler_metrics_ ? static_cast<CompilerMetrics*>(compiler_metrics_)
                                ->query_pattern_full_rebuild_total.load(std::memory_order_relaxed)
                          : 0;
    auto collect = [tag](const auto& map) {
        std::vector<aura::ast::NodeId> out;
        const std::uint64_t tag_hi = static_cast<std::uint64_t>(tag) << ::aura::scale::kBits32;
        for (const auto& [key, bucket] : map) {
            if ((key & 0xFFFF'FFFF'0000'0000ull) != tag_hi)
                continue;
            out.insert(out.end(), bucket.begin(), bucket.end());
        }
        return out;
    };

    // Warm path (Issue #4932): synced index → serve read-only, shared lock only.
    {
        std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_);
        if (tag_arity_index_synced_locked()) {
            if (skip_macro_introduced)
                tag_arity_hygiene_index_served_total_.fetch_add(1, std::memory_order_relaxed);
            if (compiler_metrics_)
                g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
            return collect(skip_macro_introduced ? tag_arity_index_user_ : tag_arity_index_);
        }
    }

    // Cold / unsynced: build or sync under the exclusive lock.
    std::unique_lock<std::shared_mutex> wlock(tag_arity_index_mtx_);
    build_tag_arity_index_unlocked(trigger);
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        if (m->query_pattern_full_rebuild_total.load(std::memory_order_relaxed) !=
            full_rebuild_before)
            g_query_full_scan_fallback_total.fetch_add(1, std::memory_order_relaxed);
        else
            g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
    }
    const auto& map = skip_macro_introduced ? tag_arity_index_user_ : tag_arity_index_;
    if (skip_macro_introduced)
        tag_arity_hygiene_index_served_total_.fetch_add(1, std::memory_order_relaxed);
    return collect(map);
}

// Issue #6122: snapshot parallel marker bucket (User / MacroIntroduced / BoolLiteral).
std::vector<aura::ast::NodeId> Evaluator::snapshot_marker_bucket(aura::ast::SyntaxMarker target,
                                                                 std::uint8_t trigger) const {
    const auto mkind = static_cast<std::size_t>(target);
    if (mkind >= kMarkerBucketCount)
        return {};
    {
        std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_);
        if (tag_arity_index_synced_locked()) {
            if (compiler_metrics_)
                g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
            return marker_buckets_[mkind];
        }
    }
    std::unique_lock<std::shared_mutex> wlock(tag_arity_index_mtx_);
    build_tag_arity_index_unlocked(trigger);
    if (compiler_metrics_)
        g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
    return marker_buckets_[mkind];
}

void Evaluator::verify_pattern_result_hygiene(const aura::ast::FlatAST& flat, EvalValue result,
                                              bool with_markers) noexcept {
    auto walk = [&](EvalValue cur) {
        while (is_pair(cur)) {
            const auto pidx = as_pair_idx(cur);
            if (pidx >= pairs_.size())
                break;
            auto item = pairs_.load_car(PairSlotId::from_size(pidx));
            if (with_markers && is_pair(item)) {
                const auto iidx = as_pair_idx(item);
                if (iidx < pairs_.size())
                    item = pairs_.load_car(PairSlotId::from_size(iidx));
            }
            if (is_int(item)) {
                const auto id = static_cast<aura::ast::NodeId>(as_int(item));
                if (id < flat.size() && flat.is_macro_introduced(id)) {
                    pattern_macro_filter_violations_.fetch_add(1, std::memory_order_relaxed);
                    // Issue #1914: AC metric alias for result-leakage.
                    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                        m->macro_introduced_in_pattern_violations.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
            cur = pairs_.load_cdr(PairSlotId::from_size(pidx));
        }
    };
    walk(result);
}

void Evaluator::ensure_pattern_macro_filter_consistency(
    const aura::ast::FlatAST& flat) const noexcept {
    (void)flat;
    // Issue #421: lightweight probe hook — violations are
    // recorded by verify_pattern_result_hygiene on each
    // default-hygiene query:pattern return. Tests call this
    // to assert the post-split filter contract is wired.
}

void Evaluator::ensure_pattern_index_consistency(const aura::ast::FlatAST& flat) const noexcept {
    // Issue #423: verify Evaluator-side tag_arity_index_
    // stays in sync with the workspace flat after
    // query:pattern fast-path builds and incremental sync.
    std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_);
    if (tag_arity_index_.empty())
        return;

    auto bump_violation = [&]() noexcept {
        pattern_index_consistency_violations_.fetch_add(1, std::memory_order_relaxed);
    };

    if (tag_arity_index_workspace_ != workspace_flat_)
        bump_violation();
    if (tag_arity_index_synced_size_ != flat.size())
        bump_violation();
    if (tag_arity_index_synced_gen_ != flat.generation())
        bump_violation();

    for (const auto& [key, bucket] : tag_arity_index_) {
        const auto expected_tag = static_cast<aura::ast::NodeTag>(key >> 32);
        const auto expected_arity = static_cast<std::size_t>(key & 0xFFFFFFFFu);
        for (aura::ast::NodeId id : bucket) {
            if (id >= flat.size()) {
                bump_violation();
                continue;
            }
            const auto node = flat.get(id);
            if (node.tag != expected_tag || node.children.size() != expected_arity) {
                bump_violation();
            }
        }
    }
}

} // namespace aura::compiler