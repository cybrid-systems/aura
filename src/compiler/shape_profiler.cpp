#include "core/scale_constants.hh"
// shape_profiler.cpp — Shape profiling implementation
//
// Phase 1: Shape infrastructure (#53 Shape-based Speculative JIT)
//
// NOT a C++ module — uses traditional header to avoid C++ module
// recursive type issues.
//
#include "core/runtime_config.hh"
#include "shape_profiler.h"
#include "shape_jit_pass_closedloop_stats.h"
#include "value_tags.h"
#include "core/cpp26_contract_stats.h"
#include "core/arena_auto_policy_stats.h" // Issue #1621: shape churn → arena policy
#include "core/workspace_epoch.hh" // Issue #1964 cycle 2b: aura::core::current_mutation_epoch()
#include <contracts>
#include <cstdint>
#include <cstdlib>
#include <inplace_vector> // Issue #5204: fixed-capacity flush scratch
#include "hash_meta.h"    // FNV constants (#901)

import std;

// Issue #2370 / #2433: C bridges into HotUpdateRegistry.
// Weak defaults let standalone ShapeProfiler unit tests link without
// the full serve; strong defs in hot_update_registry.cpp win in
// production binaries (no circular module include from this TU).
extern "C" __attribute__((weak)) int aura_get_storm_isolation_mode(void) noexcept {
    // Issue #2683: production default = PerEval (2) so concurrent evals under
    // HighMutation preset no longer cross-invalidate via process-global
    // shape_version bump. Env override AURA_SHAPE_STORM_ISOLATION=global
    // restores the legacy process-global bump for experiments / soak tests.
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_SHAPE_STORM_ISOLATION)) {
        if (e[0] == 'g' || e[0] == 'G')
            return 0; // StormIsolation::Global (legacy)
    }
    return 2; // StormIsolation::PerEval (production default per #2683)
}
// Issue #2433: publish ShapeProfiler storm into HotUpdateRegistry so
// StormLevel Shape bit + SpecJIT conservative gate observe isolation
// in the same mutation boundary.
extern "C" void aura_hot_update_set_shape_storm_active(int active);

// We need EvalValue tag helpers. Since value is a C++ module,
// include the relevant inline functions directly (they're constexpr/header-only style).
// The actual EvalValue struct and tag helpers are inline in value.ixx.
// To avoid module dependency, this file only uses the shape.h types.
// The shape_of function is implemented below using raw integer bit tests.
namespace aura::compiler::shape {

// Issue #2256: process-wide Moving-compact observability for pure unit
// tests. shape_profiler is intentionally a non-module TU and cannot
// import aura.core.lifetime_pin; module-inline atomics are not linkable
// via plain extern. Names match lifetime_pin.ixx counters for source-cite
// (scripts/coverage/modules/arena_moving_compaction_coverage.py / test_moving_compact).
namespace {
    std::atomic<std::uint64_t> g_moving_compact_count_total{0};
    std::atomic<std::uint64_t> g_moving_compact_remap_us_total{0};
} // namespace

namespace {

    ShapeDeoptHook g_shape_deopt_hook = nullptr;

    void fire_shape_deopt_hook(FnKey fn, std::uint64_t version,
                               std::uint32_t dirty_scope) noexcept {
        shape_deopt_hook_fire_count.fetch_add(1, std::memory_order_relaxed);
        if (dirty_scope != 0) {
            shape_dirty_hook_fire_count.fetch_add(1, std::memory_order_relaxed);
        }
        if (g_shape_deopt_hook)
            g_shape_deopt_hook(fn, version, dirty_scope);
    }

    ShapeID finish_inline_shape_id(ShapeID id) noexcept {
        contract_assert(is_known_inline_shape_id(id));
        return id;
    }

} // namespace

void set_shape_deopt_hook(ShapeDeoptHook hook) noexcept {
    g_shape_deopt_hook = hook;
}

ShapeDeoptHook shape_deopt_hook() noexcept {
    return g_shape_deopt_hook;
}

// ═══════════════════════════════════════════════════════════════
// shape_of — fast shape classification from tagged int64_t bits
// ═══════════════════════════════════════════════════════════════
//
// Issue #571: uses classify_eval_value_tag() from value_tags.h
// (consteval low-2-bit table + v2 string range check). Contracts
// guard the hot path in debug builds (zero release cost).
//
// Timing: ~2-5ns (bit ops + table dispatch, no heap access)

ShapeID inline_shape_of(std::int64_t val) {
    aura::core::cpp26::record_hotpath_invariant_hit();
    using aura::compiler::types::classify_eval_value_tag_consteval;
    using aura::compiler::types::EvalValueTag;
    using aura::compiler::types::note_value_tag_stability;
    using aura::compiler::types::ref_type;

    // Issue #2259: pure consteval-path classify on the shape hot path
    // (no per-call atomics). Tag stability feed raises Fixnum/Ref
    // confidence for ShapeProfiler speculative decisions.
    const EvalValueTag tag = classify_eval_value_tag_consteval(val);
    note_value_tag_stability(tag);
    // Issue #378 follow-up: test_shape's v1-style boundary cases
    // (kFloatBias - 1, kStringBias + 1, kStringBias - 1) hit values
    // that have no valid v2 encoding (v&3 != 0 for floats, or v&3
    // in a "gap" tag). The old contract_assert would abort; we now
    // map Unknown → SHAPE_UNKNOWN so inline_shape_of is total. Debug
    // builds still assert to catch unintentional calls with garbage.
    if (tag == EvalValueTag::Unknown)
        return finish_inline_shape_id(SHAPE_UNKNOWN);

    switch (tag) {
        case EvalValueTag::Fixnum:
            return finish_inline_shape_id(SHAPE_INT);
        case EvalValueTag::Float:
            return finish_inline_shape_id(SHAPE_FLOAT);
        case EvalValueTag::StringV2:
            return finish_inline_shape_id(SHAPE_STRING);
        case EvalValueTag::Special:
            // Issue #1620: Special encoding contracts (bool true/false/void).
            // Matches cxx26_invariants kSpecial* constants.
            if (val == 3 || val == 7) {
                contract_assert((val & 3) == 3); // Special low2
                return finish_inline_shape_id(SHAPE_BOOL);
            }
            if (val == 11 || val == AURA_V_UNSPEC) { // #4502: unspecified is void-shaped
                contract_assert((val & 3) == 3);
                return finish_inline_shape_id(SHAPE_VOID);
            }
            return finish_inline_shape_id(SHAPE_ANY);
        case EvalValueTag::Ref: {
            inline_shape_ref_dispatch_count.fetch_add(1, std::memory_order_relaxed);
            const auto rt = ref_type(val);
            switch (rt) {
                case aura::compiler::types::RefPair:
                    return finish_inline_shape_id(SHAPE_PAIR);
                case aura::compiler::types::RefVector:
                    return finish_inline_shape_id(SHAPE_VECTOR);
                case aura::compiler::types::RefHash:
                    return finish_inline_shape_id(SHAPE_HASH);
                case aura::compiler::types::RefClosure:
                    return finish_inline_shape_id(SHAPE_CLOSURE);
                default:
                    return finish_inline_shape_id(SHAPE_REF);
            }
        }
        default:
            return finish_inline_shape_id(SHAPE_ANY);
    }
}

static_assert(is_known_inline_shape_id(SHAPE_INT),
              "inline_shape_of int path must be a known ShapeID");

// ═══════════════════════════════════════════════════════════════
// ShapeID computation (FNV-1a style)
// ═══════════════════════════════════════════════════════════════

static ShapeID hash_combine(ShapeID h, ShapeID v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

static ShapeID hash_uint8(ShapeID h, std::uint8_t v) {
    return hash_combine(h, static_cast<ShapeID>(v));
}

static ShapeID hash_int32(ShapeID h, std::int32_t v) {
    return hash_combine(h, static_cast<ShapeID>(v));
}

ShapeID compute_shape_id(const Shape& shape) {
    ShapeID h = ::aura::compiler::stats::kFnvOffsetBasis; // FNV offset
    h = hash_uint8(h, static_cast<std::uint8_t>(shape.tag));
    h = hash_int32(h, shape.type_id);

    switch (shape.tag) {
        case ShapeTag::Any:
        case ShapeTag::Int:
        case ShapeTag::Float:
        case ShapeTag::Bool:
        case ShapeTag::String:
        case ShapeTag::Void:
        case ShapeTag::Ref:
            break;

        case ShapeTag::Pair:
            if (shape.car_shape)
                h = hash_combine(h, shape.car_shape->id);
            if (shape.cdr_shape)
                h = hash_combine(h, shape.cdr_shape->id);
            break;

        case ShapeTag::Vector:
            if (shape.elem_shape)
                h = hash_combine(h, shape.elem_shape->id);
            h = hash_combine(h, static_cast<ShapeID>(shape.min_len));
            h = hash_combine(h, static_cast<ShapeID>(shape.max_len));
            break;

        case ShapeTag::Hash:
            if (shape.key_shape)
                h = hash_combine(h, shape.key_shape->id);
            if (shape.value_shape)
                h = hash_combine(h, shape.value_shape->id);
            break;

        case ShapeTag::Closure:
            h = hash_combine(h, static_cast<ShapeID>(shape.arity));
            if (shape.ret_shape)
                h = hash_combine(h, shape.ret_shape->id);
            break;

        case ShapeTag::Struct:
            h = hash_combine(h, static_cast<ShapeID>(shape.field_count));
            for (std::uint32_t i = 0; i < shape.field_count && shape.union_variants; ++i) {
                if (shape.union_variants[i])
                    h = hash_combine(h, shape.union_variants[i]->id);
            }
            break;

        case ShapeTag::Union:
            h = hash_combine(h, static_cast<ShapeID>(shape.union_count));
            for (std::uint32_t i = 0; i < shape.union_count && shape.union_variants; ++i) {
                if (shape.union_variants[i])
                    h = hash_combine(h, shape.union_variants[i]->id);
            }
            break;
    }
    return h;
}

// ═══════════════════════════════════════════════════════════════
// String conversion
// ═══════════════════════════════════════════════════════════════

const char* shape_tag_name(ShapeTag tag) noexcept {
    switch (tag) {
        case ShapeTag::Any:
            return "any";
        case ShapeTag::Int:
            return "int";
        case ShapeTag::Float:
            return "float";
        case ShapeTag::Bool:
            return "bool";
        case ShapeTag::String:
            return "string";
        case ShapeTag::Void:
            return "void";
        case ShapeTag::Pair:
            return "pair";
        case ShapeTag::Vector:
            return "vector";
        case ShapeTag::Hash:
            return "hash";
        case ShapeTag::Closure:
            return "closure";
        case ShapeTag::Struct:
            return "struct";
        case ShapeTag::Union:
            return "union";
        case ShapeTag::Ref:
            return "ref";
    }
    return "?";
}

std::string format_shape_id(ShapeID id) {
    switch (id) {
        case SHAPE_UNKNOWN:
            return "?";
        case SHAPE_ANY:
            return "any";
        case SHAPE_INT:
            return "Int";
        case SHAPE_FLOAT:
            return "Float";
        case SHAPE_BOOL:
            return "Bool";
        case SHAPE_STRING:
            return "String";
        case SHAPE_VOID:
            return "()";
        case 10:
            return "Pair";
        case 11:
            return "Vector";
        case 12:
            return "Hash";
        case 13:
            return "Closure";
        case 14:
            return "Ref";
        default:
            return "shape#" + std::to_string(id);
    }
}

// ═══════════════════════════════════════════════════════════════
// ShapeProfiler implementation
// ═══════════════════════════════════════════════════════════════

ShapeProfiler::ShapeProfiler() {
    // Issue #2257 / #2433 AC1: production-default HighMutation preset.
    // Soft path remains available via AURA_SHAPE_HIGH_MUTATION=0
    // (unit tests / sandbox). Adaptive partial-relower threshold
    // (#2112) feeds on stability_ratio which HighMutation widens
    // (window_size=2000 vs default 1000; deopt_storm_window=512
    // vs default 256; deopt_storm_threshold=6 vs default 4) so
    // long-running Agent sessions stay more permissive while
    // still isolating storms when they hit the threshold.
    //
    // Issue #2433: apply_preset (not just active_preset_ tag) so
    // window/threshold knobs actually take effect without env.
    if (shape_high_mutation_default_enabled())
        apply_preset(kHighMutationPreset);
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_SHAPE_TLS_MERGE))
        tls_merge_enabled_ = e[0] != '0';
}

ShapeProfiler::~ShapeProfiler() {
    tls_drop_owner_();
}

namespace {
    // Issue #3357: per-fiber observation bucket. Bounded; no heap.
    struct TlsMergeSlot {
        FnKey fn = 0;
        ShapeID shape = 0;
        std::uint32_t count = 0;
        bool last_stable = false;
    };
    struct TlsMergeState {
        ShapeProfiler* owner = nullptr;
        TlsMergeSlot slots[kShapeTlsRecordSlots]{};
    };
    thread_local TlsMergeState g_shape_tls_merge;
} // namespace

// ── Issue #2141 / #2937: lock helpers (per-shard + config) ───
std::size_t ShapeProfiler::shard_index(FnKey fn) noexcept {
    // SplitMix64-style mix so sequential FnKeys spread across shards.
    std::uint64_t x = static_cast<std::uint64_t>(fn);
    x ^= x >> ::aura::scale::kThirty;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> ::aura::scale::kTwentySeven;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> ::aura::scale::kThirtyOne;
    return static_cast<std::size_t>(x % kShapeProfilerShardCount);
}

std::unique_lock<std::shared_mutex> ShapeProfiler::unique_lock_shard_(std::size_t i) const {
    shard_unique_lock_total_.fetch_add(1, std::memory_order_relaxed);
    auto& mtx = shards_[i % kShapeProfilerShardCount].mtx;
    std::unique_lock<std::shared_mutex> lock(mtx, std::try_to_lock);
    if (!lock.owns_lock()) {
        lock_contended_total_.fetch_add(1, std::memory_order_relaxed);
        lock = std::unique_lock<std::shared_mutex>(mtx);
    }
    return lock;
}

std::shared_lock<std::shared_mutex> ShapeProfiler::shared_lock_shard_(std::size_t i) const {
    auto& mtx = shards_[i % kShapeProfilerShardCount].mtx;
    std::shared_lock<std::shared_mutex> lock(mtx, std::try_to_lock);
    if (!lock.owns_lock()) {
        lock_contended_total_.fetch_add(1, std::memory_order_relaxed);
        lock = std::shared_lock<std::shared_mutex>(mtx);
    }
    return lock;
}

ShapeProfiler::ShardUniqueLocks ShapeProfiler::unique_lock_all_shards_() const {
    ShardUniqueLocks locks;
    // Ascending index order — sole multi-shard acquisition order (#2937).
    for (std::size_t i = 0; i < kShapeProfilerShardCount; ++i)
        locks[i] = unique_lock_shard_(i);
    return locks;
}

ShapeProfiler::ShardSharedLocks ShapeProfiler::shared_lock_all_shards_() const {
    ShardSharedLocks locks;
    for (std::size_t i = 0; i < kShapeProfilerShardCount; ++i)
        locks[i] = shared_lock_shard_(i);
    return locks;
}

std::unique_lock<std::shared_mutex> ShapeProfiler::unique_lock_config_() const {
    std::unique_lock<std::shared_mutex> lock(config_mtx_, std::try_to_lock);
    if (!lock.owns_lock()) {
        lock_contended_total_.fetch_add(1, std::memory_order_relaxed);
        lock = std::unique_lock<std::shared_mutex>(config_mtx_);
    }
    return lock;
}

std::shared_lock<std::shared_mutex> ShapeProfiler::shared_lock_config_() const {
    std::shared_lock<std::shared_mutex> lock(config_mtx_, std::try_to_lock);
    if (!lock.owns_lock()) {
        lock_contended_total_.fetch_add(1, std::memory_order_relaxed);
        lock = std::shared_lock<std::shared_mutex>(config_mtx_);
    }
    return lock;
}

void ShapeProfiler::set_window_size(std::uint32_t n) {
    auto lock = unique_lock_config_();
    window_size_ = n;
}

void ShapeProfiler::set_stability_ratio(double r) {
    auto lock = unique_lock_config_();
    stability_ratio_ = r;
}

std::uint32_t ShapeProfiler::window_size() const noexcept {
    auto lock = shared_lock_config_();
    return window_size_;
}

double ShapeProfiler::stability_ratio() const noexcept {
    auto lock = shared_lock_config_();
    return stability_ratio_;
}

void ShapeProfiler::apply_preset(Preset p) {
    auto lock = unique_lock_config_();
    window_size_ = p.window_size;
    stability_ratio_ = p.stability_ratio;
    min_samples_for_stable_ = p.min_samples_for_stable;
    deopt_storm_window_.store(p.deopt_storm_window, std::memory_order_release);
    deopt_storm_threshold_.store(p.deopt_storm_threshold, std::memory_order_release);
    // Issue #2526: default adaptive boost = base threshold (2× under
    // compact-dominated + stable). AURA_SHAPE_STORM_ADAPTIVE_BOOST=0
    // disables raise; N sets explicit boost.
    std::uint32_t boost = p.deopt_storm_threshold;
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_SHAPE_STORM_ADAPTIVE_BOOST)) {
        if (e[0] == '0' && e[1] == '\0')
            boost = 0;
        else {
            char* end = nullptr;
            const unsigned long v = std::strtoul(e, &end, 10);
            if (end != e && v <= 100000ul)
                boost = static_cast<std::uint32_t>(v);
        }
    }
    adaptive_threshold_boost_.store(boost, std::memory_order_release);
    adaptive_threshold_live_.store(p.deopt_storm_threshold, std::memory_order_release);
    g_deopt_storm_adaptive_threshold_atomic().store(p.deopt_storm_threshold,
                                                    std::memory_order_release);
    active_preset_ = p;
}

ShapeProfiler::Preset ShapeProfiler::active_preset() const noexcept {
    auto lock = shared_lock_config_();
    return active_preset_;
}

std::uint32_t ShapeProfiler::min_samples_for_stable() const noexcept {
    auto lock = shared_lock_config_();
    return min_samples_for_stable_;
}

std::uint32_t ShapeProfiler::deopt_storm_window() const noexcept {
    return deopt_storm_window_.load(std::memory_order_acquire);
}

std::uint32_t ShapeProfiler::deopt_storm_threshold() const noexcept {
    return deopt_storm_threshold_.load(std::memory_order_acquire);
}

void ShapeProfiler::set_max_profiles(std::size_t n) {
    max_profiles_.store(n ? n : 1, std::memory_order_release);
}

std::size_t ShapeProfiler::max_profiles() const noexcept {
    return max_profiles_.load(std::memory_order_acquire);
}

std::size_t ShapeProfiler::profile_count() const noexcept {
    const_cast<ShapeProfiler*>(this)->flush_tls_records();
    auto locks = shared_lock_all_shards_();
    std::size_t n = 0;
    for (std::size_t i = 0; i < kShapeProfilerShardCount; ++i)
        n += shards_[i].profiles.size();
    return n;
}

std::uint64_t ShapeProfiler::profile_evictions() const noexcept {
    return profile_evictions_.load(std::memory_order_relaxed);
}

void ShapeProfiler::set_dirty_hook(DirtyHookFn hook) noexcept {
    dirty_hook_.store(hook, std::memory_order_release);
}

void ShapeProfiler::ShapeHistoryRing::push(const ShapeRecord& rec, std::uint32_t window_size) {
    ensure_capacity(window_size);
    if (count < window_size) {
        slots[count++] = rec;
        note_inc(rec.shape_id); // #4166: running histogram tracks the live window
        return;
    }
    note_dec(slots[head].shape_id); // #4166: evicted record leaves the window
    slots[head] = rec;
    head = (head + 1) % window_size;
    note_inc(rec.shape_id);
    history_jitter_reduction_count.fetch_add(1, std::memory_order_relaxed);
}

ShapeID ShapeProfiler::FnProfile::compute_dominant() const {
    if (history.size() == 0)
        return SHAPE_UNKNOWN;

    // Issue #4090: count the closed inline ShapeID set in a stack array —
    // compute_dominant runs under the shard unique_lock on every merge,
    // and the unordered_map heap walk serialized same-FnKey fibers for
    // the allocation's duration. Issue #4166: the array is now the ring's
    // RUNNING histogram (exact multiset of the live window, maintained at
    // push/evict/clear/shrink time), so the merge path reads it in
    // O(buckets) instead of re-walking history under the shard unique_lock
    // — the residual O(window) hold serialized same-FnKey fibers on every
    // TLS merge flush. Residual-bucket semantics unchanged (#4090):
    // out-of-set ids stay dominant-eligible; production ids all come from
    // inline_shape_of, so the residual path is unreachable in practice.
    constexpr std::size_t kDominantBuckets = ShapeHistoryRing::kHistogramBuckets;
    ShapeID best = SHAPE_UNKNOWN;
    std::uint32_t best_count = 0;
    for (std::size_t i = 0; i < kDominantBuckets; ++i) {
        if (history.counts[i] > best_count) {
            best_count = history.counts[i];
            best = i == kDominantBuckets - 1 ? history.residual_last : static_cast<ShapeID>(i);
        }
    }
    // Issue #1519: dominant count cannot exceed history size.
    contract_assert(best_count <= history.size());
    aura::core::cpp26::record_hotpath_invariant_hit();
    return best;
}

bool ShapeProfiler::record_shape_apply_locked_(FnKey fn, ShapeID shape_id, std::uint32_t n) {
    if (n == 0)
        return false;
    bool fire_stability_loss = false;
    std::uint64_t fire_version = 0;
    bool result = false;

    std::uint32_t win = 0;
    double stab = 0.0;
    {
        auto cfg = shared_lock_config_();
        win = window_size_;
        stab = stability_ratio_;
    }
    const std::size_t si = shard_index(fn);
    {
        auto lock = unique_lock_shard_(si);
        auto& profiles = shards_[si].profiles;
        if (profiles.find(fn) == profiles.end())
            maybe_evict_profiles_(si);
        auto& profile = profiles[fn];
        auto& history = profile.history;
        const std::uint64_t now = global_time_.fetch_add(n, std::memory_order_relaxed) + 1;
        profile.last_used = now;
        for (std::uint32_t i = 0; i < n; ++i)
            history.push({shape_id, now - n + 1 + i}, win);
        profile.total_calls += n;
        history_hit_count_.fetch_add(n, std::memory_order_relaxed);

        if (history.size() < kStableThreshold)
            return false;

        // Issue #4166: dominant + dominant count come from the ring's
        // running histogram — no history.for_each under the shard
        // unique_lock. The TLS (fn, shape, n) triple arrives as stack
        // values before the lock; under the lock we only merge counts +
        // flip stability bits.
        auto dominant = profile.compute_dominant();
        const auto dominant_count = history.count_of(dominant);

        const auto hist_size = history.size();
        contract_assert(dominant_count <= hist_size);
        double ratio = static_cast<double>(dominant_count) / static_cast<double>(hist_size);
        contract_assert(ratio >= 0.0 && ratio <= 1.0);
        if (ratio >= stab && profile.is_stable && profile.stable_shape == dominant) {
            return true;
        }

        if (ratio >= stab) {
            // Issue #4600 §4: storm-marked (megamorphic) profiles never
            // re-stabilize — speculation for this fn stays dropped.
            if (profile.mega)
                return false;
            if (!profile.is_stable) {
                shape_stability_hit_count.fetch_add(1, std::memory_order_relaxed);
            }
            profile.is_stable = true;
            profile.stable_shape = dominant;
            profile.last_metric_time = now;
            contract_assert(ratio >= 0.0 && ratio <= 1.0);
            aura::core::cpp26::record_hotpath_invariant_hit();
            return true;
        }

        if (profile.is_stable) {
            mutation_shape_churn_count.fetch_add(1, std::memory_order_relaxed);
            shape_jit_pass::record_stability_churn_deopt();
            shape_jit_pass::record_speculative_win_lost();
            const std::uint64_t epoch = aura::core::current_mutation_epoch();
            profile.version = epoch > profile.version ? epoch : profile.version + 1;
            shape_version_bump_count.fetch_add(1, std::memory_order_relaxed);
            update_deopt_storm_state_(fn);
            fire_stability_loss = true;
            fire_version = profile.version;
        }
        profile.is_stable = false;
        profile.stable_shape = SHAPE_UNKNOWN;
        result = false;
    }

    if (fire_stability_loss) {
        fire_shape_deopt_hook(fn, fire_version, kShapeDirtyScopeStabilityLoss);
        // Issue #3271: fn-ptr load after shard unlock — no std::function
        // copy, no meta_mtx_ on the hook path (Soft unset is a null load).
        if (const DirtyHookFn dirty_hook = dirty_hook_.load(std::memory_order_acquire)) {
            shape_jit_pass::record_dirty_from_shape();
            dirty_hook(fn, kShapeDirtyScopeStabilityLoss);
        }
    }
    return result;
}

void ShapeProfiler::tls_bind_owner_() {
    if (g_shape_tls_merge.owner == this)
        return;
    if (g_shape_tls_merge.owner)
        g_shape_tls_merge.owner->flush_tls_records();
    g_shape_tls_merge.owner = this;
}

void ShapeProfiler::tls_drop_owner_() noexcept {
    if (g_shape_tls_merge.owner != this)
        return;
    g_shape_tls_merge = {};
}

void ShapeProfiler::tls_drop_fn_(FnKey fn) noexcept {
    if (g_shape_tls_merge.owner != this)
        return;
    for (auto& s : g_shape_tls_merge.slots) {
        if (s.fn == fn)
            s = {};
    }
}

bool ShapeProfiler::tls_record_(FnKey fn, ShapeID shape_id, bool& out_stable) {
    tls_bind_owner_();
    TlsMergeSlot* slot = nullptr;
    TlsMergeSlot* empty = nullptr;
    for (auto& s : g_shape_tls_merge.slots) {
        if (s.fn == fn) {
            slot = &s;
            break;
        }
        if (!empty && s.fn == 0)
            empty = &s;
    }
    if (!slot)
        return false; // first observation this window → unique_lock (AC3 ≤1)
    if (slot->shape != shape_id) {
        if (slot->count > 0) {
            out_stable = record_shape_apply_locked_(fn, slot->shape, slot->count);
            tls_merge_batches_total_.fetch_add(1, std::memory_order_relaxed);
        }
        slot->shape = shape_id;
        slot->count = 0;
        slot->last_stable = false;
        return false; // apply new shape via unique_lock
    }
    slot->count++;
    if (slot->count >= kShapeTlsMergeBatch) {
        out_stable = record_shape_apply_locked_(fn, shape_id, slot->count);
        tls_merge_batches_total_.fetch_add(1, std::memory_order_relaxed);
        slot->count = 0;
        slot->last_stable = out_stable;
        return true;
    }
    out_stable = slot->last_stable;
    (void)empty;
    return true;
}

void ShapeProfiler::flush_tls_records() noexcept {
    if (g_shape_tls_merge.owner != this)
        return;
    // Issue #4166: snap the TLS (fn, shape, count) triples to the stack
    // BEFORE the merge takes any shard unique_lock — under the lock the
    // merge only pushes counts into the ring histogram + flips stability
    // bits (no history walk). Releasing the slot before the lock lets a
    // post-flush observation on this fiber start a fresh window without
    // waiting on the merge.
    struct Snap {
        FnKey fn;
        ShapeID shape;
        std::uint32_t count;
    };
    // Issue #5204: capacity is kShapeTlsRecordSlots (8) and the populated
    // count is runtime; std::inplace_vector carries both without a heap
    // allocation, replacing the array + separate counter.
    std::inplace_vector<Snap, kShapeTlsRecordSlots> snaps;
    for (auto& s : g_shape_tls_merge.slots) {
        if (s.fn == 0 || s.count == 0)
            continue;
        snaps.push_back(Snap{s.fn, s.shape, s.count});
        s.count = 0;
    }
    for (const auto& snap : snaps) {
        (void)record_shape_apply_locked_(snap.fn, snap.shape, snap.count);
        tls_merge_batches_total_.fetch_add(1, std::memory_order_relaxed);
    }
}

bool ShapeProfiler::record_shape(FnKey fn, ShapeID shape_id) {
    // The pre (shape_id != SHAPE_UNKNOWN) is on the declaration
    // in shape_profiler.h.
    // Issue #4090: sampled thread-local tick (1/256) instead of a
    // process-wide fetch_add on every IR/JIT result — same policy as
    // note_value_tag_hot_path / the AURA_HOT_RECORD soft-observe path.
    aura::core::cpp26::record_hotpath_invariant_hit_sampled();
    contract_assert(is_known_inline_shape_id(shape_id) || shape_id != SHAPE_UNKNOWN);

    // Issue #3357: TLS coalesce on hot FnKey. First observation this
    // fiber/window unique_locks (≤1 zero extra atomics). Repeats batch
    // into the shard under one unique_lock at kShapeTlsMergeBatch.
    if (tls_merge_enabled_ && fn != 0) {
        bool st = false;
        if (tls_record_(fn, shape_id, st))
            return st;
        st = record_shape_apply_locked_(fn, shape_id, 1);
        tls_bind_owner_();
        TlsMergeSlot* slot = nullptr;
        TlsMergeSlot* empty = nullptr;
        for (auto& s : g_shape_tls_merge.slots) {
            if (s.fn == fn) {
                slot = &s;
                break;
            }
            if (!empty && s.fn == 0)
                empty = &s;
        }
        if (!slot)
            slot = empty;
        if (slot) {
            slot->fn = fn;
            slot->shape = shape_id;
            slot->count = 0;
            slot->last_stable = st;
        }
        return st;
    }
    return record_shape_apply_locked_(fn, shape_id, 1);
}

// Issue #4090: caller holds the shared_lock on shard si. True when fn's
// TLS slot has pending same-shape observations (0 < count < merge batch)
// and the shard profile is already stable on that shape. Pending
// same-shape observations only ever raise the dominant's ratio, so the
// hot reads can answer from the profile without flush_tls_records() —
// the flush's unique_lock + compute_dominant heap walk ran per eval
// result from the second sample of every stable function.
bool ShapeProfiler::tls_pending_stable_read_(FnKey fn, std::size_t si) const {
    if (g_shape_tls_merge.owner != this)
        return false;
    for (const auto& s : g_shape_tls_merge.slots) {
        if (s.fn != fn || s.count == 0 || s.count >= kShapeTlsMergeBatch)
            continue;
        const auto it = shards_[si].profiles.find(fn);
        return it != shards_[si].profiles.end() && it->second.is_stable && !it->second.mega &&
               it->second.stable_shape == s.shape;
    }
    return false;
}

// Issue #4600 §4: megamorphic mark from the JIT deopt-storm policy.
// Sticky for the session: stability cleared, version bumped (cache entries
// stamped with the old version miss on the next probe), and record_shape
// can no longer re-stabilize this profile.
void ShapeProfiler::mark_megamorphic(FnKey fn) {
    const std::size_t si = shard_index(fn);
    auto lock = unique_lock_shard_(si);
    auto& profiles = shards_[si].profiles;
    if (profiles.find(fn) == profiles.end())
        maybe_evict_profiles_(si);
    auto& profile = profiles[fn];
    if (profile.mega)
        return;
    profile.mega = true;
    if (profile.is_stable) {
        profile.is_stable = false;
        profile.stable_shape = SHAPE_UNKNOWN;
        const std::uint64_t epoch = aura::core::current_mutation_epoch();
        profile.version = epoch > profile.version ? epoch : profile.version + 1;
        shape_version_bump_count.fetch_add(1, std::memory_order_relaxed);
        mutation_shape_churn_count.fetch_add(1, std::memory_order_relaxed);
    }
}

bool ShapeProfiler::is_stable(FnKey fn) const {
    const std::size_t si = shard_index(fn);
    {
        // Issue #4090: hot read — answer from the shard when the pending
        // TLS slot cannot flip the answer (see tls_pending_stable_read_).
        auto lock = shared_lock_shard_(si);
        if (tls_pending_stable_read_(fn, si))
            return true;
    }
    const_cast<ShapeProfiler*>(this)->flush_tls_records();
    auto lock = shared_lock_shard_(si);
    auto it = shards_[si].profiles.find(fn);
    return it != shards_[si].profiles.end() && it->second.is_stable && !it->second.mega;
}

bool ShapeProfiler::has_profile(FnKey fn) const {
    // Issue #4510: presence probe for the invalidate arm. A define whose
    // shape was never tracked (tier-JIT faces never call record_shape) still
    // needs the invalidate arm to drop its native and stamp the proof.
    const std::size_t si = shard_index(fn);
    const_cast<ShapeProfiler*>(this)->flush_tls_records();
    auto lock = shared_lock_shard_(si);
    return shards_[si].profiles.find(fn) != shards_[si].profiles.end();
}

ShapeID ShapeProfiler::dominant_shape(FnKey fn) const {
    const std::size_t si = shard_index(fn);
    {
        // Issue #4090: hot read — see tls_pending_stable_read_.
        auto lock = shared_lock_shard_(si);
        if (tls_pending_stable_read_(fn, si)) {
            const auto it = shards_[si].profiles.find(fn);
            if (it != shards_[si].profiles.end())
                return it->second.stable_shape;
        }
    }
    const_cast<ShapeProfiler*>(this)->flush_tls_records();
    auto lock = shared_lock_shard_(si);
    auto it = shards_[si].profiles.find(fn);
    if (it == shards_[si].profiles.end())
        return SHAPE_UNKNOWN;
    return it->second.stable_shape;
}

ShapeSnapshot ShapeProfiler::current_snapshot(FnKey fn) const {
    const std::size_t si = shard_index(fn);
    {
        // Issue #4090: hot read — see tls_pending_stable_read_. Pending
        // same-shape observations never bump the version (only stability
        // loss / invalidate do), so the unflushed snapshot is identical
        // to the flushed one in this state.
        auto lock = shared_lock_shard_(si);
        if (tls_pending_stable_read_(fn, si)) {
            auto it = shards_[si].profiles.find(fn);
            if (it != shards_[si].profiles.end()) {
                ShapeSnapshot snap;
                snap.id = it->second.stable_shape;
                snap.version = it->second.version;
                return snap;
            }
        }
    }
    const_cast<ShapeProfiler*>(this)->flush_tls_records();
    auto lock = shared_lock_shard_(si);
    ShapeSnapshot snap;
    auto it = shards_[si].profiles.find(fn);
    if (it != shards_[si].profiles.end()) {
        snap.id = it->second.stable_shape;
        snap.version = it->second.version;
    }
    return snap;
}

bool ShapeProfiler::invalidate_unlocked_(FnKey fn) {
    // Caller must hold unique lock on the owning shard for `fn`.
    const std::size_t si = shard_index(fn);
    auto& profiles = shards_[si].profiles;
    auto it = profiles.find(fn);
    if (it == profiles.end())
        return false;

    const bool was_stable = it->second.is_stable;
    it->second.history.clear();
    it->second.is_stable = false;
    it->second.stable_shape = SHAPE_UNKNOWN;
    it->second.deopt_count++;
    it->second.version++;
    shape_version_bump_count.fetch_add(1, std::memory_order_relaxed);
    if (was_stable) {
        mutation_shape_churn_count.fetch_add(1, std::memory_order_relaxed);
        shape_jit_pass::record_stability_churn_deopt();
        shape_jit_pass::record_speculative_win_lost();
        aura::core::arena_policy::signal_shape_churn();
        aura::core::arena_policy::signal_dirty_cascade();
    }
    const std::uint64_t epoch = aura::core::current_mutation_epoch();
    if (epoch > it->second.version)
        it->second.version = epoch;
    // Issue #2526: single-fn invalidate is mutation pressure (feeds ring).
    mutation_induced_invalidations_.fetch_add(1, std::memory_order_relaxed);
    update_deopt_storm_state_(fn);
    return was_stable;
}

bool ShapeProfiler::invalidate(FnKey fn) {
    // The pre (fn != 0) is on the declaration in shape_profiler.h.
    tls_drop_fn_(fn);
    bool was_stable = false;
    std::uint64_t version = 0;
    bool found = false;
    const std::size_t si = shard_index(fn);
    {
        auto lock = unique_lock_shard_(si);
        auto& profiles = shards_[si].profiles;
        auto it = profiles.find(fn);
        if (it == profiles.end())
            return false;
        found = true;
        was_stable = invalidate_unlocked_(fn);
        it = profiles.find(fn);
        if (it != profiles.end())
            version = it->second.version;
    }
    if (found) {
        fire_shape_deopt_hook(fn, version, kShapeDirtyScopeInvalidate);
        // Issue #3271: fn-ptr load after shard unlock.
        if (const DirtyHookFn dirty_hook = dirty_hook_.load(std::memory_order_acquire)) {
            shape_jit_pass::record_dirty_from_shape();
            dirty_hook(fn, kShapeDirtyScopeInvalidate);
        }
    }
    return was_stable;
}

void ShapeProfiler::invalidate_all() noexcept {
    tls_drop_owner_();
    // Collect keys under shared multi-shard locks, then invalidate each (hook-safe).
    // Issue #2526: mutation pressure counted per-invalidate_unlocked_ (not here)
    // to avoid double-count with the single-fn path.
    std::vector<FnKey> keys;
    {
        auto locks = shared_lock_all_shards_();
        for (std::size_t i = 0; i < kShapeProfilerShardCount; ++i) {
            keys.reserve(keys.size() + shards_[i].profiles.size());
            for (const auto& [k, _] : shards_[i].profiles)
                keys.push_back(k);
        }
    }
    for (FnKey fn : keys)
        (void)invalidate(fn);
}

// Issue #1521 / #2617 / #2908: Arena compact soft coordination.
// Value-tag shapes (int/float/bool/string/ref-kind) do not depend on
// arena addresses; full invalidate_all would clear history and feed
// the deopt-storm ring, thrashing JIT under multi-round AI self-modify
// + GC. Instead: per-profile version bump + compact-scoped deopt hook,
// keep stable. Process-global shape_version is NOT advanced under
// production PerEval (#2908) — LayoutStamp / SpecJIT process fence
// stays put; compact-only is soft pressure.
//
// *** COMPACT ↛ STORM RING (#2617) ***
// Do NOT call update_deopt_storm_state_ from this path. Compact pressure
// is expected GC pressure, not mutation churn. Gate:
// scripts/coverage/modules/shape_compact_storm_isolation.py
//
// *** COMPACT ↛ PROCESS-GLOBAL shape_version UNDER PerEval (#2908) ***
// Gate: scripts/coverage/modules/shape_compact_no_global_bump.py
//
// *** COMPACT ↛ unique_lock_all_shards_ (#3199) ***
// Gate: scripts/coverage/modules/shape_compact_no_all_shards_lock.py
// Per-shard unique_lock_shard_ only so disjoint record_shape proceeds.
// Issue #3628: the lock set is the shard cone of dirty_or_relocated —
// only shards owning a span key take unique (bitmask dedupe); the old
// 0..N-1 walk re-serialized disjoint traffic for the whole compact
// window (#3199 latency, striped residual).
//
// *** COMPACT ↛ FULL-TABLE DEOPT (#3455) ***
// Gate: scripts/coverage/modules/shape_compact_dirty_fnkey.py
// Version + hook only dirty ∪ relocated FnKeys (span view over the
// define-dirty mask / Moving cone). Empty span → touched==0 no-op.
std::uint32_t ShapeProfiler::on_arena_compact(std::span<const FnKey> dirty_or_relocated) noexcept {
    flush_tls_records();
    arena_compact_calls_.fetch_add(1, std::memory_order_relaxed);
    shape_inval_on_compact_triggered.fetch_add(1, std::memory_order_relaxed);
    // Issue #2256: feed Moving-compact observability counters
    // (process atomics; mirrors the CompilerMetrics fields for pure
    // unit tests). pin_hits + remap_us honor the LifetimePin
    // hard contract under Moving mode.
    const auto t0 = std::chrono::steady_clock::now();

    // Issue #3199: per-shard unique only. unique_lock_all_shards_ would
    // re-serialize disjoint FnKey record_shape for the compact window.
    // Snapshot meta without holding any shard lock (lock-order: never
    // pair shard unique with meta here — invalidate holds shard then meta).
    // Fire hooks after all shard locks drop so callbacks may re-enter.
    struct HookWork {
        FnKey fn;
        std::uint64_t version;
    };
    std::vector<HookWork> hooks_to_fire;
    std::uint32_t ring_before = 0;
    {
        std::scoped_lock<std::mutex> meta(meta_mtx_);
        ring_before = deopt_ring_count_;
    }
    const auto mut_before = mutation_induced_invalidations_.load(std::memory_order_relaxed);
    // Issue #2908: capture process-global version for PerEval contract.
    const auto global_ver_before = shape_version_bump_count.load(std::memory_order_relaxed);
    // Production default PerEval (2): do not advance process-global
    // shape_version from compact-only events. Global (0) env override
    // restores legacy process-wide fence (experiments / soak).
    const int iso_mode = aura_get_storm_isolation_mode();
    const bool allow_global_version_bump = (iso_mode != 2);
    const std::uint64_t epoch = aura::core::current_mutation_epoch();
    std::uint32_t touched = 0;

    // Issue #3455: filter by dirty ∪ relocated FnKeys. Do not walk every
    // profile. One extra span probe per compact, not per record_shape.
    if (!dirty_or_relocated.empty()) {
        if (hooks_to_fire.capacity() < dirty_or_relocated.size())
            hooks_to_fire.reserve(dirty_or_relocated.size());
        // Issue #3628: the unique-lock set is the shard cone of the span —
        // only shards owning a key in dirty_or_relocated take unique here.
        // One unique per hit shard (u64 bitmask dedupe; #2937 keeps the
        // single-acquisition order — no nested multi-shard hold), inner
        // span filter unchanged (#3455). Shards absent from the cone are
        // never locked, so disjoint record_shape proceeds during compact.
        static_assert(kShapeProfilerShardCount <= ::aura::scale::kBits64,
                      "#3628 shard-cone bitmask dedupe assumes <= 64 shards");
        std::uint64_t seen_shards = 0;
        for (FnKey fn : dirty_or_relocated) {
            if (fn == 0)
                continue; // sentinel key — never profiled
            const std::size_t si = shard_index(fn);
            if (seen_shards & (1ull << si))
                continue;
            seen_shards |= (1ull << si);
            auto lock = unique_lock_shard_(si);
            auto& profiles = shards_[si].profiles;
            for (FnKey cfn : dirty_or_relocated) {
                if (shard_index(cfn) != si)
                    continue;
                auto it = profiles.find(cfn);
                if (it == profiles.end())
                    continue;
                auto& profile = it->second;
                const bool was_stable = profile.is_stable;
                profile.version++;
                if (epoch > profile.version)
                    profile.version = epoch;
                // Issue #2908: per-profile version advances for the cone.
                // Process-global shape_version only under Global isolation.
                if (allow_global_version_bump) {
                    shape_version_bump_count.fetch_add(1, std::memory_order_relaxed);
                    g_shape_compact_global_version_bump_total_atomic().fetch_add(
                        1, std::memory_order_relaxed);
                } else {
                    g_shape_compact_global_version_skipped_total_atomic().fetch_add(
                        1, std::memory_order_relaxed);
                }
                ++touched;

                if (was_stable) {
                    shape_stability_post_compact_preserved.fetch_add(1, std::memory_order_relaxed);
                    arena_compact_stable_preserved_.fetch_add(1, std::memory_order_relaxed);
                }

                hooks_to_fire.push_back(HookWork{cfn, profile.version});
                deopt_from_arena_compact_total.fetch_add(1, std::memory_order_relaxed);
                arena_compact_deopt_hooks_.fetch_add(1, std::memory_order_relaxed);
                // Explicitly do NOT call update_deopt_storm_state_(fn).  // #2617
                deopt_storm_compact_suppressed.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    if (touched == 0) {
        deopt_storm_compact_suppressed.fetch_add(1, std::memory_order_relaxed);
        {
            std::scoped_lock<std::mutex> meta(meta_mtx_);
            contract_assert(deopt_ring_count_ == ring_before);
        }
        contract_assert(mutation_induced_invalidations_.load(std::memory_order_relaxed) ==
                        mut_before);
        contract_assert(!last_storm_from_compact_.load(std::memory_order_relaxed));
        return 0;
    }

    // #2617: fail-closed if a future edit feeds the storm ring from compact.
    {
        std::scoped_lock<std::mutex> meta(meta_mtx_);
        contract_assert(deopt_ring_count_ == ring_before);
    }
    contract_assert(mutation_induced_invalidations_.load(std::memory_order_relaxed) == mut_before);
    contract_assert(!last_storm_from_compact_.load(std::memory_order_relaxed));
    // #2908: under PerEval, process-global shape_version must not advance.
    if (!allow_global_version_bump) {
        contract_assert(shape_version_bump_count.load(std::memory_order_relaxed) ==
                        global_ver_before);
    }
    (void)ring_before;
    (void)mut_before;
    (void)global_ver_before;

    // Issue #3271: load after all shard unique locks drop.
    const DirtyHookFn dirty_hook = dirty_hook_.load(std::memory_order_acquire);
    for (const auto& h : hooks_to_fire) {
        fire_shape_deopt_hook(h.fn, h.version, kShapeDirtyScopeArenaCompact);
        if (dirty_hook) {
            shape_jit_pass::record_dirty_from_shape();
            dirty_hook(h.fn, kShapeDirtyScopeArenaCompact);
        }
    }
    // Issue #2256: Moving-compact hard-contract observability
    // counters (process atomics; mirror the per-CompilerMetrics
    // fields for pure unit tests). Cumulative across all ShapeProfiler
    // instances — pin-or-remap honor + remap cost.
    const auto t1 = std::chrono::steady_clock::now();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    g_moving_compact_count_total.fetch_add(1, std::memory_order_relaxed);
    g_moving_compact_remap_us_total.fetch_add(static_cast<std::uint64_t>(us),
                                              std::memory_order_relaxed);
    return touched;
}

// Issue #1521: boundary / fiber-steal exit — re-read stability and
// soft-clear storm flag when it was never justified by mutation churn
// after pure compact pressure (defensive; compact never sets the ring).
double ShapeProfiler::on_boundary_or_fiber_sync(bool clear_compact_only_storm) noexcept {
    flush_tls_records();
    boundary_fiber_sync_calls_.fetch_add(1, std::memory_order_relaxed);
    shape_boundary_post_compact_checks.fetch_add(1, std::memory_order_relaxed);
    shape_fiber_steal_sync_total.fetch_add(1, std::memory_order_relaxed);
    record_shape_fiber_refresh();

    {
        // Issue #2937: storm ring under meta_mtx_; threshold is atomic.
        const std::uint32_t thr = deopt_storm_threshold_.load(std::memory_order_acquire);
        std::scoped_lock<std::mutex> meta(meta_mtx_);
        if (clear_compact_only_storm && deopt_storm_active_.load(std::memory_order_acquire)) {
            if (deopt_ring_count_ < thr) {
                deopt_storm_active_.store(false, std::memory_order_release);
                // Issue #2433: clear published StormLevel Shape bit + force-reason
                // when storm soft-clears (boundary/fiber sync, compact-only).
                g_shape_storm_force_reason_atomic().store(kShapeStormForceReasonNone,
                                                          std::memory_order_release);
                aura_hot_update_set_shape_storm_active(0);
            }
        }
    }
    return shape_stable_ratio();
}

// Issue #1468 / #2526 / #2617: deopt-storm detection helper.
// MUTATION-ONLY — called from invalidate_unlocked_ and from
// record_shape stability-loss. Maintains a ring of (time, fn) pairs
// and sets deopt_storm_active_ when the count in the last
// deopt_storm_window_ events exceeds the (adaptive) threshold.
//
// Issue #2526 adaptive closed-loop:
//   if compact-dominated pressure && shape_stable_ratio high
//     → raise threshold (or suppress enter when only base thr would trip)
//   else mutation-induced deopts >= adaptive_threshold
//     → storm enter + shape_version bump + SpecJIT isolate (hard fence)
// Compact alone never feeds this ring (on_arena_compact skips it) —
// enforced by #2617 gate + contract_assert on ring_count.
//
// Why a per-instance ring (vs global): the storm is local to this
// ShapeProfiler's workload — different evaluators (eval / IR / JIT)
// can run with isolated profilers and not stomp each other.
void ShapeProfiler::update_deopt_storm_state_(FnKey fn) noexcept {
    // #2617: ring events are mutation-sourced only (call-site gate).
    // Adaptive suppress under compact-dominated pressure remains soft
    // (kShapeStormForceReasonAdaptiveSuppress) — never Threshold hard fence.
    // Caller holds unique on owning shard; ring under meta_mtx_.
    // Issue #2937: storm knobs are atomic (no config_mtx_ under shard unique).
    const std::uint32_t win = deopt_storm_window_.load(std::memory_order_acquire);
    const std::uint32_t thr_raw = deopt_storm_threshold_.load(std::memory_order_acquire);
    const std::uint32_t base_thr = thr_raw > 0 ? thr_raw : 1;
    const std::uint32_t boost = adaptive_threshold_boost_.load(std::memory_order_acquire);
    // Do not take config_mtx_ under shard unique (#2937 lock order). Adaptive
    // uses the production default stability bar as the slack baseline.
    const double stab_cfg = kDefaultStabilityRatio;

    // Stable-ratio peek under the already-held shard unique only (never take
    // other shard locks here — deadlock with ordered multi-shard walks).
    const std::size_t si = shard_index(fn);
    std::uint32_t stable = 0;
    std::uint32_t nprof = 0;
    {
        nprof = static_cast<std::uint32_t>(shards_[si].profiles.size());
        for (const auto& [k, p] : shards_[si].profiles) {
            (void)k;
            if (p.is_stable)
                ++stable;
        }
    }
    const double stable_ratio =
        nprof > 0 ? static_cast<double>(stable) / static_cast<double>(nprof) : 0.0;

    std::scoped_lock<std::mutex> meta(meta_mtx_);
    // Push the new event into the ring.
    if (deopt_ring_.size() != win) {
        deopt_ring_.assign(win > 0 ? win : 1, DeoptEvent{0, 0});
    }
    deopt_ring_[deopt_ring_head_] = DeoptEvent{global_time_.load(std::memory_order_relaxed), fn};
    deopt_ring_head_ = (deopt_ring_head_ + 1) % static_cast<std::uint32_t>(deopt_ring_.size());
    if (deopt_ring_count_ < deopt_ring_.size())
        ++deopt_ring_count_;
    // Count deopts in the most-recent `deopt_storm_window_` ring entries.
    const std::uint32_t recent = deopt_ring_count_; // ring sized to window

    // Issue #2526: compute adaptive threshold under compact-dominated
    // + stable profiles (avoid over-isolation after Moving compact).
    std::uint32_t adaptive_thr = base_thr;
    const auto compact = arena_compact_calls_.load(std::memory_order_relaxed);
    const auto mut_inv = mutation_induced_invalidations_.load(std::memory_order_relaxed);
    const bool compact_dominated = compact > 0 && compact >= mut_inv;
    const bool profiles_stable = nprof > 0 && stable_ratio >= (stab_cfg * 0.90); // slight slack
    if (boost > 0 && compact_dominated && profiles_stable)
        adaptive_thr = base_thr + boost;

    adaptive_threshold_live_.store(adaptive_thr, std::memory_order_release);
    g_deopt_storm_adaptive_threshold_atomic().store(adaptive_thr, std::memory_order_release);

    if (recent >= base_thr && recent < adaptive_thr &&
        !deopt_storm_active_.load(std::memory_order_acquire)) {
        // Would have entered under base threshold — suppress (compact+stable).
        adaptive_suppress_total_.fetch_add(1, std::memory_order_relaxed);
        g_deopt_storm_adaptive_suppress_total_atomic().fetch_add(1, std::memory_order_relaxed);
        // Soft marker for Agents (not an active storm).
        g_shape_storm_force_reason_atomic().store(kShapeStormForceReasonAdaptiveSuppress,
                                                  std::memory_order_release);
        return;
    }

    if (recent >= adaptive_thr && !deopt_storm_active_.load(std::memory_order_acquire)) {
        deopt_storm_active_.store(true, std::memory_order_release);
        deopt_storm_total_.fetch_add(1, std::memory_order_relaxed);
        adaptive_enter_total_.fetch_add(1, std::memory_order_relaxed);
        g_deopt_storm_adaptive_enter_total_atomic().fetch_add(1, std::memory_order_relaxed);
        // Issue #2257 / #2433 / #2526: mutation-induced storm enter — HARD fence.
        g_deopt_storm_isolations_total_atomic().fetch_add(1, std::memory_order_relaxed);
        g_shape_storm_force_reason_atomic().store(kShapeStormForceReasonThreshold,
                                                  std::memory_order_release);
        // Issue #2683: production default = PerEval (2). Under PerEval, do
        // NOT bump process-global shape_version — concurrent evals keep
        // their own LayoutStamp.shape_version / SpecJIT isolation epoch.
        // Env override AURA_SHAPE_STORM_ISOLATION=global restores the legacy
        // process-global bump path for experiments. Bump per-eval + global
        // counters here regardless of mode so Agent dashboards distinguish.
        const int iso_mode = aura_get_storm_isolation_mode();
        if (iso_mode == 2) {
            // PerEval: bump per-eval counter, do NOT touch process-global.
            g_shape_storm_per_eval_isolations_total_atomic().fetch_add(1,
                                                                       std::memory_order_relaxed);
        } else {
            // Global (or any non-PerEval mode): bump process-global shape_version.
            bump_shape_version_on_storm_enter();
            g_shape_storm_global_bump_total_atomic().fetch_add(1, std::memory_order_relaxed);
        }
        g_shape_version_at_storm_atomic().store(current_global_shape_version(),
                                                std::memory_order_release);
        aura_hot_update_set_shape_storm_active(1);
    }
}

// Issue #1468 / #2141 / #2937: ratio accessors under multi-shard shared locks.
double ShapeProfiler::shape_stable_ratio() const noexcept {
    const_cast<ShapeProfiler*>(this)->flush_tls_records();
    auto locks = shared_lock_all_shards_();
    std::uint32_t stable = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < kShapeProfilerShardCount; ++i) {
        for (const auto& [k, p] : shards_[i].profiles) {
            (void)k;
            ++n;
            if (p.is_stable)
                ++stable;
        }
    }
    if (n == 0)
        return 0.0;
    return static_cast<double>(stable) / static_cast<double>(n);
}

double ShapeProfiler::deopt_rate_per_fn() const noexcept {
    auto locks = shared_lock_all_shards_();
    std::uint64_t total_deopt = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < kShapeProfilerShardCount; ++i) {
        for (const auto& [k, p] : shards_[i].profiles) {
            (void)k;
            ++n;
            total_deopt += p.deopt_count;
        }
    }
    if (n == 0)
        return 0.0;
    return static_cast<double>(total_deopt) / static_cast<double>(n);
}

double ShapeProfiler::history_hit_rate() const noexcept {
    const auto hits = history_hit_count_.load(std::memory_order_relaxed);
    const auto misses = history_miss_count_.load(std::memory_order_relaxed);
    const auto total = hits + misses;
    if (total == 0)
        return 0.0;
    return static_cast<double>(hits) / static_cast<double>(total);
}

ShapeFnMetrics ShapeProfiler::metrics(FnKey fn) const {
    const_cast<ShapeProfiler*>(this)->flush_tls_records();
    const std::size_t si = shard_index(fn);
    auto lock = shared_lock_shard_(si);
    ShapeFnMetrics m;
    auto it = shards_[si].profiles.find(fn);
    if (it == shards_[si].profiles.end())
        return m;

    auto& p = it->second;
    m.total_calls = p.total_calls;
    m.deopt_count = p.deopt_count;

    std::unordered_set<ShapeID> seen;
    p.history.for_each([&](const ShapeRecord& rec) { seen.insert(rec.shape_id); });
    m.unique_shapes_seen = static_cast<std::uint32_t>(seen.size());

    if (p.history.size() >= kStableThreshold) {
        auto dominant = p.compute_dominant();
        auto dominant_count = 0;
        p.history.for_each([&](const ShapeRecord& rec) {
            if (rec.shape_id == dominant)
                dominant_count++;
        });
        m.shape_stability_ratio = static_cast<double>(dominant_count) / p.history.size();
    }

    if (p.total_calls > 0 && p.deopt_count > 0) {
        m.shape_change_frequency = (p.deopt_count * ::aura::scale::kThousand) / p.total_calls;
    }
    m.is_good_deopt_candidate = (m.shape_change_frequency < 10);

    return m;
}

void ShapeProfiler::reset() {
    tls_drop_owner_();
    auto locks = unique_lock_all_shards_();
    for (std::size_t i = 0; i < kShapeProfilerShardCount; ++i)
        shards_[i].profiles.clear();
    global_time_.store(0, std::memory_order_relaxed);
    profile_evictions_.store(0, std::memory_order_relaxed);
    {
        std::scoped_lock<std::mutex> meta(meta_mtx_);
        deopt_ring_.clear();
        deopt_ring_head_ = 0;
        deopt_ring_count_ = 0;
    }
    deopt_storm_active_.store(false, std::memory_order_release);
}

void ShapeProfiler::maybe_evict_profiles_(std::size_t shard_i) {
    // Caller must hold unique lock on shard_i. Issue #992 / #2937:
    // per-shard cap ≈ max_profiles_/N so total capacity ~ max_profiles_.
    // max_profiles_ is only written under config unique; relaxed load is OK
    // for eviction (slight overshoot is acceptable). Avoid config lock under
    // shard unique (lock-order discipline).
    const std::size_t max_p = max_profiles_.load(std::memory_order_acquire);
    const std::size_t shard_cap =
        std::max<std::size_t>(1, (max_p ? max_p : 1) / kShapeProfilerShardCount + 1);
    auto& profiles = shards_[shard_i % kShapeProfilerShardCount].profiles;
    while (profiles.size() >= shard_cap && !profiles.empty()) {
        auto victim = profiles.begin();
        std::uint64_t oldest = victim->second.last_used;
        for (auto it = profiles.begin(); it != profiles.end(); ++it) {
            if (it->second.last_used < oldest) {
                oldest = it->second.last_used;
                victim = it;
            }
        }
        profiles.erase(victim);
        profile_evictions_.fetch_add(1, std::memory_order_relaxed);
    }
}

std::vector<FnKey> ShapeProfiler::tracked_fns() const {
    const_cast<ShapeProfiler*>(this)->flush_tls_records();
    auto locks = shared_lock_all_shards_();
    std::vector<FnKey> keys;
    for (std::size_t i = 0; i < kShapeProfilerShardCount; ++i) {
        keys.reserve(keys.size() + shards_[i].profiles.size());
        for (const auto& [k, _] : shards_[i].profiles)
            keys.push_back(k);
    }
    return keys;
}

} // namespace aura::compiler::shape
