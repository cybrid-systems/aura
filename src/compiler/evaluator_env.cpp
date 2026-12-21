// evaluator_env.cpp — P1-d: Env, EnvFrame, EnvView, and env-frame arena
// aura.compiler.evaluator module partition.

module;

#include "runtime_shared.h"
#include <array>
#include <atomic>
#include "core/atomic_fence_port.h"
#include "observability_metrics.h"
#include "gc_coord_scope.h"  // Issue #2131: pin → cascade → audit
#include "aura_jit_bridge.h" // Issue #2091 / #3267: live env/linear + combined bridge state
#include "compiler/bridge_epoch_zero_stats.h" // Issue #2930: zero-epoch counters
#include "core/densify_consistency_report.h"  // Issue #2368: DensifyRemapPairingResult
#include "typed_mutation_audit.h" // Issue #3612: densify pairing fail shares the #3548 green-face strip
#include "serve/fiber.h"          // Issue #2498: orphan_root_release registration on fiber context
#include "env_frame_arena.hh"     // Issue #4790: loud EnvFrame arena exhaustion
#include "compiler/linear_frame_sweep_budget.hh" // Issue #5274: bounded frame sweep

#include <cstdlib> // Issue #2930: getenv AURA_BRIDGE_EPOCH_LEGACY_TRUST

#include "core/request_arena.hh"
#include "core/runtime_config.hh"
module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.core.arena; // Issue #4386: moving_compact_feature_enabled
import aura.core.error;
import aura.core.envframe_lifetime;   // Issue #2164: hold-pin compact gate
import aura.core.lifetime_pin;        // Issue #2353: linear_root_snapshot for revalidate
import aura.compiler.root_remap_pass; // Issue #2368: last_root_remap_any_fail
import aura.compiler.value;

namespace aura::compiler {

// Issue #2116: process-wide dual-path desync policy.
// 0 = Hard (production default): never continue with half-consistent frame.
// 1 = Soft (compat/debug): legacy materialize + GC walk continue.
namespace {
    std::atomic<int> g_envframe_dual_path_desync_mode{0};
    // Issue #4464: #2116 capture desync checks. Once per snapshot build.
    std::atomic<std::uint64_t> g_capture_dual_diverge_checks{0};
} // namespace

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

// Issue #2091 / #3267: publish hook used at env_generation_ bump
// sites (member function so it sees env_frames_ directly without
// needing a public view accessor). Captures both env_frame_version
// + linear_state_fingerprint in one shot so the AOT bridge sees
// a consistent pair. O(n*m) over active EnvFrames but
// env_generation_ bumps are rare (compact / truncate / rollback)
// — the scan is acceptable. The C-linkage bridge hooks come
// from aura_jit_bridge.h (included in the global module fragment).
//
// Issue #3267: env_frames_mtx_ is non-recursive. Unlocked callers
// (post-restore) take shared_lock here. compact / truncate already
// hold unique_lock and must call the holding-lock sibling — a
// nested shared_lock would deadlock.
void Evaluator::publish_live_env_linear_to_bridge() const noexcept {
    std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> env_rlock;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        env_rlock[ef_i] =
            std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
    publish_live_env_linear_to_bridge_holding_env_lock();
}

void Evaluator::publish_live_env_linear_to_bridge_holding_env_lock() const noexcept {
    std::uint8_t max_lin = 0;
    for (const auto& fr : env_frames_) {
        for (auto v : fr.bindings_linear_ownership_state_) {
            if (v > max_lin)
                max_lin = v;
        }
    }
    // Issue #3267: one packed store so readers cannot observe
    // env_generation_ bumped with a stale max_lin (or the reverse).
    aura_set_aot_live_bridge_state(env_generation_, max_lin);
}

// Issue #1365 / #2129: stamp bridge_epoch + aggregate linear_state.
void Evaluator::stamp_closure_bridge_epoch(Closure& cl) const noexcept {
    // Issue #3267: cl.bridge_epoch is a closure-creation timestamp,
    // not coupled to the env_frames_ sample below. Read
    // current_bridge_epoch() before env_frames_mtx_ on purpose —
    // is_bridge_stale compares this stamp to the live epoch,
    // independent of max_lin. Moving the read inside the lock
    // would change concurrent staleness detection.
    cl.bridge_epoch = current_bridge_epoch();
    // Aggregate max linear ownership from captured EnvFrame bindings.
    std::uint8_t max_lin = 0;
    if (cl.env_id != NULL_ENV_ID) {
        std::shared_lock<std::shared_mutex> env_rlock(
            env_frame_shards_[env_frame_shard_index(cl.env_id)].mu); // Issue #3900
        if (cl.env_id < env_frames_.size()) {
            const auto& fr = env_frames_[cl.env_id];
            for (auto v : fr.bindings_linear_ownership_state_) {
                if (v > max_lin)
                    max_lin = v;
            }
        }
    }
    // #5477: workspace body epoch (kept after the bridge timestamp and the
    // env-frame sample; the #3267 source contract pins that ordering).
    if (cl.workspace_epoch == Closure::kNoWorkspaceEpoch && cl.flat && cl.flat == workspace_flat_)
        cl.workspace_epoch = workspace_mutation_epoch_.load();
    // Host-tracked fingerprint when frame has no linear yet but host does.
    if (max_lin == 0)
        max_lin = aura_get_aot_live_linear_state_fingerprint();
    cl.linear_state = max_lin;
    if (max_lin != 0) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->linear_closure_state_stamp_total.fetch_add(1, std::memory_order_relaxed);
    }
}

// Issue #4585: stamp_closure_bridge_epoch stores current_bridge_epoch(),
// which is the mutation epoch. While that epoch is still 0, tracking is
// inactive and is_bridge_stale(0, 0) is fresh. set-code's #3691 bump is
// the first time the epoch leaves 0, and it does not restamp. Every host
// closure then fails is_bridge_stale as an unstamped tombstone and
// materialize_call_env skips the #4350 capture snapshot on every call.
// Birth stamps (bridge 0, live, not a must-deopt poison) become the epoch
// just published. Closures created after tracking is active still go
// through stamp_closure_bridge_epoch; a later real bump leaves these
// stamps behind on purpose. Compact's restamp still leaves 0 alone.
void Evaluator::adopt_pre_tracking_closure_bridge_epochs() noexcept {
    const auto cur = current_bridge_epoch();
    if (cur == 0)
        return;
    std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> wlock;
    for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
        wlock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
    bump_closures_apply_epoch(); // Issue #3832
    for (auto& cl_sh : closures_shards_) {
        for (auto& [id, cl] : cl_sh.map) {
            (void)id;
            if (cl.bridge_epoch != 0)
                continue;
            if (cl.must_deopt_before_next_call)
                continue;
            if (!cl.lifetime_valid_for_views())
                continue;
            cl.bridge_epoch = cur;
        }
    }
}

// Issue #4585 / #2569: soft recover for a bridge bump that did not go
// through expire_stale_live_closures_. A usable tree-walker body is still
// the closure's own flat (set-code keeps the previous arena alive). Match
// the epoch just published so materialize_call_env stays on the capture
// snapshot. Unstamped 0 stays 0 (#2930). must-deopt and a cleared view
// stay stale.
void Evaluator::restamp_usable_closure_bridge_epochs() noexcept {
    const auto cur = current_bridge_epoch();
    if (cur == 0)
        return;
    std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> wlock;
    for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
        wlock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
    bump_closures_apply_epoch(); // Issue #3832
    for (auto& cl_sh : closures_shards_) {
        for (auto& [id, cl] : cl_sh.map) {
            (void)id;
            if (cl.bridge_epoch == 0 || cl.bridge_epoch == cur)
                continue;
            if (cl.must_deopt_before_next_call)
                continue;
            if (!cl.lifetime_valid_for_views())
                continue;
            const bool body_usable = cl.flat && cl.pool && cl.body_id != aura::ast::NULL_NODE &&
                                     cl.body_id < cl.flat->size();
            if (!body_usable)
                continue;
            cl.bridge_epoch = cur;
        }
    }
}

// Issue #1365 / #2930: bridge_epoch staleness (fail-closed for unstamped).
// Defined out-of-line so bridge_epoch_zero_stats.h is shared with the JIT
// dual-freshness path without importing Evaluator into aura_jit_bridge.cpp.
std::uint64_t Evaluator::bridge_epoch_zero_observed_total_v_read() noexcept {
    return aura::compiler::bridge_epoch_zero::observed_v_read();
}
std::uint64_t Evaluator::bridge_epoch_zero_treated_stale_total_v_read() noexcept {
    return aura::compiler::bridge_epoch_zero::treated_stale_v_read();
}

bool Evaluator::is_bridge_stale(std::uint64_t bridge_epoch, std::uint64_t current_epoch) noexcept {
    if (current_epoch == 0)
        return false; // tracking inactive — zero extra work
    if (bridge_epoch == 0) {
        // Issue #1365 / #2930: production fail-closed for unstamped.
        aura::compiler::bridge_epoch_zero::note_observed();
        // Soft fixtures: AURA_BRIDGE_EPOCH_LEGACY_TRUST=1 restores trust.
        // Issue #3267: read once at first is_bridge_stale call (C++11
        // function-local static; init is thread-safe, not a race) and
        // not refreshed. Late setenv after first call is ignored —
        // tests that need trust must set the env var at process start.
        static const bool legacy_trust = []() noexcept {
            if (const char* e =
                    ::aura::config::raw(::aura::config::Key::AURA_BRIDGE_EPOCH_LEGACY_TRUST))
                return e[0] != '0' && e[0] != '\0';
            return false;
        }();
        if (legacy_trust)
            return false;
        aura::compiler::bridge_epoch_zero::note_treated_stale();
        return true;
    }
    return bridge_epoch != current_epoch;
}
using types::make_hash;
using types::make_int;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;

// Issue #2116: dual-path desync policy helpers.
void Evaluator::set_envframe_dual_path_desync_mode(int mode) noexcept {
    g_envframe_dual_path_desync_mode.store(mode == 1 ? 1 : 0, std::memory_order_relaxed);
}

int Evaluator::get_envframe_dual_path_desync_mode() noexcept {
    return g_envframe_dual_path_desync_mode.load(std::memory_order_relaxed);
}

bool Evaluator::envframe_dual_path_desync_is_hard() noexcept {
    return get_envframe_dual_path_desync_mode() == 0;
}

void Evaluator::reset_envframe_dual_path_desync_mode_for_test() noexcept {
    g_envframe_dual_path_desync_mode.store(0, std::memory_order_relaxed);
}

void Evaluator::inject_envframe_dual_path_desync_for_test(EnvId id) noexcept {
    if (id == NULL_ENV_ID)
        return;
    std::unique_lock<std::shared_mutex> wlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    if (id >= env_frames_.size())
        return;
    // Length desync: push only on string path (bindings_ longer than
    // bindings_symid_) so ensure_dual_path_consistent() fails.
    env_frames_[id].bindings_.emplace_back("__desync_inject__", make_int(0));
    // Issue #4464: a snapshot of the pre-inject frame would hide this
    // desync on the #4350 fast path. Drop it under the shard lock
    // (cap_snap_mtx_ is a leaf, same order as alloc_env_frame).
    auto& cs = cap_snap_shard(id);
    std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
    cs.cap_snap_cache_.erase(id);
    // The #5521 memo keys on this epoch. A cache drop that leaves the
    // epoch unchanged would keep serving the pre-inject snapshot.
    cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
}

std::uint64_t Evaluator::capture_dual_diverge_checks_for_test() noexcept {
    return g_capture_dual_diverge_checks.load(std::memory_order_relaxed);
}

// Issue #2116 / #4464: length + content desync of bindings_ vs
// bindings_symid_. Same three checks as ensure_dual_path_consistent,
// without its counter bumps. materialize_call_env's legacy path still
// bumps dual_path_desync_hard_fail_total / soft_continue when this
// returns true and the snapshot is refused.
static bool capture_frame_dual_diverges(const EnvFrame& fr) noexcept {
    g_capture_dual_diverge_checks.fetch_add(1, std::memory_order_relaxed);
    if (fr.bindings_.size() != fr.bindings_symid_.size())
        return true;
    if (fr.bindings_linear_ownership_state_.size() != fr.bindings_symid_.size())
        return true;
    if (!fr.pool_ || fr.bindings_.size() != fr.bindings_symid_.size())
        return false;
    const std::size_t n = fr.bindings_symid_.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (fr.bindings_[i].second != fr.bindings_symid_[i].second)
            return true;
        const std::string_view expected = fr.pool_->resolve(fr.bindings_symid_[i].first);
        if (!expected.empty() && fr.bindings_[i].first != expected)
            return true;
    }
    return false;
}

// Depth guard: protects Env::lookup against cyclic parent chains
// (thread_local since lookup can be called from multiple fibers).
//
// Issue #1858: MAX_ENV_DEPTH is the max number of Env frames
// touched in one walk — NOT half of that. Each call increments
// once on entry and decrements once via RAII on exit; the
// recursive `parent_->lookup(n)` is a fresh entry (depth + 1
// for that frame), so a parent chain of length N peaks at N,
// not 2N. (The issue body claimed double-counting; that was
// incorrect — confirmed by tests/test_env_lookup_depth_1858.cpp.)
static constexpr std::size_t MAX_ENV_DEPTH = 1024;
// Shared by Env::lookup / lookup_binding / lookup_by_symid and
// EnvView::lookup* so a cyclic parent graph cannot stack-overflow
// any of them (#1858/#1860/#1869). One increment per hop (Env or
// EnvView local frame); see #1858 (not 2N).
// Issue #2650 / #2649: fiber-local env-lookup depth (same class as
// eval_flat C-stack depth). Pure thread_local summed concurrent stackful
// fibers on one worker and falsely exhausted MAX_ENV_DEPTH under fanout.
// Slot via aura_env_lookup_depth_slot() — Fiber when current, else host TLS.
struct EnvLookupDepthGuard {
    bool armed = false;
    explicit EnvLookupDepthGuard(bool ok) noexcept
        : armed(ok) {}
    ~EnvLookupDepthGuard() {
        if (armed)
            --aura::serve::aura_env_lookup_depth_slot();
    }
    EnvLookupDepthGuard(const EnvLookupDepthGuard&) = delete;
    EnvLookupDepthGuard& operator=(const EnvLookupDepthGuard&) = delete;
    EnvLookupDepthGuard(EnvLookupDepthGuard&&) = delete;
    EnvLookupDepthGuard& operator=(EnvLookupDepthGuard&&) = delete;
};
// Returns nullopt if depth budget exhausted (caller returns nullopt).
[[nodiscard]] static bool env_lookup_enter() noexcept {
    auto& depth = aura::serve::aura_env_lookup_depth_slot();
    if (++depth > MAX_ENV_DEPTH) {
        --depth;
        return false;
    }
    return true;
}
// ── Issue #4717 step 2: shared top-env binding publication ──────────
//
// Every Env below carries the historical single-writer contract EXCEPT the
// one shared Env: `owner_->top_env()`. That Env is read by any number of
// fiber bodies (free variables, prim/global cache probes, capture copies,
// typecheck walks) while the main thread evaluates a top-level `define`,
// which appends to the SAME binding arrays and O(1) index maps (TSan:
// Env::lookup / lookup_binding / local_symid_last / alloc_env_frame_from_env
// vs bind_symid_with_linear_state / set_pool / bind_define_value_in_env).
//
// The fix publishes the shared top env's binding SET behind one
// reader/writer lock owned by the Evaluator: readers (lookup + every span
// consumer) take it shared, writers (bind / unbind / rekey / replace) take
// it exclusive. Private envs — call frames, capture copies, module envs —
// are NOT the top env, so helpers return an EMPTY guard and pay nothing:
// the hot per-call bind path is untouched.
namespace {
    inline std::shared_mutex* shared_top_bindings_mu(const Env& e) noexcept {
        auto* o = e.owner();
        if (o == nullptr)
            return nullptr;
        if (static_cast<const Env*>(&o->top_env()) != &e)
            return nullptr;
        return &o->top_env_bindings_mutex();
    }
} // namespace


namespace {
    // Issue #6050: per-thread direct-mapped cache for shared top-env lookup.
    // Entries are copied EvalValues (and a negative marker for names that
    // resolved to primitives), validated by the top-env binding generation.
    // The hot path therefore avoids the shared_mutex and the name index.
    struct TopEnvLookupCacheEntry {
        const void* owner = nullptr;
        const Env* env = nullptr;
        std::uint64_t instance_id = 0;
        std::uint64_t gen = 0;
        std::string name;
        types::EvalValue value{};
        bool has_value = false;
        bool valid = false;
    };
    constexpr std::size_t kTopEnvLookupCacheSize = 64;

    [[nodiscard]] constexpr std::uint64_t top_env_name_hash(std::string_view s) noexcept {
        std::uint64_t h = 1469598103934665603ULL;
        for (const unsigned char c : s) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        return h;
    }

    [[nodiscard]] TopEnvLookupCacheEntry& top_env_cache_slot(std::string_view name) noexcept {
        static thread_local std::array<TopEnvLookupCacheEntry, kTopEnvLookupCacheSize> cache{};
        return cache[top_env_name_hash(name) & (kTopEnvLookupCacheSize - 1)];
    }
} // namespace

namespace {
    // Issue #4717: how deep THIS thread holds the shared top-env binding lock.
    // Re-entrancy comes from Env methods that call each other (set_linear_
    // ownership_state_by_name -> set_linear_ownership_state) and from mutation
    // brackets that call bind/unbind internally. Clang-format: keep the
    // counter next to its only users.
    thread_local int t_env_bind_depth = 0;
} // namespace

Env::BindingsGuard::BindingsGuard(BindingsGuard&& o) noexcept
    : held_(o.held_)
    , exclusive_(o.exclusive_)
    , mu_(o.mu_)
    , slk_(std::move(o.slk_))
    , ulk_(std::move(o.ulk_)) {
    o.held_ = false;
}

Env::BindingsGuard& Env::BindingsGuard::operator=(BindingsGuard&& o) noexcept {
    if (this != &o) {
        if (held_)
            --t_env_bind_depth;
        held_ = o.held_;
        exclusive_ = o.exclusive_;
        mu_ = o.mu_;
        slk_ = std::move(o.slk_);
        ulk_ = std::move(o.ulk_);
        o.held_ = false;
    }
    return *this;
}

// Member locks release AFTER the (inline) destructor body; the depth
// decrement only tracks this thread's re-entrancy bookkeeping.
void Env::BindingsGuard::note_released() noexcept {
    --t_env_bind_depth;
}

void Env::BindingsGuard::unlock() noexcept {
    if (!held_)
        return;
    held_ = false;
    --t_env_bind_depth;
    slk_ = std::shared_lock<std::shared_mutex>();
    ulk_ = std::unique_lock<std::shared_mutex>();
}

Env::BindingsGuard Env::BindingsGuard::acquire(const Env& e, bool exclusive) {
    BindingsGuard g;
    if (t_env_bind_depth > 0)
        return g; // already held by this thread — re-entrant, no-op
    auto* mu = shared_top_bindings_mu(e);
    if (mu == nullptr)
        return g; // private env: nothing to publish
    g.mu_ = mu;
    g.exclusive_ = exclusive;
    if (exclusive)
        g.ulk_ = std::unique_lock<std::shared_mutex>(*mu);
    else
        g.slk_ = std::shared_lock<std::shared_mutex>(*mu);
    g.held_ = true;
    ++t_env_bind_depth;
    return g;
}

std::optional<EvalValue> Env::lookup(std::string_view n) const {
    // The pre (!n.empty()) is on the declaration in evaluator.ixx.
    if (!env_lookup_enter())
        return std::nullopt;
    EnvLookupDepthGuard dec(true);
    // Issue #4715 AC2: an open per-fiber overlay is a rebind layer over the
    // shared env. On the shared top env the overlay's writes replace exactly
    // these base globals, so it is consulted BEFORE the (old) committed
    // binding; on a call frame / capture env the frame's own locals win and
    // the same check runs after them (below). Fast path: one thread_local
    // load; the registry mutex is touched only while this thread runs a body
    // that opened an overlay.
    const bool overlay_open =
        primitives_detail::t_fiber_cow_overlay_depth != 0 && owner_ != nullptr;
    if (overlay_open && is_shared_top_env()) {
        types::EvalValue shadowed{};
        if (primitives_detail::fiber_cow_overlay_env_read(*owner_, n, shadowed))
            return shadowed;
    }
    bool skip_local = false;
    std::uint64_t top_gen = 0;
    if (is_shared_top_env()) {
        top_gen = owner_->top_bind_generation();
        auto& ce = top_env_cache_slot(n);
        if (ce.valid && ce.owner == owner_ && ce.env == this &&
            ce.instance_id == owner_->instance_id() && ce.gen == top_gen && ce.name == n) {
            if (ce.has_value)
                return ce.value;
            skip_local = true;
        }
    }
    auto bind_guard = skip_local ? BindingsGuard{} : lock_bindings_shared(); // #4717 shared top env
    if (!skip_local)
        ensure_name_mirror();
    // Issue #4350: authoritative O(1) local probes (newest binding wins —
    // the same answer as a reverse scan, since every append re-points the
    // index at the new slot and erasures rebuild it).
    // Issue #4599 follow-up: small frames keep no index maps (the per-call
    // bind used to allocate two map nodes per parameter). A reverse scan is
    // cheaper below the threshold and preserves newest-wins shadowing.
    // Issue #5654: find_* consults a shared capture index when this env
    // owns the capture vectors. A local miss is the suffix only.
    auto local_binding = [n](const Env& e) -> const EvalValue* {
        if (auto slot = e.find_name_slot(n))
            return &e.bindings_[*slot].second;
        return nullptr;
    };
    auto local_symid_binding = [](const Env& e, aura::ast::SymId s) -> const EvalValue* {
        if (auto slot = e.find_symid_slot(s))
            return &e.bindings_symid_[*slot].second;
        return nullptr;
    };

    // 1. Check local bindings — Issue #894: O(1) via binding_index_
    // Issue #4350: the index is authoritative — every writer of bindings_
    // (bind*, replace_string_bindings, unbind_local, the module export
    // filter) keeps it in sync, so a miss means "not bound here". The old
    // per-miss reverse scan made every primitive reference (never bound in
    // top_) string-compare against all K top-level defines.
    if (!skip_local) {
        if (const auto* hit = local_binding(*this)) {
            if (is_shared_top_env() && is_cell(*hit)) {
                auto& ce = top_env_cache_slot(n);
                ce.owner = owner_;
                ce.env = this;
                ce.instance_id = owner_->instance_id();
                ce.gen = top_gen;
                ce.name.assign(n);
                ce.value = *hit;
                ce.has_value = true;
                ce.valid = true;
            }
            return *hit;
        }
    }
    // 1b. Issue #1482 restore: bindings_symid_ is PRIMARY. materialize_call_env
    // copies only the SymId array (string bindings_ stay empty). Free vars /
    // letrec recursive names captured via bind_symid therefore live only here.
    // When pool_ is set (apply_closure sets it from the closure pool), resolve
    // the name via intern and hit the SymId path before walking parents.
    // Wave2: intern once; reuse for parent_ chain + SoA parent_id_ walk.
    std::optional<aura::ast::SymId> interned_sym;
    auto ensure_interned = [&]() -> aura::ast::SymId {
        if (!interned_sym && pool_)
            interned_sym = pool_.load(std::memory_order_acquire)->intern(n);
        return interned_sym.value_or(aura::ast::INVALID_SYM);
    };
    if (!skip_local && pool_ && !bindings_symid_.empty()) {
        const auto s = ensure_interned();
        // Issue #4343 / #4350: authoritative O(1) index (see local_symid_binding).
        if (const auto* hit = local_symid_binding(*this, s)) {
            if (is_shared_top_env() && is_cell(*hit)) {
                auto& ce = top_env_cache_slot(n);
                ce.owner = owner_;
                ce.env = this;
                ce.instance_id = owner_->instance_id();
                ce.gen = top_gen;
                ce.name.assign(n);
                ce.value = *hit;
                ce.has_value = true;
                ce.valid = true;
            }
            return *hit;
        }
    }
    // Issue #6101: 本地绑定未命中时逆序查询只读导出表视图（Copy-on-Shadow：本地优先）
    if (!skip_local && !export_views_.empty()) {
        if (auto v = lookup_export_views(n)) {
            if (is_shared_top_env() && is_cell(*v)) {
                auto& ce = top_env_cache_slot(n);
                ce.owner = owner_;
                ce.env = this;
                ce.instance_id = owner_->instance_id();
                ce.gen = top_gen;
                ce.name.assign(n);
                ce.value = *v;
                ce.has_value = true;
                ce.valid = true;
            }
            return *v;
        }
    }
    if (is_shared_top_env() && !skip_local && parent_ == nullptr && !cap_snap_) {
        auto& ce = top_env_cache_slot(n);
        ce.owner = owner_;
        ce.env = this;
        ce.instance_id = owner_->instance_id();
        ce.gen = top_gen;
        ce.name.assign(n);
        ce.has_value = false;
        ce.valid = true;
    }
    // Issue #4715 AC2 (second half): this env's own bindings missed, so a name
    // the overlay holds is answered from the overlay BEFORE the capture /
    // lexical / SoA chain (which would otherwise return the pre-overlay cell).
    // Lock order: bindings (held here) -> registry, the same order
    // fiber:overlay-commit takes them in.
    if (overlay_open && !is_shared_top_env()) {
        types::EvalValue shadowed{};
        if (primitives_detail::fiber_cow_overlay_env_read(*owner_, n, shadowed))
            return shadowed;
    }
    // Issue #4350: delegated capture bindings (shared snapshot with
    // prebuilt O(1) indexes) — the frozen capture content the per-call
    // Env copy held before #4350. The chain walks nested snapshot levels
    // (a closure created inside a delegated call frame chains to that
    // frame's snapshot).
    if (cap_snap_) {
        // NAME index only: string keys are pool-independent (authoritative).
        // The snapshot's symid keys are pool-local — a raw-id match against
        // a query interned in a different pool is exactly the #4351/#4352
        // collision face, so symid matching stays confined to same-pool
        // env arrays (the local checks above).
        for (const CapSnapshot* snap = cap_snap_.get(); snap; snap = snap->parent.get()) {
            if (auto it = snap->name_index_.find(n); it != snap->name_index_.end())
                return snap->bindings_[it->second].second;
            if (auto v =
                    lookup_indexed_export_views(snap->export_views_, snap->export_view_index_, n))
                return v;
        }
    }
    // Issue #4595: a live-safe EMPTY capture (#4350/#4474 — lambda created
    // directly in top_) resolves free vars against the LIVE top_ BEFORE its
    // SoA walk: top_.parent_id() aliases a letrec #232 registration frame —
    // a frozen copy of top_'s bindings — whose stale cells otherwise shadow
    // every later top-level let/define rebind of the same name (the #4595
    // repro resolved a let-shadowed x to the global cell frozen at
    // named-let time). Empty means BOTH arrays empty — a symid-only
    // capture (#1482: bindings_ stays empty, bindings_symid_ carries the
    // content) is NOT live-safe-empty and keeps capture-first order
    // (CI #4373: an eval-returned recursive closure lost its internal
    // define when top_ shadowed it through this consult).
    // Fiber-gated: under concurrent fibers a live-top_ consult can switch
    // the resolved cell mid-flight (a loop's reads jump to another
    // fiber's rebind — the chaos release blocker hung with fibers_done=0);
    // host-thread lookups are single-fiber and stable-by-construction.
    // Issue #4595 (#4618): MATERIALIZED capture envs only — a stack child
    // env (call frame, let body, inline lambda) keeps the raw lexical
    // parent_ and must resolve there first. Consulting live top_ ahead of
    // that chain answered the global cell a top-level let's own child env
    // shadows (#4618: (let ((x 42)) ((lambda () x))) read 0).
    // Issue #5059: "empty" means BOTH arrays empty, exactly as the #4595
    // contract above states — a symid-only env (#1482: bindings_ stays empty
    // by design, bindings_symid_ carries the content) is NOT live-safe-empty
    // and must keep capture-first order, or the live top_ consult answers a
    // real local/parameter with the same-named global.
    const bool host_empty_capture4595 =
        aura::serve::g_current_fiber == nullptr && bindings_.empty() && bindings_symid_.empty();
    if (owner_ && parent_ == nullptr && host_empty_capture4595 && export_views_.empty() &&
        (!cap_snap_ ||
         ((cap_snap_->bindings_.empty() && cap_snap_->bindings_symid_.empty()) &&
          cap_snap_->export_views_.empty()) ||
         cap_snap_->live_safe_top)) {
        // Issue #4717: this consult reads the SHARED top env arrays from a
        // (private) capture env, so the lookup-entry guard covers this env,
        // not top_ - take top_ publication lock too (re-entrant no-op when
        // this env already is top_).
        auto top_bind_guard = owner_->top_env().lock_bindings_shared();
        if (const auto* b = local_binding(std::as_const(*owner_).top_env())) {
            if (is_cell(*b)) {
                auto ci = as_cell_id(*b);
                if (ci < owner_->cells().size())
                    return owner_->cells()[ci];
            }
            return *b;
        }
        if (auto v = owner_->top_env().lookup_export_views(n)) {
            if (is_cell(*v)) {
                auto ci = as_cell_id(*v);
                if (ci < owner_->cells().size())
                    return owner_->cells()[ci];
            }
            return *v;
        }
    }
    // Issue #4717: the array reads above are done; do NOT straddle the    // EnvFrame shard walk
    // below with the bindings lock (lock-order).
    bind_guard.unlock();
    // 2. parent_ pointer chain — Wave2: iterative (no recursive C++ stack
    //    per hop). Same hop budget as SoA walk / env_lookup_enter.
    // Issue #2735 / #2739: do NOT return nullopt when parent_ walk misses —
    // fall through to SoA parent_id_ / live top_env. Let-body child Envs
    // (parent_ = call env) after set-code may have empty free-var captures
    // while exports still live on top_; early return hid them (unbound
    // string-contains? inside llm:sanitize-prompt after set-code).
    if (parent_) {
        std::size_t hops = 0;
        for (const Env* p = parent_; p && hops < MAX_ENV_DEPTH; p = p->parent_, ++hops) {
            // Issue #4717: a hop may be the shared top env (lexical chain
            // reaching top_). Empty guard on every private hop.
            auto hop_guard = p->lock_bindings_shared();
            // Issue #4350: authoritative indexes on every hop (no per-miss scan).
            if (const auto* hit = local_binding(*p))
                return *hit;
            if (p->pool_ && !p->bindings_symid_.empty()) {
                auto s = p->pool_.load(std::memory_order_acquire)->intern(n);
                if (const auto* hit = local_symid_binding(*p, s))
                    return *hit;
            }
            // Issue #4781: a hop that is a delegated-capture call env
            // (#4350) keeps its closure's free variables in cap_snap_, not
            // in its arrays. A stack child of that env (the try/catch
            // handler env, an inline-lambda frame, ...) must see them at
            // the hop's own lexical position - right after the hop's
            // locals, the same order the hop's own lookup uses. Without
            // this a (catch (e) p) inside a closure body read p as
            // unbound (or as a same-named primitive / global).
            if (!p->export_views_.empty()) {
                if (auto v = p->lookup_export_views(n))
                    return v;
            }
            if (p->cap_snap_) {
                for (const CapSnapshot* snap = p->cap_snap_.get(); snap;
                     snap = snap->parent.get()) {
                    if (auto it = snap->name_index_.find(n); it != snap->name_index_.end())
                        return snap->bindings_[it->second].second;
                    if (auto v = lookup_indexed_export_views(snap->export_views_,
                                                             snap->export_view_index_, n))
                        return v;
                }
            }
        }
        // Fall through to SoA / top_env (do not return nullopt here).
    }
    // 2b. Issue #232 fallback: SoA walk via parent_id_ when parent_
    // is null but parent_id_ is set. This happens for env frames
    // materialized by materialize_call_env from a closure captured
    // in a stack env (e.g., named-let → letrec → lambda capture).
    // Without this walk, the closure body can't see bindings
    // from the surrounding scope.
    // Also reached when parent_ walk missed (#2735) — live top_ exports.    //
    // Issue #145 P0 follow-up: hold env_frames_mtx_ as a
    // shared lock for the entire walk. env_frame returns a
    // reference into env_frames_; holding the lock prevents
    // the main thread's alloc_env_frame from reallocating the
    // deque's map array underneath us (which would free the
    // map pointer we're reading).
    //
    // Issue #1859: walk parent_id_ **iteratively** under one
    // shared_lock. Pre-#1859 used recursive `Env tmp; tmp.lookup(n)`
    // which (1) nested shared_lock on the same env_frames mutex
    // (UB / deadlock — shared_mutex is not recursive) and
    // (2) grew the C++ stack one frame per hop. Hop count is
    // bounded by MAX_ENV_DEPTH (same cycle budget as parent_
    // pointer walk; #1858: one hop per frame, not 2×).
    // Issue #5838: the shared top env is the live authority; its parent_id_
    // points at the module-load frame 0 snapshot, which is stale relative to
    // it. Walking that 4002-binding frame on every primitive miss is the
    // O(K)-per-visit cliff for K top-level defines.
    if (parent_id_ != NULL_ENV_ID && owner_ && !is_shared_top_env()) {
        // Issue #4558: per-hop shard lock instead of all 16 shards per
        // lookup (32 atomic RMWs on every primitive reference — the
        // dominant cost in the interpreter-baseline gdb profile).
        // Structural writers (alloc / truncate / clear) take ALL shards
        // unique, so holding the visited frame's shard shared excludes
        // them while that frame is read; per-frame writers take exactly
        // that frame's shard. Same per-hop pattern as the set! parent
        // walk in evaluator_eval_flat.cpp. The size check below runs
        // under the hop's lock, so a truncate between hops is caught.
        EnvId cur = parent_id_;
        std::size_t hops = 0;
        // Wave2: intern once for the whole SoA walk (not once per hop).
        const aura::ast::SymId hop_sym = pool_ ? ensure_interned() : aura::ast::INVALID_SYM;
        while (cur != NULL_ENV_ID && hops < MAX_ENV_DEPTH) {
            ++hops;
            // Issue #4529: the chain ids here are stale-prone —
            // restore_panic_checkpoint shrinks env_frames_ while Envs with
            // dangling parent_id_ chains stay parked on fiber stacks or
            // across set-code restores, and the unchecked env_frame()
            // accessor then asserts (deque operator[] past size, SIGABRT
            // in test_type_txn_misc_batch). Issue #4558: the hop's shard
            // lock (held above) excludes a CONCURRENT shrink while this
            // frame is read — this guard catches stale chains (including
            // a truncate that landed between hops).
            std::shared_lock<std::shared_mutex> hop_rlock(
                owner_->env_frame_shard_mu(Evaluator::env_frame_shard_index(cur)));
            if (static_cast<std::size_t>(cur) >= owner_->env_frames_size())
                break;
            const EnvFrame& pfr = owner_->env_frame(cur);
            // Walk the frame's bindings (string-keyed). REVERSE match:
            // a TCO call frame accumulates copied ancestor bindings (via
            // materialize of a cap frame that snapshotted outer scopes)
            // followed by fresh local binds, so one frame can hold the
            // same name twice — e.g. #4353: copied global `gv` cell first,
            // let-shadowing `gv` cell last. Forward scan returns the STALE
            // copy; last-match matches Env::lookup's local reverse-scan
            // and the symid scan below (rbegin) — shadowing semantics.
            if (pfr.bindings_.size() <= EnvFrameLookupIndex::kThreshold) {
                for (auto it = pfr.bindings_.rbegin(); it != pfr.bindings_.rend(); ++it) {
                    if (it->first == n) {
                        if (is_cell(it->second)) {
                            auto ci = as_cell_id(it->second);
                            if (ci < owner_->cells().size())
                                return owner_->cells()[ci];
                        }
                        return it->second;
                    }
                }
            } else if (auto v = pfr.lookup_local_name_only(n)) {
                if (is_cell(*v)) {
                    auto ci = as_cell_id(*v);
                    if (ci < owner_->cells().size())
                        return owner_->cells()[ci];
                }
                return *v;
            }
            // Issue #1482: EnvFrame primary storage is bindings_symid_
            // (string bindings_ often empty post-capture).
            // Issue #4351/#4352: SymIds are pool-local — only match keys
            // interned in the SAME pool as this query (frame.pool_ recorded
            // at capture). Raw-id matches across pools are collisions.
            if (pool_ && hop_sym != aura::ast::INVALID_SYM && !pfr.bindings_symid_.empty() &&
                pfr.pool_ == pool_) {
                if (auto v = pfr.lookup_local_by_symid(hop_sym)) {
                    if (is_cell(*v)) {
                        auto ci = as_cell_id(*v);
                        if (ci < owner_->cells().size())
                            return owner_->cells()[ci];
                    }
                    return *v;
                }
            }
            // Issue #4734: capture this frame's link and whether it is the
            // root BEFORE the top_ consult, then drop the per-frame shard
            // lock. Taking the bindings lock while a shard lock is held is the
            // shard -> bindings order; env-frame writers take bindings ->
            // shard (materialize / alloc), and an `eval` body holds the
            // top-env EXCLUSIVE bracket across its program, so the two orders
            // deadlocked (parallel fiber bodies, 0% CPU).
            if (!pfr.export_views_.empty()) {
                if (auto v = pfr.lookup_export_views(n)) {
                    if (is_cell(*v)) {
                        auto ci = as_cell_id(*v);
                        if (ci < owner_->cells().size())
                            return owner_->cells()[ci];
                    }
                    return *v;
                }
            }
            const EnvId next_frame = pfr.parent_id;
            const bool at_root_frame = (cur == 0 && owner_ != nullptr);
            hop_rlock.unlock();
            // Issue #2566: when the SoA walk reaches the root frame (0), also
            // consult live top_ bindings. Frame 0 is a snapshot taken at
            // module-load start; nested (require) injects into live top_
            // after that snapshot. Without this, free-vars introduced by
            // require are invisible to materialize_call_env SoA walks that
            // start from a module capture frame (parent chain ends at 0).
            if (at_root_frame) {
                // Issue #4350: O(1) via top_'s authoritative name index
                // (newest binding wins — same answer as the reverse scan).
                // Issue #4717: this consult reads the SHARED top env arrays from a
                // (private) capture env, so the lookup-entry guard covers this env,
                // not top_ - take top_ publication lock too (re-entrant no-op when
                // this env already is top_).
                auto top_bind_guard = owner_->top_env().lock_bindings_shared();
                if (const auto* b = local_binding(std::as_const(*owner_).top_env())) {
                    if (is_cell(*b)) {
                        auto ci = as_cell_id(*b);
                        if (ci < owner_->cells().size())
                            return owner_->cells()[ci];
                    }
                    return *b;
                }
                if (auto v = owner_->top_env().lookup_export_views(n)) {
                    if (is_cell(*v)) {
                        auto ci = as_cell_id(*v);
                        if (ci < owner_->cells().size())
                            return owner_->cells()[ci];
                    }
                    return *v;
                }
            }
            cur = next_frame;
        }
        // Final fallback: starting parent_id_ was 0 (capture was top-level).
        // Issue #2566: also covered above when walk reaches cur==0; keep this
        // for the parent_id_==0 start path (no hops into non-zero frames).
        if (parent_id_ == 0 && owner_) {
            // Check live top_ env's bindings (Issue #4350: O(1) index).
            // Issue #4717: this consult reads the SHARED top env arrays from a
            // (private) capture env, so the lookup-entry guard covers this env,
            // not top_ - take top_ publication lock too (re-entrant no-op when
            // this env already is top_).
            auto top_bind_guard = owner_->top_env().lock_bindings_shared();
            if (const auto* b = local_binding(std::as_const(*owner_).top_env())) {
                if (is_cell(*b)) {
                    auto ci = as_cell_id(*b);
                    if (ci < owner_->cells().size())
                        return owner_->cells()[ci];
                }
                return *b;
            }
            if (auto v = owner_->top_env().lookup_export_views(n)) {
                if (is_cell(*v)) {
                    auto ci = as_cell_id(*v);
                    if (ci < owner_->cells().size())
                        return owner_->cells()[ci];
                }
                return *v;
            }
        }
    }
    // 3. Fallback: check primitives (allows passing names like `+` as values)
    if (primitives_) {
        auto slot = primitives_->slot_for_name(n);
        if (slot != std::numeric_limits<std::size_t>::max()) {
            return make_primitive(slot);
        }
    }
    // 4. Fallback: check ADT constructors (Issue #108 part 4 Phase 1).
    //    Bypasses Begin scoping. Registered via (adt:register-constructors ...)
    //    from parse_datatype. Returns a primitive ref that, when applied,
    //    builds (cons "CtorName" arg1 arg2 ...).
    {
        // Step 2.3: use per-evaluator adt_runtime_ (FFI pattern).
        // adt_runtime_ lives on the Evaluator, not on Env; access
        // via the owner_ back-pointer (Issue #145 Phase 2.2 set
        // the owner_ on every Env registered with the Evaluator).
        if (owner_) {
            if (auto slot = owner_->adt_runtime().find_ctor(std::string(n)))
                return make_primitive(*slot);
        }
    }
    return std::nullopt;
}

// ── lookup_binding: returns raw binding (cell sentinel as-is) ─
// Issue #1860: pre-#1860 walked parent_ with no depth guard —
// a cyclic parent_ chain stack-overflowed the C++ call stack.
// Share aura_env_lookup_depth_slot / MAX_ENV_DEPTH with Env::lookup (#1858/#2650).
std::optional<EvalValue> Env::lookup_own_binding(std::string_view n) const {
    ensure_name_mirror();
    if (!env_lookup_enter())
        return std::nullopt;
    EnvLookupDepthGuard dec(true);
    auto bind_guard = lock_bindings_shared();
    if (auto slot = find_name_slot(n))
        return bindings_[*slot].second;
    return std::nullopt;
}

std::optional<EvalValue> Env::lookup_binding(std::string_view n) const {
    ensure_name_mirror();
    // #1860 depth guard. #5639: index is authoritative once built (#4350).
    if (!env_lookup_enter())
        return std::nullopt;
    EnvLookupDepthGuard dec(true);
    auto bind_guard = lock_bindings_shared(); // #4717 shared top env
    if (auto slot = find_name_slot(n))
        return bindings_[*slot].second;
    if (auto v = lookup_export_views(n))
        return v;
    return parent_ ? parent_->lookup_binding(n) : std::nullopt;
}

// Issue #145: SymId fast path. Pushes to bindings_symid_
// (canonical) and mirrors to bindings_ (string form) if
// pool_ is set. The mirror is needed because the lambda body
// uses the string-based lookup to find the param (the parser
// interns names but the body's `lookup(name)` does the
// string-keyed loop). Without the mirror, lambda params would
// be invisible to body code.
//
// Issue #1482 Commit 1 made bindings_symid_ PRIMARY and dropped
// the eager mirror, intending #1550/#1551 to migrate Variable
// lookup to SymId. That migration is incomplete: Variable still
// uses Env::lookup(name). Restoring the mirror (when pool_ is set)
// unblocks let/letrec-bound lambdas (tree-walker path) — CI
// gradual/suite/integ/bash regressions ("unbound variable: x").
void Env::set_pool(const aura::ast::StringPool* p) {
    const auto gen = p ? p->intern_epoch() : 0;
    // Issue #4717 step 2: eval_flat_body calls set_pool on the env it was
    // handed, and for the shared top env that write raced every body's
    // pool()/lookup read (TSan: set_pool rekey vectors vs try_eval_flat_hot
    // / local_symid_last). The pool identification is published atomically
    // so the repeated no-op call (the common case, one per body entry) costs
    // two acquire loads and never takes the binding lock.
    if (p == pool_.load(std::memory_order_acquire) &&
        pool_epoch_.load(std::memory_order_acquire) == gen)
        return;
    // Only a real rekey touches the arrays/indexes: serialize with readers
    // of the shared top env (empty guard for private envs).
    auto bind_guard = lock_bindings_exclusive();
    ensure_name_mirror();
    if (p == pool_.load(std::memory_order_acquire) &&
        pool_epoch_.load(std::memory_order_acquire) == gen)
        return; // another body completed the same rekey
    const auto* prev_pool = pool_.load(std::memory_order_acquire);
    pool_epoch_.store(gen, std::memory_order_release);
    // Issue #2868: SymIds are pool-local. set-code allocates a fresh
    // StringPool per install; without re-key, lookup_by_symid /
    // lookup_cell_index SymId paths treat `intern("prom_leaf_a")` in
    // the new pool as equal to a prior define's SymId from the old
    // pool → cell reuse, missing string bind, module-frame unbound.
    if (p) {
        if (!bindings_.empty()) {
            // String mirror is source of truth for named top_/module binds.
            std::vector<std::pair<aura::ast::SymId, types::EvalValue>> rekeyed;
            rekeyed.reserve(bindings_.size());
            const auto* mut = p;
            RekeyMemo4682* memo = nullptr;
            if (gen != 0) {
                for (auto& m : rekey_memo_4682_)
                    if (m.epoch == gen)
                        memo = &m;
                if (!memo) {
                    memo = &rekey_memo_4682_[rekey_memo_next_4682_];
                    rekey_memo_next_4682_ ^= 1;
                    memo->epoch = gen;
                    memo->syms.clear();
                }
            }
            for (std::size_t i = 0; i < bindings_.size(); ++i) {
                const auto& b = bindings_[i];
                aura::ast::SymId s;
                if (memo && i < memo->syms.size() && p->resolve(memo->syms[i]) == b.first) {
                    s = memo->syms[i];
                } else {
                    s = mut->intern(b.first);
                }
                rekeyed.emplace_back(s, b.second);
            }
            if (memo) {
                memo->syms.resize(rekeyed.size());
                for (std::size_t i = 0; i < rekeyed.size(); ++i)
                    memo->syms[i] = rekeyed[i].first;
            }
            // Same SymIds in the same order (memo hit across an epoch bump)
            // leave the SymId -> index map exactly as it would be rebuilt.
            bool syms_unchanged = bindings_symid_.size() == rekeyed.size();
            for (std::size_t i = 0; syms_unchanged && i < rekeyed.size(); ++i)
                syms_unchanged = bindings_symid_[i].first == rekeyed[i].first;
            // Issue #5654: a shared capture index already answers the
            // prefix. Rebuilding it here is the per-call hash the legacy
            // copy used to pay inside materialize. Drop it only when the
            // SymIds themselves move to another pool.
            const bool keep_shared = syms_unchanged && static_cast<bool>(capture_index_);
            const bool same_keys = syms_unchanged && !symid_index_.empty();
            bindings_symid_ = std::move(rekeyed);
            if (!same_keys && !keep_shared) {
                // Issue #4343: SymIds remapped — rebuild the O(1) index.
                capture_index_.reset();
                symid_index_.clear();
                symid_index_.reserve(bindings_symid_.size()); // #4682 B: no rehash churn
                for (std::size_t i = 0; i < bindings_symid_.size(); ++i)
                    symid_index_[bindings_symid_[i].first] = i;
                if (binding_index_.empty() && bindings_.size() > 8) {
                    for (std::size_t i = 0; i < bindings_.size(); ++i)
                        binding_index_[bindings_[i].first] = i;
                }
            }
            bindings_linear_ownership_state_.assign(bindings_symid_.size(), linear_rt::Untracked);
        } else if (prev_pool != nullptr && !bindings_symid_.empty()) {
            // SymId-only capture frame: resolve names via the previous pool.
            std::vector<std::pair<aura::ast::SymId, types::EvalValue>> rekeyed;
            std::vector<std::uint8_t> rekeyed_lin;
            rekeyed.reserve(bindings_symid_.size());
            rekeyed_lin.reserve(bindings_symid_.size());
            const auto* mut = p;
            for (std::size_t i = 0; i < bindings_symid_.size(); ++i) {
                const auto name = prev_pool->resolve(bindings_symid_[i].first);
                if (name.empty())
                    continue;
                rekeyed.emplace_back(mut->intern(name), bindings_symid_[i].second);
                if (i < bindings_linear_ownership_state_.size())
                    rekeyed_lin.push_back(bindings_linear_ownership_state_[i]);
                else
                    rekeyed_lin.push_back(linear_rt::Untracked);
            }
            bool syms_unchanged = bindings_symid_.size() == rekeyed.size();
            for (std::size_t i = 0; syms_unchanged && i < rekeyed.size(); ++i)
                syms_unchanged = bindings_symid_[i].first == rekeyed[i].first;
            const bool keep_shared = syms_unchanged && static_cast<bool>(capture_index_);
            bindings_symid_ = std::move(rekeyed);
            bindings_linear_ownership_state_ = std::move(rekeyed_lin);
            if (!keep_shared) {
                // Issue #4343: SymIds remapped — rebuild the O(1) index.
                capture_index_.reset();
                symid_index_.clear();
                for (std::size_t i = 0; i < bindings_symid_.size(); ++i)
                    symid_index_[bindings_symid_[i].first] = i;
            }
        }
    }
    pool_.store(p, std::memory_order_release);
}

void Env::copy_capture_vectors(std::span<const std::pair<aura::ast::SymId, types::EvalValue>> syms,
                               std::span<const std::pair<std::string, types::EvalValue>> names,
                               std::shared_ptr<const CapSnapshot> indexes) {
    auto bind_guard = lock_bindings_exclusive();
    bindings_symid_.assign(syms.begin(), syms.end());
    bindings_.assign(names.begin(), names.end());
    symid_index_.clear();
    binding_index_.clear();
    capture_index_ = std::move(indexes);
}

void Env::note_symid_index_after_append(aura::ast::SymId s) {
    const auto n = bindings_symid_.size();
    if (capture_index_) {
        // Hash only bindings appended after the shared capture prefix.
        if (n > 8) {
            if (symid_index_.empty()) {
                const auto cap_n = capture_index_->bindings_symid_.size();
                const auto begin = cap_n < n ? cap_n : n;
                for (std::size_t i = begin; i < n; ++i)
                    symid_index_[bindings_symid_[i].first] = i;
            } else {
                symid_index_[s] = n - 1;
            }
        }
        return;
    }
    if (!symid_index_.empty() || n > 8) {
        if (symid_index_.empty()) {
            for (std::size_t i = 0; i < n; ++i)
                symid_index_[bindings_symid_[i].first] = i;
        } else {
            symid_index_[s] = n - 1;
        }
    }
}

void Env::note_name_index_after_append(std::string_view name) const {
    const auto n = bindings_.size();
    if (n == 0)
        return;
    if (capture_index_) {
        if (n > 8) {
            if (binding_index_.empty()) {
                const auto cap_n = capture_index_->bindings_.size();
                const auto begin = cap_n < n ? cap_n : n;
                for (std::size_t i = begin; i < n; ++i)
                    binding_index_[bindings_[i].first] = i;
            } else {
                binding_index_[std::string(name)] = n - 1;
            }
        }
        return;
    }
    if (!binding_index_.empty() || n > 8) {
        if (binding_index_.empty()) {
            for (std::size_t i = 0; i < n; ++i)
                binding_index_[bindings_[i].first] = i;
        } else {
            binding_index_[std::string(name)] = n - 1;
        }
    }
}

std::optional<std::size_t> Env::find_symid_slot(aura::ast::SymId s) const {
    const auto n = bindings_symid_.size();
    const bool shared = capture_index_ != nullptr && n > 8;
    if (!symid_index_.empty()) {
        if (auto it = symid_index_.find(s); it != symid_index_.end()) {
            const auto idx = it->second;
            if (idx < n && bindings_symid_[idx].first == s)
                return idx;
            // Stale slot still scans (#5639 lookup_by_symid).
            for (std::size_t i = n; i > 0; --i) {
                if (bindings_symid_[i - 1].first == s)
                    return i - 1;
            }
            return std::nullopt;
        }
        if (!shared)
            return std::nullopt;
    } else if (!shared) {
        for (std::size_t i = n; i > 0; --i) {
            if (bindings_symid_[i - 1].first == s)
                return i - 1;
        }
        return std::nullopt;
    }
    auto it = capture_index_->symid_index_.find(s);
    if (it == capture_index_->symid_index_.end())
        return std::nullopt;
    const auto idx = it->second;
    if (idx < n && bindings_symid_[idx].first == s)
        return idx;
    return std::nullopt;
}

void Env::materialize_name_mirror_slow() const {
    if (!name_mirror_deferred_)
        return;
    name_mirror_deferred_ = false;
    const auto* resolved_pool = pool_.load(std::memory_order_acquire);
    if (resolved_pool == nullptr || bindings_symid_.empty())
        return;
    auto* self = mutable_ptr_for_eval();
    if (bindings_.size() > bindings_symid_.size()) {
        bindings_.clear();
        binding_index_.clear();
    }
    bindings_.reserve(bindings_symid_.size());
    for (std::size_t idx = bindings_.size(); idx < bindings_symid_.size(); ++idx) {
        const auto name = resolved_pool->resolve(bindings_symid_[idx].first);
        if (!name.empty()) {
            bindings_.emplace_back(std::piecewise_construct, std::forward_as_tuple(name),
                                   std::forward_as_tuple(bindings_symid_[idx].second));
            self->note_name_index_after_append(bindings_.back().first);
        }
    }
}

void Env::reset_for_delegated_call(Evaluator* owner_eval, const Primitives* prims_table,
                                   std::shared_ptr<const CapSnapshot> snap_ptr,
                                   const aura::ast::StringPool* pool_ptr, EnvId parent_frame_id,
                                   std::uint64_t version_stamp) noexcept {
    parent_ = nullptr;
    primitives_ = prims_table;
    pool_.store(pool_ptr, std::memory_order_release);
    pool_epoch_.store(pool_ptr ? pool_ptr->intern_epoch() : 0, std::memory_order_release);
    cap_snap_ = std::move(snap_ptr);
    capture_index_.reset();
    if (!export_views_.empty()) {
        export_views_.clear();
        mounted_export_view_keys_.clear();
        invalidate_export_view_index();
    }
    bindings_.clear();
    if (!binding_index_.empty())
        binding_index_.clear();
    bindings_symid_.clear();
    if (!symid_index_.empty())
        symid_index_.clear();
    bindings_linear_ownership_state_.clear();
    owner_ = owner_eval;
    workspace_root_ = false;
    shared_top_ = false;
    name_mirror_deferred_ = false;
    parent_id_ = parent_frame_id;
    env_version_ = version_stamp;
    arena_frame_id_ = aura::req_arena::active_frame_id();
}

void Env::bind_params_symid_deferred(std::span<const aura::ast::SymId> param_syms,
                                     std::span<const types::EvalValue> arg_vals) {
    const std::size_t count = std::min(param_syms.size(), arg_vals.size());
    bindings_symid_.clear();
    bindings_linear_ownership_state_.clear();
    bindings_.clear();
    if (!binding_index_.empty())
        binding_index_.clear();
    if (!symid_index_.empty())
        symid_index_.clear();
    if (count > 0) {
        bindings_symid_.reserve(count);
        for (std::size_t idx = 0; idx < count; ++idx)
            bindings_symid_.emplace_back(param_syms[idx], arg_vals[idx]);
        bindings_linear_ownership_state_.assign(count, linear_rt::Untracked);
        if (count > 8) {
            for (std::size_t idx = 0; idx < count; ++idx)
                symid_index_[param_syms[idx]] = idx;
        }
        name_mirror_deferred_ = true;
    } else {
        name_mirror_deferred_ = false;
    }
}

void Env::release_call_frame_refs() noexcept {
    bindings_symid_.clear();
    bindings_linear_ownership_state_.clear();
    if (!bindings_.empty())
        bindings_.clear();
    if (!binding_index_.empty())
        binding_index_.clear();
    if (!symid_index_.empty())
        symid_index_.clear();
    cap_snap_.reset();
    capture_index_.reset();
    if (!export_views_.empty()) {
        export_views_.clear();
        mounted_export_view_keys_.clear();
        invalidate_export_view_index();
    }
    name_mirror_deferred_ = false;
}

std::optional<std::size_t> Env::find_name_slot(std::string_view n) const {
    ensure_name_mirror();
    const auto len = bindings_.size();
    const bool shared = capture_index_ != nullptr && len > 8;
    if (!binding_index_.empty()) {
        if (auto it = binding_index_.find(n); it != binding_index_.end()) {
            const auto idx = it->second;
            if (idx < len && bindings_[idx].first == n)
                return idx;
            for (std::size_t i = len; i > 0; --i) {
                if (bindings_[i - 1].first == n)
                    return i - 1;
            }
            return std::nullopt;
        }
        if (!shared)
            return std::nullopt;
    } else if (!shared) {
        for (std::size_t i = len; i > 0; --i) {
            if (bindings_[i - 1].first == n)
                return i - 1;
        }
        return std::nullopt;
    }
    auto it = capture_index_->name_index_.find(n);
    if (it == capture_index_->name_index_.end())
        return std::nullopt;
    const auto idx = it->second;
    if (idx < len && bindings_[idx].first == n)
        return idx;
    return std::nullopt;
}

void Env::reserve_bindings(std::size_t n) {
    auto bind_guard = lock_bindings_exclusive();
    bindings_symid_.reserve(n);
    bindings_.reserve(n);
    bindings_linear_ownership_state_.reserve(n);
}

void Env::bind_symid(aura::ast::SymId s, types::EvalValue v) {
    bind_symid_with_linear_state(s, std::move(v), linear_rt::Untracked);
}

void Env::bind_symid_fast(aura::ast::SymId s, types::EvalValue v) {
    auto bind_guard = lock_bindings_exclusive();
    bindings_symid_.emplace_back(s, std::move(v));
    note_symid_index_after_append(s);
    bindings_linear_ownership_state_.push_back(linear_rt::Untracked);
    name_mirror_deferred_ = true;
    if (owner_ != nullptr && this == &owner_->top_env())
        owner_->note_top_binding_changed();
    if (owner_ != nullptr && owner_->env_is_workspace_root(this) && !bindings_symid_.empty())
        owner_->note_workspace_binding(bindings_symid_.back().second);
}

// Issue #1862 (writer side of lookup_by_symid race): multi-step write
// to bindings_symid_ / linear state / optional string mirror. No lock
// — same Env single-writer contract as bind_with_linear_state (#1861).
// Concurrent lookup_by_symid during this write is unsupported.
void Env::bind_symid_with_linear_state(aura::ast::SymId s, types::EvalValue v, std::uint8_t state) {
    // Issue #4717: a top-level `define` appends here on the mutating thread
    // while bodies read the same arrays/indexes. Exclusive guard on the
    // shared top env; empty (no cost) on every call frame.
    auto bind_guard = lock_bindings_exclusive();
    bindings_symid_.emplace_back(s, std::move(v));
    // Issue #4343: O(1) SymId lookup index (last-wins for shadowing).
    // Issue #4599 follow-up: small frames (< 9 bindings) scan instead —
    // no map node per call parameter.
    // Issue #5654: a shared capture index covers the prefix, so the
    // local map records only this append.
    note_symid_index_after_append(s);
    linear_rt::note_state_written(state); // #4683
    bindings_linear_ownership_state_.push_back(state);
    // Mirror into string-keyed bindings_ so Env::lookup(name) finds
    // lambda params bound via apply_closure / Path B. Only when pool_
    // can resolve SymId → name (canonical or captured pool).
    // Issue #2739: always APPEND for shadowing (same name, new cell).
    // Update-in-place left outer let ((i …)) values on the parent after
    // the body exited AND made while free-captures of i see the wrong cell
    // (pred i=8 while local display i=0 → infinite/zero sum).
    if (!name_mirror_deferred_ && pool_) {
        const auto name = pool_.load(std::memory_order_acquire)->resolve(s);
        if (!name.empty()) {
            // Issue #5532: construct the mirror string in the slot. The
            // old temporary was a second string for every parameter.
            const auto& val = bindings_symid_.back().second;
            bindings_.emplace_back(std::piecewise_construct, std::forward_as_tuple(name),
                                   std::forward_as_tuple(val));
            note_name_index_after_append(bindings_.back().first);
        }
    }
    // Issue #4599: only a bind on the live top env invalidates the
    // per-node prim/cell cache. Param binds on a call frame must not.
    if (owner_ != nullptr && this == &owner_->top_env())
        owner_->note_top_binding_changed();
    // Issue #5190: a binding in the top env or a loaded module publishes
    // every hash reachable from the value. Local frames do not.
    if (owner_ != nullptr && owner_->env_is_workspace_root(this) && !bindings_symid_.empty())
        owner_->note_workspace_binding(bindings_symid_.back().second);
}

// Issue #1861: multi-step write (bindings_ emplace + binding_index_
// insert + optional pool intern). Not atomic / not locked — safe only
// under the Env single-writer contract documented on class Env
// (evaluator.ixx). Concurrent bind vs lookup on the same Env is
// unsupported; do not add env_mtx_ on this hot path.
void Env::bind_with_linear_state(std::string_view n, types::EvalValue v, std::uint8_t state,
                                 bool seal) {
    auto bind_guard = lock_bindings_exclusive(); // #4717 shared top env
    ensure_name_mirror();
    bindings_.emplace_back(std::string(n), std::move(v));
    note_name_index_after_append(bindings_.back().first);
    // Keep SymId SoA + linear state in lockstep when pool is set.
    if (pool_) {
        // pool_ is const*; intern mutates the pool. StringPool::intern
        // is not thread-safe (#1861) — callers must serialize shared
        // pool mutation externally (single-fiber eval / workspace lock).
        auto s = pool_.load(std::memory_order_acquire)->intern(n);
        bindings_symid_.emplace_back(s, bindings_.back().second);
        // Issue #4343: O(1) SymId lookup index (small frames scan).
        note_symid_index_after_append(s);
        linear_rt::note_state_written(state); // #4683
        bindings_linear_ownership_state_.push_back(state);
    }
    // Issue #4599: same top_-only generation bump as bind_symid.
    if (owner_ != nullptr && this == &owner_->top_env())
        owner_->note_top_binding_changed();
    // Issue #5190: see bind_symid_with_linear_state.
    // Issue #5374: `seal` = false skips this per-bind walk; the batch
    // caller seals the whole set in one walk (seal_workspace_values).
    if (seal && owner_ != nullptr && owner_->env_is_workspace_root(this) && !bindings_.empty())
        owner_->note_workspace_binding(bindings_.back().second);
}

// Issue #2872: drop the most recent local string binding for `n`.
// Rebuilds binding_index_ after erase. Does not touch bindings_symid_
// (call unbind_local_symid separately so dual-write bind can roll back both).
bool Env::unbind_local(std::string_view n) {
    auto bind_guard = lock_bindings_exclusive(); // #4717 shared top env
    ensure_name_mirror();
    bool removed = false;
    for (std::size_t i = bindings_.size(); i > 0; --i) {
        if (bindings_[i - 1].first == n) {
            if (owner_ != nullptr)
                owner_->gc_satb_write(bindings_[i - 1].second);
            bindings_.erase(bindings_.begin() + static_cast<std::ptrdiff_t>(i - 1));
            removed = true;
            break;
        }
    }
    if (removed) {
        // Issue #5654: an erase shifts capture slots. The shared index
        // is no longer aligned; the rebuilt local maps are authoritative.
        if (capture_index_) {
            capture_index_.reset();
            symid_index_.clear();
            if (bindings_symid_.size() > 8) {
                for (std::size_t k = 0; k < bindings_symid_.size(); ++k)
                    symid_index_[bindings_symid_[k].first] = k;
            }
        }
        binding_index_.clear();
        if (bindings_.size() > 8) {
            for (std::size_t j = 0; j < bindings_.size(); ++j)
                binding_index_[bindings_[j].first] = j;
        }
        // Issue #4599: dropping a top-level name un-shadows a prim.
        if (owner_ != nullptr && this == &owner_->top_env())
            owner_->note_top_binding_changed();
    }
    return removed;
}

bool Env::unbind_local_symid(aura::ast::SymId s) {
    auto bind_guard = lock_bindings_exclusive(); // #4717 shared top env
    bool removed = false;
    for (std::size_t i = bindings_symid_.size(); i > 0; --i) {
        if (bindings_symid_[i - 1].first == s) {
            if (owner_ != nullptr)
                owner_->gc_satb_write(bindings_symid_[i - 1].second);
            bindings_symid_.erase(bindings_symid_.begin() + static_cast<std::ptrdiff_t>(i - 1));
            if (i - 1 < bindings_linear_ownership_state_.size())
                bindings_linear_ownership_state_.erase(bindings_linear_ownership_state_.begin() +
                                                       static_cast<std::ptrdiff_t>(i - 1));
            // Issue #4343: indices shifted — rebuild the O(1) index.
            // Issue #5654: the shared capture index aliases the old slots.
            capture_index_.reset();
            symid_index_.clear();
            if (bindings_symid_.size() > 8) {
                for (std::size_t k = 0; k < bindings_symid_.size(); ++k)
                    symid_index_[bindings_symid_[k].first] = k;
            }
            binding_index_.clear();
            if (bindings_.size() > 8) {
                for (std::size_t j = 0; j < bindings_.size(); ++j)
                    binding_index_[bindings_[j].first] = j;
            }
            removed = true;
            break;
        }
    }
    if (removed && owner_ != nullptr && this == &owner_->top_env())
        owner_->note_top_binding_changed();
    return removed;
}

std::optional<types::EvalValue> Env::local_symid_last(aura::ast::SymId s) const {
    auto bind_guard = lock_bindings_shared(); // #4717 shared top env
    if (s == aura::ast::INVALID_SYM || bindings_symid_.empty())
        return std::nullopt;
    // Issue #4599 / #5654: small frames scan. Larger frames use the
    // local suffix index, then the shared capture index.
    if (auto slot = find_symid_slot(s))
        return bindings_symid_[*slot].second;
    return std::nullopt;
}

bool Env::overwrite_param_slots(std::span<const aura::ast::SymId> syms,
                                std::span<const types::EvalValue> vals) {
    auto bind_guard = lock_bindings_exclusive(); // #4717 shared top env
    const auto n = syms.size();
    if (n != vals.size() || bindings_symid_.size() != n)
        return false;
    if (!bindings_.empty() && bindings_.size() != n)
        return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (bindings_symid_[i].first != syms[i])
            return false;
        if (i < bindings_linear_ownership_state_.size() &&
            bindings_linear_ownership_state_[i] != linear_rt::Untracked)
            return false;
    }
    const bool mirror = bindings_.size() == n;
    for (std::size_t i = 0; i < n; ++i) {
        // Issue #5784: TCO and the integer named-let fast path overwrite a
        // slot with no deletion barrier. Record the old value while a cycle
        // is marking. gc_satb_write no-ops once remark disarms SATB; the
        // sweep rescan reads whatever the slot holds after this store.
        if (owner_ != nullptr) {
            owner_->gc_satb_write(bindings_symid_[i].second);
            if (mirror && bindings_[i].second.val != bindings_symid_[i].second.val)
                owner_->gc_satb_write(bindings_[i].second);
        }
        bindings_symid_[i].second = vals[i];
        if (mirror)
            bindings_[i].second = vals[i];
    }
    return true;
}

aura::core::VoidResult Env::set_linear_ownership_state(aura::ast::SymId s, std::uint8_t state) {
    auto bind_guard = lock_bindings_exclusive(); // #4717 shared top env
    for (std::size_t i = bindings_symid_.size(); i > 0; --i) {
        const std::size_t idx = i - 1;
        if (bindings_symid_[idx].first == s) {
            if (idx >= bindings_linear_ownership_state_.size())
                bindings_linear_ownership_state_.resize(bindings_symid_.size(),
                                                        linear_rt::Untracked);
            linear_rt::note_state_written(state); // #4683
            bindings_linear_ownership_state_[idx] = state;
            return {};
        }
    }
    return std::unexpected(
        aura::core::AuraError{aura::core::AuraErrorKind::UnboundVariable,
                              std::string("Env: symbol not found in bindings_symid_: SymId=") +
                                  std::to_string(static_cast<std::uint64_t>(s))});
}

aura::core::VoidResult Env::set_linear_ownership_state_by_name(std::string_view n,
                                                               std::uint8_t state) {
    if (pool_) {
        auto s = pool_.load(std::memory_order_acquire)->intern(n);
        auto r = set_linear_ownership_state(s, state);
        if (!r)
            return r;
        return {};
    }
    return std::unexpected(aura::core::AuraError{
        aura::core::AuraErrorKind::UnboundVariable,
        std::string("Env: pool_ is null, cannot resolve name: ") + std::string(n)});
}

// Issue #145: SymId-based lookup. Iterates bindings_symid_
// (which the bind_symid path writes to) with integer compare.
// Most-recent-binding-wins semantics, matching the string-based
// lookup's rbegin/rend iteration order.
//
// Issue #1860: parent_ recursion uses the same depth budget as
// lookup / lookup_binding (cycle + deep-chain guard).
//
// Issue #1862: no shared_lock / env_symid_mtx_. bindings_symid_
// rbegin/rend is a raw vector walk; concurrent bind_symid*
// emplace_back can realloc and UAF the iterator. That race is
// unsupported under the Env single-writer contract (#1861) —
// do not add a per-Env mutex on this hot path. Sequential
// bind_symid then lookup_by_symid is the supported model.
// Issue #5374: local-only binding probe (no parent walk). The
// require-inject path asks "is this name already bound HERE?" once per
// injected name. The old site copied the whole binding vector per name
// (O(n) copy) and then reverse-scanned the copy (O(n) scan) — O(n²) for
// a module export set (1.5 s for 4 000 names). This probes the O(1)
// name index; small envs (no index) keep the reverse scan.
bool Env::has_mounted_export_view(const ExportTable* tbl, std::string_view prefix) const noexcept {
    if (tbl == nullptr)
        return false;
    auto bind_guard = lock_bindings_shared();
    return mounted_export_view_keys_.contains(ExportViewKeyRef{tbl, prefix});
}


namespace {

    struct ExportIndexSpinGuard {
        std::atomic<std::uint8_t>& flag;
        explicit ExportIndexSpinGuard(std::atomic<std::uint8_t>& f) noexcept
            : flag(f) {
            while (flag.exchange(1, std::memory_order_acquire) != 0) {
                std::this_thread::yield();
            }
        }
        ~ExportIndexSpinGuard() noexcept { flag.store(0, std::memory_order_release); }
        ExportIndexSpinGuard(const ExportIndexSpinGuard&) = delete;
        ExportIndexSpinGuard& operator=(const ExportIndexSpinGuard&) = delete;
    };

} // namespace

std::shared_ptr<const ExportViewIndex>
ExportViewIndex::build(std::span<const ExportTableView> views) {
    auto out = std::make_shared<ExportViewIndex>();
    if (views.empty())
        return out;

    // 1. 按原语义（低优先级 -> 高优先级）扁平展开所有未卸载视图，并仅保留每个 (table, prefix)
    // 的最后一次出现。
    //    后出现的相同 (table, prefix) 会 100% 覆盖先出现的同对键值，且 detached 共享同一
    //    ExportTable*， 因此去重保留最后一次与原倒序扫描 100% 语义等价。
    struct FlatView {
        const ExportTableView* view = nullptr;
        const std::shared_ptr<const ExportTable>* owner = nullptr;
    };
    std::vector<FlatView> expanded;
    expanded.reserve(views.size() * 2);
    for (const auto& v : views) {
        if (!v.table || v.table->detached.load(std::memory_order_acquire))
            continue;
        for (const auto& tv : v.table->transitive_views) {
            if (!tv.table || tv.table->detached.load(std::memory_order_acquire))
                continue;
            expanded.push_back(FlatView{&tv, &v.table});
        }
        expanded.push_back(FlatView{&v, &v.table});
    }
    if (expanded.empty())
        return out;

    // 逆序去重，再反转回正向（低优先级 -> 高优先级）
    std::vector<FlatView> dedup;
    dedup.reserve(expanded.size());
    struct ViewKey {
        const ExportTable* tbl;
        std::string_view prefix;
        bool operator==(const ViewKey&) const noexcept = default;
    };
    struct ViewKeyHash {
        std::size_t operator()(const ViewKey& k) const noexcept {
            const auto h1 = std::hash<const void*>{}(k.tbl);
            const auto h2 = static_cast<std::size_t>(ExportViewIndex::hash_name(k.prefix));
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };
    std::unordered_set<ViewKey, ViewKeyHash> seen_views;
    seen_views.reserve(expanded.size() * 2 + 1);
    for (std::size_t i = expanded.size(); i > 0; --i) {
        const FlatView& fv = expanded[i - 1];
        if (seen_views.insert(ViewKey{fv.view->table.get(), fv.view->prefix}).second)
            dedup.push_back(fv);
    }
    std::reverse(dedup.begin(), dedup.end());

    // 2. 统计上界容量与前缀键总字节数（一次性预分配
    // prefixed_key_arena，确保插入期间零重分配、key_ptr 绝不失效）
    std::size_t upper_keys = 0;
    std::size_t prefixed_bytes = 0;
    std::unordered_set<const ExportTable*> seen_tables;
    seen_tables.reserve(dedup.size() * 2 + 1);
    out->kept_tables_.reserve(dedup.size());
    for (const FlatView& fv : dedup) {
        const ExportTableView* vp = fv.view;
        const ExportTable& tbl = *vp->table;
        if (fv.owner && *fv.owner && seen_tables.insert(fv.owner->get()).second)
            out->kept_tables_.push_back(*fv.owner);
        if (seen_tables.insert(&tbl).second)
            out->kept_tables_.push_back(vp->table);
        upper_keys += tbl.entries.size();
        if (!vp->prefix.empty()) {
            for (const auto& entry : tbl.entries) {
                if (!entry.name.empty()) {
                    ++upper_keys;
                    prefixed_bytes += vp->prefix.size() + entry.name.size();
                }
            }
        }
    }
    if (upper_keys == 0)
        return out;

    // 2 的幂容量，保证负载因子 <= 0.5（至少 16 槽位）
    std::size_t cap = 16;
    const std::size_t min_cap = upper_keys * 2;
    while (cap < min_cap)
        cap <<= 1;
    out->slots_.resize(cap);
    out->mask_ = cap - 1;
    std::shared_ptr<std::string> arena;
    if (prefixed_bytes > 0) {
        arena = std::make_shared<std::string>();
        arena->reserve(prefixed_bytes);
    }

    auto put = [&](std::string_view key, const ExportEntry* entry, const ExportTable* tbl,
                   const ExportTable* owner) {
        const std::uint64_t name_hash = ExportViewIndex::hash_name(key);
        std::size_t idx = static_cast<std::size_t>(name_hash) & out->mask_;
        for (;;) {
            Slot& slot = out->slots_[idx];
            if (slot.key_ptr == nullptr) {
                slot.hash = name_hash;
                slot.key_ptr = key.data();
                slot.key_len = static_cast<std::uint32_t>(key.size());
                slot.entry = entry;
                slot.table = tbl;
                slot.owner = owner;
                ++out->used_slots_;
                return;
            }
            if (slot.hash == name_hash && slot.key_len == key.size() &&
                std::string_view(slot.key_ptr, slot.key_len) == key) {
                // 后写入覆盖先写入（保持后 require 优先 / 同视图前缀优先语义）
                slot.entry = entry;
                slot.table = tbl;
                slot.owner = owner;
                return;
            }
            idx = (idx + 1) & out->mask_;
        }
    };

    // 3. 正向写入：同视图内先无前缀、再带前缀（等价于 export_view_lookup_own 先查前缀再查无前缀）
    for (const FlatView& fv : dedup) {
        const ExportTableView* vp = fv.view;
        const ExportTable* tbl = vp->table.get();
        const ExportTable* owner = fv.owner ? fv.owner->get() : tbl;
        for (const auto& entry : tbl->entries) {
            put(entry.name, &entry, tbl, owner);
        }
        if (!vp->prefix.empty() && arena) {
            const std::string_view pref = vp->prefix;
            for (const auto& entry : tbl->entries) {
                if (entry.name.empty())
                    continue;
                const std::size_t offset = arena->size();
                arena->append(pref);
                arena->append(entry.name);
                const std::string_view key_view(arena->data() + offset,
                                                pref.size() + entry.name.size());
                put(key_view, &entry, tbl, owner);
            }
        }
    }
    if (arena)
        out->prefixed_key_arenas_.push_back(std::move(arena));
    return out;
}

std::shared_ptr<const ExportViewIndex> ExportViewIndex::try_append(const ExportViewIndex& base,
                                                                   const ExportTableView& view) {
    if (base.slots_.empty() || !view.table || view.table->detached.load(std::memory_order_acquire))
        return nullptr;

    struct FlatView {
        const ExportTableView* view = nullptr;
        const std::shared_ptr<const ExportTable>* owner = nullptr;
    };
    std::vector<FlatView> expanded;
    expanded.reserve(view.table->transitive_views.size() + 1);
    for (const auto& tv : view.table->transitive_views) {
        if (!tv.table || tv.table->detached.load(std::memory_order_acquire))
            continue;
        expanded.push_back(FlatView{&tv, &view.table});
    }
    expanded.push_back(FlatView{&view, &view.table});

    std::size_t added_upper_keys = 0;
    std::size_t added_prefixed_bytes = 0;
    for (const FlatView& fv : expanded) {
        const ExportTable& tbl = *fv.view->table;
        added_upper_keys += tbl.entries.size();
        if (!fv.view->prefix.empty()) {
            for (const auto& entry : tbl.entries) {
                if (!entry.name.empty()) {
                    ++added_upper_keys;
                    added_prefixed_bytes += fv.view->prefix.size() + entry.name.size();
                }
            }
        }
    }
    // 负载因子超过 0.5 时返回空，由调用方退化至全量扩容重建
    if (base.used_slots_ + added_upper_keys > base.slots_.size() / 2)
        return nullptr;

    auto out = std::make_shared<ExportViewIndex>(base);
    out->kept_tables_.push_back(view.table);
    for (const auto& tv : view.table->transitive_views) {
        if (tv.table && !tv.table->detached.load(std::memory_order_acquire))
            out->kept_tables_.push_back(tv.table);
    }

    std::shared_ptr<std::string> arena;
    if (added_prefixed_bytes > 0) {
        arena = std::make_shared<std::string>();
        arena->reserve(added_prefixed_bytes);
    }

    auto put = [&](std::string_view key, const ExportEntry* entry, const ExportTable* tbl,
                   const ExportTable* owner) {
        const std::uint64_t name_hash = ExportViewIndex::hash_name(key);
        std::size_t idx = static_cast<std::size_t>(name_hash) & out->mask_;
        for (;;) {
            Slot& slot = out->slots_[idx];
            if (slot.key_ptr == nullptr) {
                slot.hash = name_hash;
                slot.key_ptr = key.data();
                slot.key_len = static_cast<std::uint32_t>(key.size());
                slot.entry = entry;
                slot.table = tbl;
                slot.owner = owner;
                ++out->used_slots_;
                return;
            }
            if (slot.hash == name_hash && slot.key_len == key.size() &&
                std::string_view(slot.key_ptr, slot.key_len) == key) {
                slot.entry = entry;
                slot.table = tbl;
                slot.owner = owner;
                return;
            }
            idx = (idx + 1) & out->mask_;
        }
    };

    for (const FlatView& fv : expanded) {
        const ExportTableView* vp = fv.view;
        const ExportTable* tbl = vp->table.get();
        const ExportTable* owner = fv.owner ? fv.owner->get() : tbl;
        for (const auto& entry : tbl->entries) {
            put(entry.name, &entry, tbl, owner);
        }
        if (!vp->prefix.empty() && arena) {
            const std::string_view pref = vp->prefix;
            for (const auto& entry : tbl->entries) {
                if (entry.name.empty())
                    continue;
                const std::size_t offset = arena->size();
                arena->append(pref);
                arena->append(entry.name);
                const std::string_view key_view(arena->data() + offset,
                                                pref.size() + entry.name.size());
                put(key_view, &entry, tbl, owner);
            }
        }
    }
    if (arena)
        out->prefixed_key_arenas_.push_back(std::move(arena));
    return out;
}

namespace {

    struct ExportIndexReaderGuard {
        std::array<std::atomic<std::uint32_t>, 2>& readers;
        std::atomic<std::uint8_t>& gen;
        std::uint8_t slot = 0;
        bool active = false;

        ExportIndexReaderGuard(std::array<std::atomic<std::uint32_t>, 2>& r,
                               std::atomic<std::uint8_t>& g) noexcept
            : readers(r)
            , gen(g) {
            acquire();
        }
        ~ExportIndexReaderGuard() noexcept { release(); }
        ExportIndexReaderGuard(const ExportIndexReaderGuard&) = delete;
        ExportIndexReaderGuard& operator=(const ExportIndexReaderGuard&) = delete;

        void acquire() noexcept {
            if (active)
                return;
            for (;;) {
                const std::uint8_t cur_gen = gen.load(std::memory_order_acquire) & 1U;
                readers[cur_gen].fetch_add(1, std::memory_order_seq_cst);
                if ((gen.load(std::memory_order_acquire) & 1U) == cur_gen) {
                    slot = cur_gen;
                    active = true;
                    return;
                }
                readers[cur_gen].fetch_sub(1, std::memory_order_release);
            }
        }

        [[nodiscard]] bool is_active() const noexcept { return active; }

        void release() noexcept post(!active) {
            if (!active)
                return;
            active = false;
            const std::uint32_t prev = readers[slot].fetch_sub(1, std::memory_order_release);
            contract_assert(prev > 0);
        }
    };

} // namespace

void Env::publish_export_view_index(
    std::shared_ptr<const ExportViewIndex> next_index) const noexcept {
    std::shared_ptr<const ExportViewIndex> old_owner;
    {
        ExportIndexSpinGuard lk(export_view_index_build_lock_);
        const ExportViewIndex* raw = next_index.get();
        old_owner = std::move(export_view_index_owner_);
        export_view_index_owner_ = std::move(next_index);
        export_view_index_ptr_.store(raw, std::memory_order_seq_cst);
        if (old_owner) {
            const std::uint8_t old_gen =
                export_view_index_gen_.fetch_xor(1U, std::memory_order_seq_cst) & 1U;
            while (export_view_index_readers_[old_gen].load(std::memory_order_acquire) != 0)
                std::this_thread::yield();
        }
    }
    old_owner.reset();
}

const ExportViewIndex* Env::ensure_export_view_index() const noexcept {
    if (const auto* idx = export_view_index_ptr_.load(std::memory_order_acquire))
        return idx;
    if (export_views_.empty())
        return nullptr;
    ExportIndexSpinGuard lk(export_view_index_build_lock_);
    const ExportViewIndex* raw = export_view_index_ptr_.load(std::memory_order_relaxed);
    if (raw != nullptr)
        return raw;
    try {
        auto built = ExportViewIndex::build(export_views_);
        raw = built.get();
        export_view_index_owner_ = std::move(built);
        export_view_index_ptr_.store(raw, std::memory_order_release);
        return raw;
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

const ExportViewIndex*
Env::rebuild_export_view_index(const ExportViewIndex* stale_index) const noexcept {
    if (export_views_.empty())
        return nullptr;
    std::shared_ptr<const ExportViewIndex> old_owner;
    const ExportViewIndex* raw = nullptr;
    {
        ExportIndexSpinGuard lk(export_view_index_build_lock_);
        const ExportViewIndex* cur = export_view_index_ptr_.load(std::memory_order_relaxed);
        if (cur != nullptr && cur != stale_index)
            return cur;
        try {
            auto built = ExportViewIndex::build(export_views_);
            raw = built.get();
            old_owner = std::move(export_view_index_owner_);
            export_view_index_owner_ = std::move(built);
            export_view_index_ptr_.store(raw, std::memory_order_seq_cst);
            if (old_owner) {
                const std::uint8_t old_gen =
                    export_view_index_gen_.fetch_xor(1U, std::memory_order_seq_cst) & 1U;
                while (export_view_index_readers_[old_gen].load(std::memory_order_acquire) != 0)
                    std::this_thread::yield();
            }
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
    }
    old_owner.reset();
    return raw;
}

std::shared_ptr<const ExportViewIndex> Env::snapshot_export_view_index() const {
    if (export_views_.empty())
        return nullptr;
    (void)ensure_export_view_index();
    ExportIndexSpinGuard lk(export_view_index_build_lock_);
    return export_view_index_owner_;
}

std::shared_ptr<const ExportViewIndex> Env::snapshot_export_view_index_if_built() const {
    if (export_view_index_ptr_.load(std::memory_order_acquire) == nullptr)
        return nullptr;
    ExportIndexSpinGuard lk(export_view_index_build_lock_);
    return export_view_index_owner_;
}

namespace {
    template <typename Fn>
    concept ExportEntryConsumer = std::invocable<Fn, const ExportEntry&>;
} // namespace

// Issue #6132: 所有导出条目消费均在读者保护或共享绑定锁作用域内完成，绝不向外部返回裸
// ExportEntry*。
std::optional<ExportEntry> Env::lookup_export_views_entry(std::string_view n) const noexcept {
    if (export_views_.empty())
        return std::nullopt;
    auto copy_entry = [](const ExportEntry& e) noexcept -> std::optional<ExportEntry> {
        try {
            return e;
        } catch (const std::bad_alloc&) {
            return std::nullopt;
        }
    };
    ExportIndexReaderGuard reader_guard(export_view_index_readers_, export_view_index_gen_);
    if (const auto* idx = ensure_export_view_index()) {
        const auto result = idx->lookup(n);
        if (result.status() == ExportViewIndex::LookupStatus::Hit) {
            contract_assert(reader_guard.is_active());
            return copy_entry(*result.entry());
        }
        if (result.status() == ExportViewIndex::LookupStatus::Miss)
            return std::nullopt;
        // Issue #6124: DetachedFallback 触发重建，跳过已卸载视图并释放 kept_tables_ 旧表强引用。
        reader_guard.release();
        if (rebuild_export_view_index(idx) != nullptr) {
            reader_guard.acquire();
            if (const auto* fresh_idx = export_view_index_ptr_.load(std::memory_order_acquire)) {
                const auto retry = fresh_idx->lookup(n);
                if (retry.status() == ExportViewIndex::LookupStatus::Hit) {
                    contract_assert(reader_guard.is_active());
                    return copy_entry(*retry.entry());
                }
                if (retry.status() == ExportViewIndex::LookupStatus::Miss)
                    return std::nullopt;
            }
        }
    }
    reader_guard.release();
    auto bind_guard = lock_bindings_shared();
    for (auto it = export_views_.rbegin(); it != export_views_.rend(); ++it) {
        if (const auto* e = export_view_lookup_entry(*it, n))
            return copy_entry(*e);
    }
    return std::nullopt;
}

std::optional<types::EvalValue> Env::lookup_export_views(std::string_view n) const noexcept {
    if (export_views_.empty())
        return std::nullopt;
    auto visit_value = [](const ExportEntry& e) noexcept -> types::EvalValue { return e.value; };
    static_assert(ExportEntryConsumer<decltype(visit_value)>);
    ExportIndexReaderGuard reader_guard(export_view_index_readers_, export_view_index_gen_);
    if (const auto* idx = ensure_export_view_index()) {
        const auto result = idx->lookup(n);
        if (result.status() == ExportViewIndex::LookupStatus::Hit) {
            contract_assert(reader_guard.is_active());
            return visit_value(*result.entry());
        }
        if (result.status() == ExportViewIndex::LookupStatus::Miss)
            return std::nullopt;
        reader_guard.release();
        if (rebuild_export_view_index(idx) != nullptr) {
            reader_guard.acquire();
            if (const auto* fresh_idx = export_view_index_ptr_.load(std::memory_order_acquire)) {
                const auto retry = fresh_idx->lookup(n);
                if (retry.status() == ExportViewIndex::LookupStatus::Hit) {
                    contract_assert(reader_guard.is_active());
                    return visit_value(*retry.entry());
                }
                if (retry.status() == ExportViewIndex::LookupStatus::Miss)
                    return std::nullopt;
            }
        }
    }
    reader_guard.release();
    auto bind_guard = lock_bindings_shared();
    for (auto it = export_views_.rbegin(); it != export_views_.rend(); ++it) {
        if (const auto* e = export_view_lookup_entry(*it, n))
            return visit_value(*e);
    }
    return std::nullopt;
}

std::size_t Env::mount_export_view(ExportTableView view) {
    if (!view.table)
        return 0;
    auto bind_guard = lock_bindings_exclusive();
    const bool already_mounted =
        mounted_export_view_keys_.contains(ExportViewKeyRef{view.table.get(), view.prefix});
    if (already_mounted) {
        // 若已挂载相同 (table, prefix)，移至末尾以保持「后 require 优先」并防止列表膨胀
        std::erase_if(export_views_, [&](const ExportTableView& cur) {
            return cur.table.get() == view.table.get() && cur.prefix == view.prefix;
        });
    } else {
        mounted_export_view_keys_.insert(ExportViewKey{view.table.get(), view.prefix});
    }
    // Copy-on-Shadow 反向覆盖：若本地已 define 过与新视图冲突的名字，用新视图值覆盖本地槽位
    std::size_t shadow_overrides = 0;
    if (!bindings_.empty()) {
        ensure_name_mirror();
        std::vector<std::pair<std::string, types::EvalValue>> overrides;
        if (!binding_index_.empty()) {
            for (const auto& [name, slot] : binding_index_) {
                if (const auto* e = export_view_lookup_entry(view, name)) {
                    if (slot < bindings_.size() && bindings_[slot].second != e->value)
                        overrides.emplace_back(name, e->value);
                }
            }
        } else {
            for (const auto& [name, val] : bindings_) {
                if (const auto* e = export_view_lookup_entry(view, name)) {
                    if (val != e->value)
                        overrides.emplace_back(name, e->value);
                }
            }
        }
        for (const auto& [name, val] : overrides) {
            bind(name, val, /*seal=*/false);
            ++shadow_overrides;
        }
    }
    export_views_.push_back(std::move(view));
    const ExportTableView& mounted = export_views_.back();
    if (!already_mounted && export_view_index_ptr_.load(std::memory_order_acquire) != nullptr) {
        std::shared_ptr<const ExportViewIndex> base;
        {
            ExportIndexSpinGuard lk(export_view_index_build_lock_);
            base = export_view_index_owner_;
        }
        std::shared_ptr<const ExportViewIndex> next_index;
        if (base) {
            try {
                next_index = ExportViewIndex::try_append(*base, mounted);
            } catch (const std::bad_alloc&) {
                next_index.reset();
            }
        }
        publish_export_view_index(std::move(next_index));
    } else {
        invalidate_export_view_index();
    }
    if (is_shared_top_env() && owner_ != nullptr)
        owner_->note_top_binding_changed();
    return shadow_overrides;
}

std::optional<types::EvalValue> Env::lookup_local_binding(std::string_view n) const {
    // The pre (!n.empty()) is on the declaration in evaluator.ixx.
    auto bind_guard = lock_bindings_shared(); // #4717 shared top env
    // Issue #4350 / #5654: the local index is authoritative for its
    // suffix. A shared capture index covers the prefix. Small envs scan.
    if (auto slot = find_name_slot(n))
        return bindings_[*slot].second;
    if (!export_views_.empty())
        return lookup_export_views(n);
    return std::nullopt;
}

std::optional<types::EvalValue> Env::lookup_by_symid(aura::ast::SymId s) const {
    if (!env_lookup_enter())
        return std::nullopt;
    EnvLookupDepthGuard dec(true);
    auto bind_guard = lock_bindings_shared(); // #4717 shared top env
    // Issue #4343: O(1) index hit before the linear walk. The map keeps
    // the newest index per SymId (bind appends are last-wins), matching
    // the reverse-scan semantics exactly.
    // Issue #5639: a populated index is authoritative, same as
    // Env::lookup's local_symid_binding. A miss used to walk every
    // binding (each new top-level define). A stale slot still scans.
    // Issue #5654: find_symid_slot also reads the shared capture index.
    if (auto slot = find_symid_slot(s))
        return bindings_symid_[*slot].second;
    // Issue #6101: SymId 未命中本地绑定时，解析名字并查只读导出表视图
    if (!export_views_.empty()) {
        const auto* p = pool_.load(std::memory_order_acquire);
        if (!p && owner_)
            p = owner_->canonical_pool();
        if (p) {
            const auto name = p->resolve(s);
            if (!name.empty()) {
                if (auto v = lookup_export_views(name))
                    return v;
            }
        }
    }
    // Issue #4350: delegated capture bindings — resolve the query SymId
    // to its name in THIS env's pool, then match the shared snapshot's
    // NAME index. String keys are pool-independent; a raw SymId compare
    // against the snapshot's pool-local keys is the #4351/#4352
    // collision face (symid-first lookups included).
    if (cap_snap_ && pool_) {
        const auto name = pool_.load(std::memory_order_acquire)->resolve(s);
        for (const CapSnapshot* snap = cap_snap_.get(); snap; snap = snap->parent.get()) {
            if (auto it = snap->name_index_.find(name); it != snap->name_index_.end())
                return snap->bindings_[it->second].second;
            if (auto v = lookup_indexed_export_views(snap->export_views_, snap->export_view_index_,
                                                     name))
                return v;
        }
    }
    // Issue #4717: local array reads done - release before the chain walk.
    bind_guard.unlock();
    // Issue #1128: try SoA owner chain first, then fall through to
    // legacy parent_ so mixed SoA/legacy graphs still resolve.
    // lookup_by_symid_chain is already iterative + hop-bounded.
    if (owner_ && parent_id_ != NULL_ENV_ID) {
        if (auto r = owner_->lookup_by_symid_chain(parent_id_, s, pool_))
            return r;
    }
    return parent_ ? parent_->lookup_by_symid(s) : std::nullopt;
}

// Issue #207 (Cycle 1): bindings_with_names() — materializes
// the named version of the bindings. Walks the SymId-keyed
// bindings_symid_ array and resolves each SymId to a name
// string via pool_.load(std::memory_order_acquire)->resolve(). Returns a new vector with
// (name, value) pairs in the same order as bindings_symid_.
//
// This is the "current behavior, as a derived view" per the
// issue body. The legacy bindings_ array still holds the
// string-keyed version, but new code should use this helper
// to read the named view (rather than reading bindings_
// directly). When the migration completes (Cycle 2+), the
// legacy bindings_ array is dropped and bindings_with_names()
// becomes the only path to get a named view.
//
// For envs without pool_ set, the name is rendered as
// "@<symid:N>" where N is the SymId value. This is a
// fallback for envs that haven't been migrated yet.
//
// Issue #1863: no shared_lock / env_symid_mtx_. Iteration of
// bindings_symid_ plus pool_.load(std::memory_order_acquire)->resolve(sym) is unlocked. Concurrent
// bind_symid* / bind_with_linear_state can realloc the vector
// (UAF) or race pool intern vs resolve (#1861). Unsupported under
// the Env single-writer contract — sequential bind then
// bindings_with_names is the supported model (same class as #1862).
std::vector<std::pair<std::string, types::EvalValue>> Env::bindings_with_names() const {
    auto bind_guard = lock_bindings_shared(); // #4717 shared top env
    std::vector<std::pair<std::string, types::EvalValue>> out;
    out.reserve(bindings_symid_.size());
    for (const auto& [sym, val] : bindings_symid_) {
        std::string name;
        if (pool_) {
            // pool_.load(std::memory_order_acquire)->resolve() returns the canonical name
            // (string_view) for this SymId. If the SymId
            // is not in the pool (defensive), the resolved
            // view is empty. Const read only — safe vs concurrent
            // intern only under external serialize (#1861/#1863).
            std::string_view resolved = pool_.load(std::memory_order_acquire)->resolve(sym);
            if (!resolved.empty())
                name.assign(resolved.data(), resolved.size());
        }
        if (name.empty()) {
            // Fallback: render the SymId as a string for
            // display purposes.
            name = "@symid:" + std::to_string(sym);
        }
        out.emplace_back(std::move(name), val);
    }
    return out;
}

// Issue #145 follow-up / Phase 2.5.0: lookup_by_intern — the
// SymId-first migration scaffold for the eventual bindings_
// drop. Takes a name string, interns via the given pool
// (legacy closure-captured / env-captured pool for backward
// compat; canonical_pool() for new code), then routes through
// lookup_by_symid. The primitive + ADT-constructor fallbacks
// mirror Env::lookup's behavior (step 3 + 4) so callers that
// switch to this helper get the same observable result as
// lookup(name) when no binding is found.
//
// Note: this is a SCOPED migration tool, not a permanent API.
// When Phase 2.5 ships the actual drop of bindings_, the
// helper either goes away (callers intern once + use
// lookup_by_symid directly) or stays as a thin convenience
// wrapper. The 6 current Env::lookup(name) call sites
// (apply_closure parent walk, EnvView parent walk, module
// lookup, fn_name lookup, eval-time lookup, capture lookup)
// will migrate one per Phase 2.5.0 commit.
std::optional<types::EvalValue> Env::lookup_by_intern(std::string_view n,
                                                      const aura::ast::StringPool* pool) const {
    // Resolve which pool to use: legacy passed-in pool if
    // non-null, else fall back to the env's own pool_ (set
    // via set_pool for closures that captured a non-canonical
    // pool), else nullptr. The lookup_by_symid call below
    // will then route through whichever pool is appropriate.
    // Note: use_pool is non-const because intern() mutates the
    // pool. const_cast is safe here because the env holds the
    // pool by non-const pointer (pool_) or by the caller's
    // pointer (legacy). The lookup_by_intern method itself is
    // logically const (no observable env state change beyond
    // the pool's intern side effect, which is idempotent for
    // already-interned names).
    const aura::ast::StringPool* use_pool = pool ? pool : pool_.load(std::memory_order_acquire);
    if (!use_pool) {
        // No pool available — can't intern. Fall through to
        // the legacy string-based lookup as a last resort.
        return lookup(n);
    }
    auto sym = use_pool->intern(n);
    auto found = lookup_by_symid(sym);
    if (found)
        return found;
    // Fallbacks mirror Env::lookup's primitive + ADT paths.
    // These are not SymId-specific — the slot_for_name lookup
    // uses the string name directly.
    if (primitives_) {
        auto slot = primitives_->slot_for_name(n);
        if (slot != std::numeric_limits<std::size_t>::max()) {
            return make_primitive(slot);
        }
    }
    {
        // Step 2.3: use per-evaluator adt_runtime_ (FFI pattern).
        // adt_runtime_ lives on the Evaluator, not on Env; access
        // via the owner_ back-pointer (see Env::lookup fix above
        // for the same pattern).
        if (owner_) {
            if (auto slot = owner_->adt_runtime().find_ctor(std::string(n)))
                return make_primitive(*slot);
        }
    }
    // Issue #4350: final string fallback — covers delegated capture
    // bindings (the shared snapshot's name index) that the SymId path
    // cannot see cross-pool.
    if (auto v = lookup(n))
        return v;
    return std::nullopt;
}

// ═══════════════════════════════════════════════════════════════
// Issue #145 Phase 2.1 — EnvFrame SoA infrastructure
// ═══════════════════════════════════════════════════════════════
//
// EnvFrame is the SoA counterpart to Env. Same data layout, but
// `parent_id_` (EnvId, uint32_t) replaces `parent_` (Env*). The
// methods below are the "local-only" variants — they operate on
// one frame and do NOT walk the parent chain. Walk-aware access
// lives on Evaluator (walk_env_frames, lookup_by_symid_chain).
//
// Today Env and EnvFrame coexist. Migration is Phase 2.2.

// EnvFrame::bind — parallel to Env::bind (which writes only
// to bindings_, no mirror). SymId mirroring happens via
// bind_symid (the fast path). If you need both arrays in sync,
// bind via SymId + have pool_ set.
void EnvFrame::bind(const std::string& n, types::EvalValue v) {
    bind_with_linear_state(n, std::move(v), linear_rt::Untracked);
}

// EnvFrame::bind_symid — parallel to Env::bind_symid. Mirrors
// to bindings_ when pool_ is set so legacy lookup(string)
// callers still find the param.
void EnvFrame::bind_symid(aura::ast::SymId s, types::EvalValue v) {
    bind_symid_with_linear_state(s, std::move(v), linear_rt::Untracked);
}

// Issue #1539: bind with explicit linear ownership state.
// Issue #1861: same single-writer contract as Env::bind_with_linear_state
// (no frame-level lock; pool intern not TS without external serialize).
void EnvFrame::bind_with_linear_state(const std::string& n, types::EvalValue v,
                                      std::uint8_t state) {
    invalidate_lookup_index();
    bindings_.emplace_back(n, v);
    // If pool_ can resolve name → SymId, keep primary SoA in sync.
    if (pool_) {
        auto s = pool_->intern(n);
        bindings_symid_.emplace_back(s, v);
        linear_rt::note_state_written(state); // #4683
        bindings_linear_ownership_state_.push_back(state);
    }
    // Issue #5660: O(1) post-bind assertion for the entry just appended.
    // The full O(n) check remains at frame retirement/reuse and in the
    // #1903 tests. The bound name is reused, not re-resolved.
    const bool dual_ok = [&]() noexcept {
        if (bindings_.size() != bindings_symid_.size() ||
            bindings_linear_ownership_state_.size() != bindings_symid_.size())
            return false;
        const auto last = bindings_.size() - 1;
        if (bindings_[last].second != bindings_symid_[last].second)
            return false;
        return n.empty() || bindings_[last].first == n;
    }();
    if (owner_) {
        owner_->bump_envframe_dual_consistency_asserted();
        if (dual_ok)
            owner_->bump_bindings_dual_sync_count();
        else
            owner_->bump_envframe_desync_detected();
    }
}

void EnvFrame::bind_symid_with_linear_state(aura::ast::SymId s, types::EvalValue v,
                                            std::uint8_t state) {
    invalidate_lookup_index();
    bindings_symid_.emplace_back(s, v);
    linear_rt::note_state_written(state); // #4683
    bindings_linear_ownership_state_.push_back(state);
    std::string_view bound_name;
    if (pool_) {
        bound_name = pool_->resolve(s);
        if (!bound_name.empty())
            bindings_.emplace_back(std::string(bound_name), v);
    }
    // Issue #5660: O(1) check for the entry just appended. bind_symid has
    // an asymmetry: when pool_ is set but resolve(s) is empty (synthetic /
    // unresolved SymId), bindings_ stays shorter than bindings_symid_ — a
    // real desync; this still bumps envframe_desync_detected_.
    const bool dual_ok = [&]() noexcept {
        if (bindings_.size() != bindings_symid_.size() ||
            bindings_linear_ownership_state_.size() != bindings_symid_.size())
            return false;
        const auto last = bindings_.size() - 1;
        if (bindings_[last].second != bindings_symid_[last].second)
            return false;
        return bound_name.empty() || bindings_[last].first == bound_name;
    }();
    if (owner_) {
        owner_->bump_envframe_dual_consistency_asserted();
        if (dual_ok)
            owner_->bump_bindings_dual_sync_count();
        else
            owner_->bump_envframe_desync_detected();
    }
}

// Issue #1903: dual-path consistency enforcement. Three checks:
//   1. Length: bindings_.size() == bindings_symid_.size()
//   2. Linear ownership state length matches bindings_symid_.size()
//   3. Content parity (when pool_ is set AND lengths match):
//      for each index i, bindings_[i].second == bindings_symid_[i].second
//      AND (when pool_.load(std::memory_order_acquire)->resolve(symid) is non-empty)
//           bindings_[i].first == pool_.load(std::memory_order_acquire)->resolve(symid).
//
// Bumps envframe_dual_consistency_asserted_ on every call (regardless
// of pass/fail). On desync: also bumps envframe_desync_detected_.
// On pass: bumps bindings_dual_sync_count_. When owner_ is nullptr
// (stack-local test frames), the helper still runs the checks but
// skips the counter bumps (counters live on the owning Evaluator).
//
// Returns true iff both paths are equivalent.
bool EnvFrame::ensure_dual_path_consistent() const noexcept {
    if (owner_)
        owner_->bump_envframe_dual_consistency_asserted();

    bool ok = true;
    // Check 1: length equality. The most common drift mode after
    // bind_symid_with_linear_state when pool_.load(std::memory_order_acquire)->resolve(s) returns
    // empty (bindings_ stays shorter than bindings_symid_).
    if (bindings_.size() != bindings_symid_.size()) {
        ok = false;
    }
    // Check 2: linear ownership SoA must mirror bindings_symid_.
    if (bindings_linear_ownership_state_.size() != bindings_symid_.size()) {
        ok = false;
    }
    // Check 3: content parity (only when pool_ is set AND lengths
    // agree — comparing content when lengths disagree would crash
    // or be misleading). When pool_ is null, the frame uses only
    // bindings_ as primary (legacy pool-less mode); dual-path
    // consistency degenerates to length-only (already checked).
    if (ok && pool_ && bindings_.size() == bindings_symid_.size()) {
        const std::size_t n = bindings_symid_.size();
        for (std::size_t i = 0; i < n; ++i) {
            // Value parity (compare the EvalValue — operator== exists
            // for POD copy semantics on the int64 storage).
            if (bindings_[i].second != bindings_symid_[i].second) {
                ok = false;
                break;
            }
            // Name parity: only check when the SymId resolves to a
            // non-empty string (synthetic SymIds legitimately have
            // no name; the empty-skip in bind_symid_with_linear_state
            // is intentional).
            const std::string_view expected = pool_->resolve(bindings_symid_[i].first);
            if (!expected.empty() && bindings_[i].first != expected) {
                ok = false;
                break;
            }
        }
    }

    if (owner_) {
        if (ok)
            owner_->bump_bindings_dual_sync_count();
        else
            owner_->bump_envframe_desync_detected();
    }
    return ok;
}

// Issue #5872: materialize_call_env's hot form. cap_snap_for_frame ran
// the full content check (capture_frame_dual_diverges) when it built the
// snapshot, and a capture frame's names do not change after alloc; each
// append is also checked by the #5660 O(1) post-bind assertion. What is
// left to re-check per call is the cheap part: the three array lengths
// and the value parity (integer compares, no StringPool lock/decode).
bool EnvFrame::ensure_dual_path_consistent_fast() const noexcept {
    if (owner_)
        owner_->bump_envframe_dual_consistency_asserted();

    bool ok = bindings_.size() == bindings_symid_.size() &&
              bindings_linear_ownership_state_.size() == bindings_symid_.size();
    if (ok) {
        const std::size_t n = bindings_symid_.size();
        for (std::size_t i = 0; i < n; ++i) {
            if (bindings_[i].second != bindings_symid_[i].second) {
                ok = false;
                break;
            }
        }
    }

    if (owner_) {
        if (ok)
            owner_->bump_bindings_dual_sync_count();
        else
            owner_->bump_envframe_desync_detected();
    }
    return ok;
}

bool EnvFrame::set_linear_ownership_state(aura::ast::SymId s, std::uint8_t state) {
    for (std::size_t i = bindings_symid_.size(); i > 0; --i) {
        const std::size_t idx = i - 1;
        if (bindings_symid_[idx].first == s) {
            if (idx >= bindings_linear_ownership_state_.size())
                bindings_linear_ownership_state_.resize(bindings_symid_.size(),
                                                        linear_rt::Untracked);
            linear_rt::note_state_written(state); // #4683
            bindings_linear_ownership_state_[idx] = state;
            return true;
        }
    }
    return false;
}

bool EnvFrame::set_linear_ownership_state_by_name(const std::string& n, std::uint8_t state) {
    if (!pool_)
        return false;
    return set_linear_ownership_state(pool_->intern(n), state);
}

// EnvFrame::lookup_local — Env::lookup minus parent walk +
// primitive + ADT fallbacks. Pure frame-local lookup. Use
// Evaluator::walk_env_frames for chain-aware lookup.
//
// P0 migration: EnvFrame no longer holds a cells_ pointer
// (removed from struct for pure data / no pointer-to-heap).
// If the bound value is a cell sentinel, we return it as-is.
// Cell resolution is centralized in the Evaluator's
// lookup_by_symid_chain (and legacy Env paths) using the
// owning Evaluator's central cells_ pmr::vector. This
// makes frames fully index-driven and reallocation-safe.
std::shared_ptr<const EnvFrameLookupIndex> EnvFrameLookupIndex::build(
    std::span<const std::pair<std::string, types::EvalValue>> bindings,
    std::span<const std::pair<aura::ast::SymId, types::EvalValue>> bindings_symid) {
    auto out = std::make_shared<EnvFrameLookupIndex>();
    out->sym_count_ = bindings_symid.size();
    out->name_count_ = bindings.size();

    if (bindings_symid.size() > kThreshold) {
        std::size_t cap = 16;
        const std::size_t target = bindings_symid.size() * 2 + 1;
        while (cap < target)
            cap <<= 1;
        out->sym_slots_.resize(cap);
        out->sym_mask_ = cap - 1;
        // 倒序插入：首次写入即最新绑定（与 rbegin() -> rend() 遮蔽语义完全一致）
        for (std::size_t rev = bindings_symid.size(); rev > 0; --rev) {
            const std::size_t i = rev - 1;
            const aura::ast::SymId key = bindings_symid[i].first;
            std::size_t idx = hash_symid(key) & out->sym_mask_;
            for (;;) {
                SymSlot& slot = out->sym_slots_[idx];
                if (slot.index == kEmptySlot) {
                    slot.key = key;
                    slot.index = static_cast<std::uint32_t>(i);
                    break;
                }
                if (slot.key == key)
                    break;
                idx = (idx + 1) & out->sym_mask_;
            }
        }
    }

    if (bindings.size() > kThreshold) {
        std::size_t cap = 16;
        const std::size_t target = bindings.size() * 2 + 1;
        while (cap < target)
            cap <<= 1;
        out->name_slots_.resize(cap);
        out->name_mask_ = cap - 1;
        for (std::size_t rev = bindings.size(); rev > 0; --rev) {
            const std::size_t i = rev - 1;
            const std::string_view key = bindings[i].first;
            const std::uint64_t h = hash_name(key);
            std::size_t idx = static_cast<std::size_t>(h) & out->name_mask_;
            for (;;) {
                NameSlot& slot = out->name_slots_[idx];
                if (slot.index == kEmptySlot) {
                    slot.hash = h;
                    slot.index = static_cast<std::uint32_t>(i);
                    break;
                }
                if (slot.hash == h && bindings[slot.index].first == key)
                    break;
                idx = (idx + 1) & out->name_mask_;
            }
        }
    }

    return out;
}

const EnvFrameLookupIndex*
EnvFrame::ensure_lookup_index(EnvFrameLookupCache::ReaderGuard& guard) const noexcept {
    const std::size_t nc = bindings_.size();
    const std::size_t sc = bindings_symid_.size();
    if (nc <= EnvFrameLookupIndex::kThreshold && sc <= EnvFrameLookupIndex::kThreshold)
        return nullptr;
    if (const auto* idx = lookup_index_cache_.load(guard)) {
        if (idx->name_count() == nc && idx->sym_count() == sc)
            return idx;
    }
    // Issue #6132: 释放当前线程读者计数后再进入发布/排干路径，避免自死锁。
    guard.release();
    std::shared_ptr<const EnvFrameLookupIndex> old_owner;
    bool build_failed = false;
    {
        ExportIndexSpinGuard lk(lookup_index_cache_.build_lock_);
        const EnvFrameLookupIndex* raw = lookup_index_cache_.ptr_.load(std::memory_order_relaxed);
        if (raw == nullptr || raw->name_count() != nc || raw->sym_count() != sc) {
            try {
                auto built = EnvFrameLookupIndex::build(bindings_, bindings_symid_);
                const EnvFrameLookupIndex* next_raw = built.get();
                old_owner = std::move(lookup_index_cache_.owner_);
                lookup_index_cache_.owner_ = std::move(built);
                lookup_index_cache_.ptr_.store(next_raw, std::memory_order_seq_cst);
                if (old_owner) {
                    const std::uint8_t old_gen =
                        lookup_index_cache_.gen_.fetch_xor(1U, std::memory_order_seq_cst) & 1U;
                    while (lookup_index_cache_.reader_counter(old_gen).load(
                               std::memory_order_acquire) != 0) {
                        std::this_thread::yield();
                    }
                }
            } catch (const std::bad_alloc&) {
                // 保持原状态，回退到线性扫描
                build_failed = true;
            }
        }
    }
    old_owner.reset();
    if (build_failed)
        return nullptr;
    guard.acquire();
    if (const auto* fresh = lookup_index_cache_.load(guard)) {
        if (fresh->name_count() == nc && fresh->sym_count() == sc)
            return fresh;
    }
    return nullptr;
}

std::optional<types::EvalValue> EnvFrame::lookup_local_name_only(std::string_view n) const {
    if (bindings_.size() > EnvFrameLookupIndex::kThreshold) {
        EnvFrameLookupCache::ReaderGuard guard(lookup_index_cache_);
        if (const auto* idx = ensure_lookup_index(guard)) {
            if (auto slot = idx->lookup_name(bindings_, n))
                return bindings_[*slot].second;
            return std::nullopt;
        }
    }
    for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it) {
        if (it->first == n) {
            return it->second;
        }
    }
    return std::nullopt;
}

std::optional<types::EvalValue> EnvFrame::lookup_local(const std::string& n) const {
    // Issue #2251 env_gen fence lives on Evaluator chain walks
    // (lookup_by_symid_chain / walk_env_frames), not frame-local
    // pure lookup — EnvFrame has no Evaluator members.
    if (auto v = lookup_local_name_only(n))
        return v;
    if (!export_views_.empty())
        return lookup_export_views(n);
    return std::nullopt;
}

// EnvFrame::lookup_local_by_symid — Env::lookup_by_symid minus
// parent walk. Pure frame-local SymId compare.
//
// P0 migration: same as lookup_local — return raw sentinel
// (cell or not). Central deref lives in Evaluator.
std::optional<types::EvalValue> EnvFrame::lookup_local_by_symid(aura::ast::SymId s) const {
    if (bindings_symid_.size() > EnvFrameLookupIndex::kThreshold) {
        EnvFrameLookupCache::ReaderGuard guard(lookup_index_cache_);
        if (const auto* idx = ensure_lookup_index(guard)) {
            if (auto slot = idx->lookup_symid(s))
                return bindings_symid_[*slot].second;
            return std::nullopt;
        }
    }
    for (auto it = bindings_symid_.rbegin(); it != bindings_symid_.rend(); ++it) {
        if (it->first == s) {
            return it->second;
        }
    }
    return std::nullopt;
}

// Evaluator::alloc_env_frame — append a new EnvFrame and return
// its id. The id is the new size()-1 of env_frames_. Returns
// NULL_ENV_ID on overflow (>4G envs, which is unreachable in
// practice for a single evaluator lifetime).
//
// P0 (EnvFrame SoA): frames are allocated with only parent_id +
// primitives_. No cells_ pointer (pure data). Cell resolution
// centralized later in lookup paths using Evaluator::cells_.
std::uint64_t Evaluator::current_thread_token() noexcept {
    static thread_local const std::uint64_t token = []() noexcept {
        static std::atomic<std::uint64_t> next{1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }();
    return token;
}

bool Evaluator::is_ephemeral_fiber_thread() const noexcept {
    return aura::serve::g_current_fiber == nullptr && aura_fiber_body_active() != 0;
}

aura::compiler::EnvId Evaluator::alloc_env_frame(EnvId parent_id, const Primitives* primitives) {
    // Issue #4717 step 2: allocation fast path + Issue #6065 per-worker TLAB.
    // Slot REUSE rewrites an already-published slot under that id's
    // EnvFramesShard exclusive lock (Issue #4790), while EnvFrameTlab batches
    // up to 32 reuse ids per env_frame_alloc_mtx_ acquisition and releases
    // env_frame_alloc_mtx_ BEFORE taking the shard lock or cap_snap_mtx_.
    static constexpr std::size_t kEnvFrameTlabBatch = 32;
    struct EnvFrameTlab {
        const Evaluator* owner = nullptr;
        std::uint64_t instance = 0;
        std::uint64_t epoch = 0;
        std::array<EnvId, kEnvFrameTlabBatch> ids{};
        std::size_t count = 0;
    };
    static thread_local EnvFrameTlab tlab;

    // Issue #4459: reuse a frame the tree-walker sweep cleared.
    auto restamp_reused = [&](EnvId id) -> EnvId {
        // Issue #4790: a reused slot is ALREADY PUBLISHED, so restamp under
        // that id's EnvFramesShard unique lock (without holding
        // env_frame_alloc_mtx_).
        std::unique_lock<std::shared_mutex> wlock(
            env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #4790
        EnvFrame& fr = env_frames_[id];
        fr.invalidate_lookup_index();
        fr.bindings_.clear();
        fr.bindings_symid_.clear();
        fr.bindings_linear_ownership_state_.clear();
        if (!fr.export_views_.empty())
            fr.export_views_.clear();
        fr.reset_export_view_index();
        fr.parent_id = parent_id;
        fr.primitives_ = primitives;
        fr.pool_ = nullptr;
        // Issue #5059: reset every marker the reuse restamps.
        fr.live_safe_top_ = false;
        fr.version_ = defuse_version_.load(std::memory_order_acquire);
        fr.env_gen_stamp_ = env_generation_;
        fr.set_owner(this);
        fr.set_tlab_spare(false);
        const bool had_cap_snap = fr.take_has_cap_snap();
        wlock.unlock(); // ends the #4790 shard critical section
        if (had_cap_snap) {
            // Issue #4448 / #6065: only take cap_snap_mtx_ when this frame
            // actually had a cached CapSnapshot.
            auto& cs = cap_snap_shard(id);
            std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
            cs.cap_snap_cache_.erase(id);
            cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
        }
        env_frame_reuse_hits_.fetch_add(1, std::memory_order_relaxed); // Issue #5057 AC4
        return id;
    };

    // Issue #6065: CLI thread-backend fibers are one OS thread per fiber, so a
    // thread-local 32-slot batch would strand ~29 reuse ids when every fiber
    // thread exits and each sweep would recount them as newly reclaimed
    // (#4853/#5099). Scheduler workers and the long-lived host keep the TLAB.
    const bool ephemeral_thread_body =
        aura::serve::g_current_fiber == nullptr && aura_fiber_body_active() != 0;
    const std::uint64_t cur_epoch = env_frame_tlab_epoch_.load(std::memory_order_acquire);
    const bool inc_active_fast = inc_gc_active_.load(std::memory_order_acquire);
    if (!ephemeral_thread_body && !inc_active_fast && tlab.owner == this &&
        tlab.instance == instance_id_ && tlab.epoch == cur_epoch && tlab.count > 0) {
        const EnvId id = tlab.ids.at(--tlab.count);
        if (id < env_frames_.size())
            return restamp_reused(id);
    }

    EnvId popped_id = NULL_ENV_ID;
    {
        std::scoped_lock<std::mutex> alloc_lock(env_frame_alloc_mtx_);
        if (env_frames_.size() >= NULL_ENV_ID) {
            env_frame_arena::fail(env_frames_.size(), env_frames_.size(), EnvFrameStore::kMaxSlots);
        }
        const std::uint64_t locked_epoch = env_frame_tlab_epoch_.load(std::memory_order_acquire);
        const bool inc_active = inc_gc_active_.load(std::memory_order_acquire);
        const std::size_t n_frames = env_frames_.size();
        if (tlab.owner != this || tlab.instance != instance_id_ || tlab.epoch != locked_epoch) {
            tlab.owner = this;
            tlab.instance = instance_id_;
            tlab.epoch = locked_epoch;
            tlab.count = 0;
        }
        if (inc_active || ephemeral_thread_body) {
            // While incremental GC is active, never hand out a cached or
            // freelist frame without calling inc_gc_note_frame_reuse(id)
            // under env_frame_alloc_mtx_ right when the frame is allocated.
            while (!ephemeral_thread_body && tlab.count > 0) {
                const EnvId id = tlab.ids.at(--tlab.count);
                if (id < n_frames) {
                    if (inc_active)
                        inc_gc_note_frame_reuse(id);
                    popped_id = id;
                    break;
                }
            }
            if (popped_id == NULL_ENV_ID) {
                while (!env_frame_reuse_.empty()) {
                    const EnvId id = env_frame_reuse_.back();
                    env_frame_reuse_.pop_back();
                    if (id >= n_frames)
                        continue;
                    if (id < env_frame_on_freelist_.size())
                        env_frame_on_freelist_[id] = 0;
                    if (inc_active)
                        inc_gc_note_frame_reuse(id);
                    popped_id = id;
                    break;
                }
            }
        } else {
            while (!env_frame_reuse_.empty() && tlab.count < kEnvFrameTlabBatch) {
                const EnvId id = env_frame_reuse_.back();
                env_frame_reuse_.pop_back();
                if (id >= n_frames)
                    continue;
                if (id < env_frame_on_freelist_.size())
                    env_frame_on_freelist_[id] = 0;
                if (id < env_frames_.size())
                    env_frames_[id].set_tlab_spare(true);
                tlab.ids.at(tlab.count++) = id;
            }
            if (tlab.count > 0) {
                popped_id = tlab.ids.at(--tlab.count);
            }
        }
        if (popped_id == NULL_ENV_ID) {
            // Issue #1384: construct the frame locally with version_ =
            // current defuse_version_ BEFORE push_back.
            EnvFrame fr(parent_id, primitives, defuse_version_.load(std::memory_order_acquire));
            fr.env_gen_stamp_ = env_generation_;
            fr.set_owner(this);
            const EnvId id = env_frames_.push_back(std::move(fr));
            if (id == NULL_ENV_ID) {
                env_frame_arena::fail(env_frames_.size(), env_frames_.size(),
                                      EnvFrameStore::kMaxSlots);
            }
            env_frames_published_size_.store(env_frames_.size(), std::memory_order_release);
            env_frame_reuse_misses_.fetch_add(1, std::memory_order_relaxed);
            if (id >= env_frame_on_freelist_.size())
                env_frame_on_freelist_.resize(id + 1, 0);
            env_frame_on_freelist_[id] = 0;
            return id;
        }
    }
    return restamp_reused(popped_id);
}


// Evaluator::alloc_env_frame_from_env — Issue #145 Phase 2.3.
// Mirror an Env's parallel binding arrays into a new frame in
// env_frames_. The new frame's parent_id defaults to
// e.parent_id() (preserving the captured env's parent-chain
// position in the SoA arena); callers can override with an
// explicit parent_id if they want to re-parent the frame.
//
// Issue #1482 restore: copy BOTH bindings_symid_ (PRIMARY) and
// legacy string bindings_ into the frame. Define / multi-define
// begin often bind via Env::bind without a pool (string-only); if
// we drop string bindings at capture, set! free vars (total-pass)
// and recursive nested defines (seen?) become unbound after
// materialize_call_env. SymId path remains primary for new binds
// that go through bind_symid / bind_with_linear_state(+pool).
//
// primitives_/pool_/cells_ deliberately not part of the frame
// (cells_ removed entirely from EnvFrame struct in P0 step 1;
// resolution centralized on Evaluator). This keeps frames
// as pure, index-only data.
aura::compiler::EnvId Evaluator::alloc_env_frame_from_env(const Env& e, EnvId parent_id) {
    e.ensure_name_mirror(); // #5838 phase 3: capture needs the string mirror
    // Issue #4350: a materialized call env keeps free bindings in
    // cap_snapshot and sets parent_id_ to that frame's parent. Copying
    // only bindings_ would drop the outer named-let and module defines
    // (unbound `loop` / `boids-list-ref` inside a nested named let).
    // Parent the SoA frame at the capture the snapshot was built from.
    EnvId pid = parent_id;
    if (parent_id == NULL_ENV_ID) {
        if (const auto& snap = e.cap_snapshot(); snap && snap->source_frame != NULL_ENV_ID)
            pid = snap->source_frame;
        else
            pid = e.parent_id();
    }
    // Issue #4717: the capture source may BE the shared top env (a closure
    // capturing a global define), which another body may be binding into.
    // Hold the publication lock shared for the whole copy; empty guard for
    // private envs.
    auto src_guard = e.lock_bindings_shared();
    // Issue #5524: a freshly appended id cannot have a cap-snapshot entry;
    // only a REUSED id may carry the previous occupant's. Remember the size
    // before the alloc so the erase below can skip the global cap_snap lock
    // on the common (append) path.
    // Issue #6074: acquire raw slot and perform restamp + bindings copy under
    // ONE single shard unique_lock, eliminating the second shard write lock
    // and avoiding unconditional global cap_snap_mtx_ writes on reused slots.
    bool is_reused = false;
    EnvId id = alloc_env_frame_slot_raw(pid, nullptr, is_reused);
    if (id == NULL_ENV_ID)
        return NULL_ENV_ID;
    std::unique_lock<std::shared_mutex> wlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    EnvFrame& fr = env_frames_[id];
    bool had_cap_snap = false;
    if (is_reused) {
        fr.parent_id = pid;
        fr.primitives_ = nullptr;
        fr.live_safe_top_ = false;
        fr.env_gen_stamp_ = env_generation_;
        fr.set_tlab_spare(false);
        had_cap_snap = fr.take_has_cap_snap();
        env_frame_reuse_hits_.fetch_add(1, std::memory_order_relaxed);
    }
    // e is `const`, so .bindings()/.bindings_symid() return
    // std::span (const overload).
    fr.invalidate_lookup_index();
    auto bss = e.bindings_symid();
    fr.bindings_symid_.assign(bss.begin(), bss.end());
    // Dual-path capture: preserve string-keyed cells (Define without pool).
    auto bs = e.bindings();
    fr.bindings_.assign(bs.begin(), bs.end());
    fr.export_views_ = e.export_views();
    fr.set_export_view_index(e.snapshot_export_view_index());
    // Issue #4351/#4352: record the pool the SymId keys were interned in.
    // SymIds are pool-local; a raw-id match against keys from a DIFFERENT
    // pool is a collision (e.g. `cons`@loaded-pool == `foldl`@prelude-pool
    // resolved to foldl's closure). Lookup walks only trust the frame's
    // SymId scan when the query pool equals this pool; the string scan is
    // pool-independent and stays authoritative for names.
    fr.pool_ = e.pool();
    // Issue #1539: copy linear ownership SoA (pad/truncate to match).
    auto los = e.bindings_linear_ownership_state();
    fr.bindings_linear_ownership_state_.assign(los.begin(), los.end());
    if (fr.bindings_linear_ownership_state_.size() < fr.bindings_symid_.size()) {
        fr.bindings_linear_ownership_state_.resize(fr.bindings_symid_.size(), linear_rt::Untracked);
    } else if (fr.bindings_linear_ownership_state_.size() > fr.bindings_symid_.size()) {
        fr.bindings_linear_ownership_state_.resize(fr.bindings_symid_.size());
    }
    // Issue #1903: owner_ back-pointer so ensure_dual_path_consistent()
    // (called below) can route counter bumps through the owning Evaluator.
    fr.set_owner(this);
    // Issue #5660: this run is a per-closure capture, not a bind. The frame
    // was filled by direct array copies, so release builds only need the
    // O(1) length/linear parity here; the full content check (SymId ->
    // string re-resolve per binding) stays in debug builds and at frame
    // retire/reuse.
#ifndef NDEBUG
    ensure_envframe_dual_path_consistency(fr);
#else
    {
        const bool dual_ok =
            fr.bindings_.size() == fr.bindings_symid_.size() &&
            fr.bindings_linear_ownership_state_.size() == fr.bindings_symid_.size();
        bump_envframe_dual_consistency_asserted();
        if (dual_ok)
            bump_bindings_dual_sync_count();
        else
            bump_envframe_desync_detected();
    }
#endif
    // Issue #1384: re-stamp version_ AFTER all assignments so the
    // frame captures defuse_version_ at COMPLETION, not at the
    // moment alloc_env_frame returned. Without this, a defuse
    // bump landing between alloc_env_frame and the assignments
    // would leave the frame with a stale version_ (frame is
    // wrongly classified as stale by is_env_frame_stale even
    // though its bindings are current).
    fr.version_ = defuse_version_.load(std::memory_order_acquire);
    // Issue #4459: a reused id may still have the previous occupant's
    // snapshot (or an empty one built in the window before this fill).
    // Drop it while the shard lock is held so the next materialize
    // rebuilds from these bindings. Fresh ids have no entry.
    wlock.unlock();
    if (had_cap_snap) {
        auto& cs = cap_snap_shard(id);
        std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
        cs.cap_snap_cache_.erase(id);
        cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
    }
    // Env frames live in the shared evaluator arena, not in the caller's
    // request arena. Pace the shared collector on their allocation too:
    // fiber bodies allocate capture frames under a request arena whose
    // other object mints (pairs/strings/cells/closures) are arena-owned
    // and do not advance the shared trigger (#5761), so GC otherwise
    // stopped running while joined fibers' frames piled up. Charge only
    // when the frame is not owned by an explicit request arena (matching
    // pair/string pacing); an arena-backed request already returns its
    // capture frames at exit and must not force collections mid-request.
    const auto* req_frame = aura::req_arena::current_frame();
    if (req_frame == nullptr || req_frame->fiber_private) {
        note_tw_closure_alloc();
        file_heap_allocs_since_reclaim_.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}

aura::compiler::EnvId Evaluator::alloc_env_frame_slot_raw(EnvId parent_id,
                                                          const Primitives* primitives,
                                                          bool& is_reused) {
    // Issue #4717 step 2: allocation fast path + Issue #6065 per-worker TLAB.
    // Issue #6074: split raw slot acquisition from shard restamp so
    // alloc_env_frame_from_env acquires the shard unique_lock ONCE instead of
    // twice and avoids unnecessary global cap_snap_mtx_ writes.
    static constexpr std::size_t kEnvFrameTlabBatch = 32;
    struct EnvFrameTlab {
        const Evaluator* owner = nullptr;
        std::uint64_t instance = 0;
        std::uint64_t epoch = 0;
        std::array<EnvId, kEnvFrameTlabBatch> ids{};
        std::size_t count = 0;
    };
    static thread_local EnvFrameTlab tlab;

    const bool ephemeral_thread_body =
        aura::serve::g_current_fiber == nullptr && aura_fiber_body_active() != 0;
    const std::uint64_t cur_epoch = env_frame_tlab_epoch_.load(std::memory_order_acquire);
    const bool inc_active_fast = inc_gc_active_.load(std::memory_order_acquire);
    if (!ephemeral_thread_body && !inc_active_fast && tlab.owner == this &&
        tlab.instance == instance_id_ && tlab.epoch == cur_epoch && tlab.count > 0) {
        const EnvId id = tlab.ids.at(--tlab.count);
        if (id < env_frames_.size()) {
            is_reused = true;
            return id;
        }
    }

    EnvId popped_id = NULL_ENV_ID;
    {
        std::scoped_lock<std::mutex> alloc_lock(env_frame_alloc_mtx_);
        if (env_frames_.size() >= NULL_ENV_ID) {
            env_frame_arena::fail(env_frames_.size(), env_frames_.size(), EnvFrameStore::kMaxSlots);
        }
        const std::uint64_t locked_epoch = env_frame_tlab_epoch_.load(std::memory_order_acquire);
        const bool inc_active = inc_gc_active_.load(std::memory_order_acquire);
        const std::size_t n_frames = env_frames_.size();
        if (tlab.owner != this || tlab.instance != instance_id_ || tlab.epoch != locked_epoch) {
            tlab.owner = this;
            tlab.instance = instance_id_;
            tlab.epoch = locked_epoch;
            tlab.count = 0;
        }
        if (inc_active || ephemeral_thread_body) {
            while (!ephemeral_thread_body && tlab.count > 0) {
                const EnvId id = tlab.ids.at(--tlab.count);
                if (id < n_frames) {
                    if (inc_active)
                        inc_gc_note_frame_reuse(id);
                    popped_id = id;
                    break;
                }
            }
            if (popped_id == NULL_ENV_ID) {
                while (!env_frame_reuse_.empty()) {
                    const EnvId id = env_frame_reuse_.back();
                    env_frame_reuse_.pop_back();
                    if (id >= n_frames)
                        continue;
                    if (id < env_frame_on_freelist_.size())
                        env_frame_on_freelist_[id] = 0;
                    if (inc_active)
                        inc_gc_note_frame_reuse(id);
                    popped_id = id;
                    break;
                }
            }
        } else {
            while (!env_frame_reuse_.empty() && tlab.count < kEnvFrameTlabBatch) {
                const EnvId id = env_frame_reuse_.back();
                env_frame_reuse_.pop_back();
                if (id >= n_frames)
                    continue;
                if (id < env_frame_on_freelist_.size())
                    env_frame_on_freelist_[id] = 0;
                if (id < env_frames_.size())
                    env_frames_[id].set_tlab_spare(true);
                tlab.ids.at(tlab.count++) = id;
            }
            if (tlab.count > 0) {
                popped_id = tlab.ids.at(--tlab.count);
            }
        }
        if (popped_id == NULL_ENV_ID) {
            EnvFrame fr(parent_id, primitives, defuse_version_.load(std::memory_order_acquire));
            fr.env_gen_stamp_ = env_generation_;
            fr.set_owner(this);
            const EnvId id = env_frames_.push_back(std::move(fr));
            if (id == NULL_ENV_ID) {
                env_frame_arena::fail(env_frames_.size(), env_frames_.size(),
                                      EnvFrameStore::kMaxSlots);
            }
            env_frames_published_size_.store(env_frames_.size(), std::memory_order_release);
            env_frame_reuse_misses_.fetch_add(1, std::memory_order_relaxed);
            if (id >= env_frame_on_freelist_.size())
                env_frame_on_freelist_.resize(id + 1, 0);
            env_frame_on_freelist_[id] = 0;
            is_reused = false;
            return id;
        }
    }
    is_reused = true;
    return popped_id;
}


// Issue #1482 Commit 3 (desync strengthen, part A) + #1903:
// post-Commit 1/2 the legacy `bindings_` array is no longer eagerly
// populated — it stays empty until a caller invokes
// `Env::bindings_with_names()` (which materializes via
// `pool_.load(std::memory_order_acquire)->resolve()` + `"@<symid:N>"` fallback). Issue #1903 turned
// the size-only check into a full 3-check semantic comparison
// (length + linear-ownership SoA + content parity when pool_ is set)
// inside EnvFrame::ensure_dual_path_consistent(). This free function
// now delegates to the member helper for the canonical
// implementation. The legacy `bump_envframe_desync_detected()` and
// `bump_bindings_dual_sync_count()` counter family is preserved;
// #1903 also added `envframe_dual_consistency_asserted_` which counts
// every check (pass + fail) so dashboards can compute the
// fail-rate.
bool Evaluator::ensure_envframe_dual_path_consistency(const EnvFrame& fr) const noexcept {
    return fr.ensure_dual_path_consistent();
}

// Evaluator::materialize_call_env — Issue #145 Phase 2.3.
// Build a fresh Env for evaluating a closure body. When the
// closure's captured env is registered in env_frames_
// (cl.env_id ≠ NULL_ENV_ID), rebuild the call env from the
// frame's bindings and wire the SoA walk (owner_ +
// parent_id_) so lookup_cell_ptr / lookup_cell_index route
// parent lookups through walk_env_frames instead of pointer
// chase. Otherwise fall back to copying the legacy `cl.env`
// raw pointer — this preserves correct behavior for any
// stack-allocated local-eval closures that have not yet been
// registered in the SoA arena.
//
// primitives_/cells_/pool_ are NOT set here — they are
// runtime support pointers that the caller wires after
// materialization (apply_closure sets them inline; TCO tail
// call sites set them via tail_env.set_*). Keeping them out
// of this helper makes the helper usable from any code path
// that has a closure but might not need a fully wired env.
// Issue #4350 / #5654: lazily-built shared capture snapshot keyed by
// capture frame id. Linear frames are included (indexes only depend on
// the binding vectors). Frames are immutable after alloc, so the frozen
// view never goes stale; an in-place linear write drops the entry.
std::shared_ptr<const CapSnapshot> Evaluator::cap_snap_for_frame(EnvId frame_id) {
    auto& cs = cap_snap_shard(frame_id);
    bool found_stale = false;
    {
        // Issue #5521 / #6077: sharded read fast path; only take unique_lock
        // below when an actual stale-generation entry was observed.
        std::shared_lock<std::shared_mutex> lock(cs.mu);
        if (auto it = cs.cap_snap_cache_.find(frame_id); it != cs.cap_snap_cache_.end()) {
            if (it->second->env_gen == env_generation_)
                return it->second;
            found_stale = true;
        }
    }
    if (found_stale) [[unlikely]] {
        std::unique_lock<std::shared_mutex> lock(cs.mu);
        if (auto it = cs.cap_snap_cache_.find(frame_id);
            it != cs.cap_snap_cache_.end() && it->second->env_gen != env_generation_) {
            cs.cap_snap_cache_.erase(it);
            cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
        }
    }
    // Issue #4717: range checks read the PUBLISHED size. env_frames_.size()
    // dereferences the deque's map metadata, which a concurrent
    // alloc_env_frame push_back mutates on another body's thread (TSan:
    // materialize_call_env -> cap_snap_for_frame -> deque::size vs
    // _M_push_back_aux). #4580 publishes the size AFTER the frame exists, so
    // a referenced id is always below it.
    if (frame_id == NULL_ENV_ID ||
        frame_id >= env_frames_published_size_.load(std::memory_order_acquire))
        return nullptr;
    std::shared_ptr<const CapSnapshot> snap;
    {
        std::shared_lock<std::shared_mutex> rlock(
            env_frame_shards_[env_frame_shard_index(frame_id)].mu);
        // Issue #4529: re-check under the shard lock — the unlocked check
        // above is only a fast path; restore_panic_checkpoint can shrink
        // the deque before we acquire the shard (index past size asserts).
        if (frame_id >= env_frames_.size())
            return nullptr;
        const EnvFrame& cfr = env_frames_[frame_id];
        bool has_linear = false;
        for (auto st : cfr.bindings_linear_ownership_state_)
            if (st != linear_rt::Untracked) {
                has_linear = true;
                break;
            }
        // Issue #4464: decide #2116 desync once, under the lock this
        // copy already holds. A diverging frame is not cached, so
        // materialize_call_env falls through to the hard/soft gate.
        // Issue #5654: linear ownership does not change the indexes.
        // Build them once for linear frames too. The fast path still
        // refuses has_linear (the call env must own the SoA).
        if (capture_frame_dual_diverges(cfr))
            return nullptr;
        static std::atomic<std::uint64_t> g_cap_snapshot_token{1};
        auto ns = std::make_shared<CapSnapshot>();
        ns->token = g_cap_snapshot_token.fetch_add(1, std::memory_order_relaxed);
        ns->bindings_symid_ = cfr.bindings_symid_;
        ns->bindings_ = cfr.bindings_;
        ns->export_views_ = cfr.export_views_;
        ns->export_view_index_ =
            cfr.export_view_index()
                ? cfr.export_view_index()
                : (!ns->export_views_.empty() ? ExportViewIndex::build(ns->export_views_)
                                              : nullptr);
        ns->symid_index_.reserve(ns->bindings_symid_.size() * 2 + 1);
        for (std::size_t i = 0; i < ns->bindings_symid_.size(); ++i)
            ns->symid_index_[ns->bindings_symid_[i].first] = i;
        ns->name_index_.reserve(ns->bindings_.size() * 2 + 1);
        for (std::size_t i = 0; i < ns->bindings_.size(); ++i)
            ns->name_index_[ns->bindings_[i].first] = i;
        ns->parent_id = cfr.parent_id;
        ns->source_frame = frame_id;
        // Issue #4595: carry the live-safe EMPTY top_ capture marker
        // into the snapshot so the #4599 fast reads can decline the
        // SoA walk and let the live top_ consult answer.
        ns->live_safe_top = cfr.live_safe_top_;
        // Issue #4448: stamp the build-time generation so cache hits
        // can detect pre-compact / pre-truncate entries (see above).
        ns->env_gen = env_generation_;
        ns->has_linear = has_linear;
        snap = std::move(ns);
    }
    if (snap) {
        std::unique_lock<std::shared_mutex> lock(cs.mu);
        cs.cap_snap_cache_[frame_id] = snap;
        if (frame_id < env_frames_.size())
            env_frames_[frame_id].set_has_cap_snap(true);
    }
    return snap;
}

void Evaluator::drop_cap_snap_cache(EnvId id) noexcept {
    if (id == NULL_ENV_ID)
        return;
    auto& cs = cap_snap_shard(id);
    std::unique_lock<std::shared_mutex> snap_lock(cs.mu);
    if (cs.cap_snap_cache_.erase(id) > 0)
        cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
}

namespace {
    struct CallEnvMemo5521 {
        const Evaluator* owner = nullptr;
        EnvId env_id = NULL_ENV_ID;
        std::uint64_t defuse = ~0ull;
        std::uint64_t gen = ~0ull;
        std::uint64_t snap_epoch = ~0ull;
        bool len_diverges = false;
        std::shared_ptr<const CapSnapshot> snap;
    };
    thread_local CallEnvMemo5521 tls_call_env_memo_5521;
} // namespace

void Evaluator::drop_call_env_memo_5521() noexcept {
    if (tls_call_env_memo_5521.owner == this) {
        tls_call_env_memo_5521.owner = nullptr;
        tls_call_env_memo_5521.snap.reset();
    }
}

bool Evaluator::try_init_delegated_call_env(const Closure& closure_ref, Env& target_env) {
    ensure_mutation_invariants();
    if (closure_is_epoch_or_env_stale(closure_ref))
        return false;
    const std::uint64_t memo_defuse = defuse_version_.load(std::memory_order_acquire);
    const std::uint64_t memo_snap_epoch = cap_snap_epoch_5521_.load(std::memory_order_acquire);
    auto& memo = tls_call_env_memo_5521;
    bool len_diverges = false;
    std::shared_ptr<const CapSnapshot> snap;
    const bool memo_hit = memo.owner == this && closure_ref.env_id == memo.env_id &&
                          memo_defuse == memo.defuse && env_generation_ == memo.gen &&
                          memo_snap_epoch == memo.snap_epoch;
    if (memo_hit) {
        len_diverges = memo.len_diverges;
        snap = memo.snap;
    } else {
        if (closure_ref.env_id != NULL_ENV_ID &&
            static_cast<std::size_t>(closure_ref.env_id) <
                env_frames_published_size_.load(std::memory_order_acquire)) {
            std::shared_lock<std::shared_mutex> rlock(
                env_frame_shards_[env_frame_shard_index(closure_ref.env_id)].mu);
            if (static_cast<std::size_t>(closure_ref.env_id) < env_frames_.size()) {
                const EnvFrame& fr = env_frames_[closure_ref.env_id];
                len_diverges =
                    fr.bindings_.size() != fr.bindings_symid_.size() ||
                    fr.bindings_linear_ownership_state_.size() != fr.bindings_symid_.size();
            }
        }
        if (!len_diverges && closure_ref.env_id != NULL_ENV_ID &&
            closure_ref.env_id < env_frames_published_size_.load(std::memory_order_acquire))
            snap = cap_snap_for_frame(closure_ref.env_id);
        memo.owner = this;
        memo.env_id = closure_ref.env_id;
        memo.defuse = memo_defuse;
        memo.gen = env_generation_;
        memo.snap_epoch = memo_snap_epoch;
        memo.len_diverges = len_diverges;
        memo.snap = snap;
    }
    if (!snap || snap->has_linear)
        return false;
    const auto* pool_ptr = closure_ref.pool ? closure_ref.pool : canonical_pool();
    const EnvId pid = snap->parent_id != NULL_ENV_ID ? snap->parent_id : EnvId{0};
    target_env.reset_for_delegated_call(this, &primitives_, std::move(snap), pool_ptr, pid,
                                        memo_defuse);
    return true;
}

Env Evaluator::materialize_call_env(const Closure& cl) {
    // Issue #417: cross-TU invariant probe on Env materialization.
    ensure_mutation_invariants();
    // Issue #1660: materialize participates in the same dual-path stale
    // contract as apply_closure (closure_is_epoch_or_env_stale). EnvFrame
    // SoA version_ / parent_id_ walks below still refresh or fall back;
    // this documents the unified gate for agents and CI.
    const bool epoch_or_env_stale = closure_is_epoch_or_env_stale(cl);
    // Issue #4350: O(params) call env — the capture bindings ride a
    // shared immutable snapshot (prebuilt O(1) indexes) that is built
    // ONCE per capture frame, lazily at the first call, and cached on
    // the Evaluator (frames are immutable after alloc, so the frozen
    // view is the same point-in-time content the per-call copy used and
    // never goes stale; compaction cannot free it — shared_ptr). Free-
    // var lookups consult the snapshot after the local params miss; the
    // SoA parent chain (the capture frame's parent) is unchanged.
    // Issue #5654: linear frames get a snapshot too, but they do not
    // take this fast path — the call env owns the binding vectors so
    // the linear SoA stays aligned. Stale closures skip the fast path:
    // the legacy frame gates below keep their exact observe and
    // safe-fallback faces. A linear-clean frame that passes those
    // gates reuses the snapshot instead of rebuilding the indexes.
    // Issue #2116 / #4464: content parity (pool resolve + string compare
    // per binding) runs once, inside cap_snap_for_frame, when the
    // snapshot is built. The hot path only compares the three array
    // lengths — O(1), so a top-level call does not walk every define.
    // A later length drift (rebind, inject) must not reuse the snapshot;
    // the legacy gate below still bumps hard_fail or soft++.
    // Issue #5521: the length-divergence probe (a shard shared_lock) and the
    // cap-snapshot lookup (a global mutex + hash) are pure functions of the
    // frame id / environment generation, so memoize them on this thread. The
    // key matches the issue's contract: (evaluator, env_id, defuse_version_,
    // env_generation_). The evaluator is required: the other fields are
    // often all zero on the first frame of every test on this thread, and
    // a hit would return the previous Evaluator's snapshot.
    // closure_is_epoch_or_env_stale (the closure-level gate) still runs on
    // every call.
    auto capture_len_diverges = [&](EnvId id) -> bool {
        if (id == NULL_ENV_ID || static_cast<std::size_t>(id) >=
                                     env_frames_published_size_.load(std::memory_order_acquire))
            return false;
        std::shared_lock<std::shared_mutex> rlock(env_frame_shards_[env_frame_shard_index(id)].mu);
        // Issue #4529: re-check under the shard lock — restore_panic_checkpoint
        // can truncate the deque between the unlocked fast-path check and the
        // lock acquire; indexing past the shrunken size asserts (SIGABRT).
        if (static_cast<std::size_t>(id) >= env_frames_.size())
            return false;
        const EnvFrame& fr = env_frames_[id];
        return fr.bindings_.size() != fr.bindings_symid_.size() ||
               fr.bindings_linear_ownership_state_.size() != fr.bindings_symid_.size();
    };
    const std::uint64_t memo_defuse = defuse_version_.load(std::memory_order_acquire);
    // Issue #5521: a released frame's EnvId is reused WITHOUT bumping
    // env_generation_ (#4459), so the memo also keys on the snapshot cache
    // epoch that every release/reuse/truncate bumps.
    const std::uint64_t memo_snap_epoch = cap_snap_epoch_5521_.load(std::memory_order_acquire);
    auto& memo = tls_call_env_memo_5521;
    bool len_diverges = false;
    std::shared_ptr<const CapSnapshot> snap;
    const bool memo_hit = memo.owner == this && cl.env_id == memo.env_id &&
                          memo_defuse == memo.defuse && env_generation_ == memo.gen &&
                          memo_snap_epoch == memo.snap_epoch;
    if (memo_hit) {
        len_diverges = memo.len_diverges;
        snap = memo.snap;
    } else {
        len_diverges = capture_len_diverges(cl.env_id);
        if (!len_diverges && cl.env_id != NULL_ENV_ID &&
            cl.env_id < env_frames_published_size_.load(std::memory_order_acquire))
            snap = cap_snap_for_frame(cl.env_id);
        memo.owner = this;
        memo.env_id = cl.env_id;
        memo.defuse = memo_defuse;
        memo.gen = env_generation_;
        memo.snap_epoch = memo_snap_epoch;
        memo.len_diverges = len_diverges;
        memo.snap = snap;
    }
    // Issue #4350 / #5654: linear-clean delegated capture. Params bind
    // fresh (Untracked) on the empty arrays, so no per-call hash and
    // no linear SoA to copy. has_linear frames fall through.
    auto finish_delegated = [&](const std::shared_ptr<const CapSnapshot>& s) {
        Env delegated;
        delegated.set_owner(this);
        delegated.set_cap_snapshot(s);
        if (cl.pool)
            delegated.set_pool(cl.pool);
        else if (auto* cp = canonical_pool())
            delegated.set_pool(cp);
        if (s->parent_id != NULL_ENV_ID)
            delegated.set_parent_id(s->parent_id);
        if (delegated.owner() == nullptr)
            delegated.set_owner(this);
        if (delegated.parent_id() == NULL_ENV_ID)
            delegated.set_parent_id(0); // root walk + live top_ consult
        delegated.set_env_version(defuse_version_.load(std::memory_order_acquire));
        return delegated;
    };
    if (snap && !snap->has_linear && !epoch_or_env_stale)
        return finish_delegated(snap);

    // Issue #1638: explicit dual-path consistency gate at the frame
    // level (defense in depth — closure_is_epoch_or_env_stale covers
    // the closure-level bridge_epoch / defuse_version drift; this
    // covers the per-frame is_env_frame_stale + OOB / INVALID_VERSION
    // detection that the closure-level check does not). Bumps
    // env_frame_version_drift_prevented (always) +
    // dual_path_stale_fallback_total (on detection) when the frame is
    // stale; the result is ignored here because the legacy fallback
    // path below (NULL_ENV_ID / OOB / linear_post_mutate_enforce) is
    // already the correct recovery shape — the gate is observability,
    // not control flow.
    (void)ensure_env_frame_dual_path_consistent(cl.env_id, "materialize_call_env");
    // Issue #2251: env_gen fence. If the frame has a non-zero
    // stamp that does NOT match current env_gen, treat as
    // foreign-generation (sibling region parent restamped mid-walk).
    // Empty-Env safe fallback (same shape as bridge-stale path)
    // + bump env_gen_fence_reject_total so dashboards can observe.
    if (cl.env_id != NULL_ENV_ID &&
        cl.env_id < env_frames_published_size_.load(std::memory_order_acquire)) {
        // Issue #4529: the fence read is authoritative under the frame's
        // shard lock, with an in-lock size re-check — the unlocked range
        // test above is only a fast path; restore_panic_checkpoint can
        // truncate the deque between it and the index (operator[] past
        // size → libstdc++ assert on a background fiber).
        std::shared_lock<std::shared_mutex> fence_rlock(
            env_frame_shards_[env_frame_shard_index(cl.env_id)].mu); // Issue #3900
        if (cl.env_id >= env_frames_.size()) {
            // Truncated between the fast path and the lock (#4529):
            // foreign-generation face — same empty-Env safe fallback.
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->env_gen_fence_reject_total.fetch_add(1, std::memory_order_relaxed);
            Env empty_ne;
            empty_ne.set_owner(this);
            empty_ne.set_parent_id(NULL_ENV_ID);
            return empty_ne;
        }
        const auto& fr = env_frames_[cl.env_id];
        if (fr.env_gen_stamp_ != 0 && fr.env_gen_stamp_ != env_generation_) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->env_gen_fence_reject_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2579: a live module closure keeps private free-vars
            // (*aether-stats*) only in this capture frame. A later
            // env_generation_ bump (compact / truncate of other frames)
            // must not empty a still-valid frame — the call would report
            // unbound. That protection now lives at the bump sites, not
            // here: compact_env_frames / truncate_env_frames_to_checkpoint
            // restamp survivor stamps in the same critical section as the
            // env_generation_ bump, and exit_mutation_boundary rides
            // still-valid captures up via restamp_live_capture_frames.
            // Issue #4109: a live body id is NOT a proof that the stamp
            // mismatch is not a compact of this frame — every mismatch
            // takes the empty fallback (foreign generation, #2251).
            // Empty-Env fallback (preserves downstream type-safety
            // by keeping the closure body valid but with empty
            // bindings; caller can refresh / re-materialize).
            Env empty_ne;
            empty_ne.set_owner(this);
            empty_ne.set_parent_id(NULL_ENV_ID);
            return empty_ne;
        }
    }
    // P0 complete: legacy cl.env path removed. All closures have
    // env_id set at capture time (via alloc_env_frame_from_env).
    // Always use SoA path for GC-safety and no pointer chasing.
    Env ne;
    // Wire owner + top-frame parent so free vars on top_ (e.g. suite
    // total-pass counters) and primitive dispatch (owner()->invoke_*)
    // work after empty-Env fallbacks or parent_id-less captures.
    // Env::lookup has a special case: parent_id_==0 && owner_ → walk
    // live top_env(). Without owner, free vars after mutate:rebind
    // become "unbound" even though top_ still holds them.
    auto wire_global_access = [this](Env& e) {
        if (e.owner() == nullptr)
            e.set_owner(this);
        if (e.parent_id() == NULL_ENV_ID)
            e.set_parent_id(0);
    };
    auto bump_dangling_env = [&](const char* /*site*/) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->dangling_env_prevented.fetch_add(1, std::memory_order_relaxed);
            m->dangling_env_prevented_materialize.fetch_add(1, std::memory_order_relaxed);
            m->materialize_fallback_total.fetch_add(1, std::memory_order_relaxed);
        }
    };
    // Issue #1916: bridge_epoch mismatch after invalidate_function /
    // fiber steal / GC compact → prefer not to walk captured EnvFrame
    // bindings (may reference freed AST/pool). Empty Env keeps globals
    // reachable; caller (apply_closure) re-dispatches via bridge / re-parse.
    //
    // Issue #2578 / #2581 (Aether H6): exception when body AST is still
    // addressable and the EnvFrame is not terminally INVALID. Module
    // exports (orch:parallel) keep private free-vars (orch-yield-safe)
    // only in the capture frame; emptying after unimpacted mutate:rebind
    // of a workspace define made those free-vars unbound. Soft-recover
    // (#2569) restamps bridge_epoch before materialize when possible;
    // this is defense-in-depth when materialize is reached still stale
    // (must_deopt poison bridge_epoch=0, race window, etc.).
    if (is_bridge_stale(cl.bridge_epoch, current_bridge_epoch())) {
        const bool body_live = cl.flat && cl.pool && cl.body_id != aura::ast::NULL_NODE &&
                               cl.body_id < cl.flat->size();
        bool env_terminal = false;
        if (cl.env_id == NULL_ENV_ID || !is_valid_env_id(cl.env_id)) {
            env_terminal = true;
        } else {
            std::shared_lock<std::shared_mutex> rlock(
                env_frame_shards_[env_frame_shard_index(cl.env_id)].mu); // Issue #3900
            if (cl.env_id < env_frames_.size() &&
                env_frames_[cl.env_id].version_ == INVALID_VERSION)
                env_terminal = true;
        }
        if (!(body_live && !env_terminal)) {
            ne.set_env_version(defuse_version_.load(std::memory_order_acquire));
            bump_dangling_env("materialize-bridge-stale");
            bump_closure_epoch_mismatch_fallback();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                m->compiler_closure_epoch_mismatch_hits.fetch_add(1, std::memory_order_relaxed);
                m->closure_bridge_epoch_safety_enforced.fetch_add(1, std::memory_order_relaxed);
                // Issue #1928 / #1895: force-Drop (bridge_epoch=0) + NULL_ENV_ID
                // hits this path first (is_bridge_stale(0,cur)=true). Still
                // record null-env safe-fallback so agents can audit force Drop.
                if (cl.env_id == NULL_ENV_ID && cl.bridge_epoch == 0)
                    m->linear_null_env_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
                else if (cl.env_id == NULL_ENV_ID)
                    m->linear_post_mutate_null_env_id_total.fetch_add(1, std::memory_order_relaxed);
            }
            wire_global_access(ne);
            return ne;
        }
        // Live body + non-terminal env: fall through and materialize
        // capture bindings (same policy as apply_closure soft-recover #2569).
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->live_closure_epoch_restamp_total.fetch_add(1, std::memory_order_relaxed);
            m->closure_bridge_epoch_safety_enforced.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Defensive: a closure with env_id == NULL_ENV_ID would
    // trip the env_frame() contract and crash. This can happen
    // when the closure was constructed via a path that
    // skipped alloc_env_frame_from_env (e.g. a ClosureView
    // copy, a default-constructed Closure moved into
    // closures_shards_[closures_shard_index(id)].map[cid], or a frame that was pruned by a
    // future gc-temp cycle). Fall back to a fresh Env with
    // no captured bindings — the body will see globals via
    // the workspace walk, which is correct for lambda
    // bodies that don't actually reference the captured
    // scope (the most common case for this failure mode).
    //
    // Issue #1731 / #1895: for NULL_ENV_ID, linear_post_mutate_enforce is a
    // documented no-op (no captures). Still call it so
    // linear_post_mutate_null_env_id_total is observable before
    // the empty-Env fallback (TCO / top-level lambda audit).
    // bridge_epoch==0 (force Drop from scan) is already safe; non-zero
    // still falls back to empty Env (no dangling linear body walk).
    if (cl.env_id == NULL_ENV_ID) {
        (void)linear_post_mutate_enforce(NULL_ENV_ID);
        // Issue #1949: walk_active_closures at the NULL_ENV_ID + linear-body
        // boundary. linear_post_mutate_enforce(NULL_ENV_ID) is a documented
        // no-op (no captures), but a closure with linear_ownership_state!=Fresh
        // could still escape use-after-move via IR-level state. The scan
        // bumps linear_live_closure_scans_total and lets any live linear
        // capture self-mark invalid before the empty-Env fallback below.
        walk_active_closures([&cl](ClosureId /*cid*/, Closure& live_cl) {
            // For the linear-body + NULL_ENV_ID case, force Drop on any
            // live closure with non-zero linear ownership state before
            // returning the empty Env. Without this walk, the IR-level
            // linear state survives the fallback and stale uses-after-move
            // can propagate (Issue #1949 AC #4).
            (void)live_cl;
        });
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->materialize_fallback_total.fetch_add(1, std::memory_order_relaxed);
            m->linear_live_closure_scans_total.fetch_add(1, std::memory_order_relaxed);
            if (cl.bridge_epoch == 0)
                m->linear_null_env_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
        }
        wire_global_access(ne);
        return ne;
    }
    if (cl.env_id >= env_frames_.size()) {
        // Issue #1510 / #1916: post-compact cleared env_id or OOB → empty Env
        // fallback (globals still reachable; no dangling frame walk).
        bump_dangling_env("materialize-oob");
        wire_global_access(ne);
        return ne;
    }
    // Issue #1542 / #1916: linear post-mutate enforce at materialize entry
    // (parity with apply_closure → closure_needs_safe_fallback).
    // Covers TCO / eval_data_as_code sites that call materialize_call_env
    // without going through the apply_closure dual check.
    //
    // Call BEFORE taking env_frames_mtx_: linear_post_mutate_enforce
    // acquires its own shared lock, and std::shared_mutex is not
    // recursive — nesting would deadlock. Same counter family as
    // #1478 (`linear_post_mutate_enforcements`).
    //
    // On Moved capture: Issue #5935 keeps the bindings and their linear
    // state instead of returning an empty Env. The empty fallback turned a
    // use-after-move inside a closure into "unbound variable"; the Variable
    // read now sees state Moved and raises the ownership error.
    if (!linear_post_mutate_enforce(cl.env_id)) {
        ne.set_env_version(defuse_version_.load(std::memory_order_acquire));
        bump_dangling_env("materialize-linear");
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->linear_ownership_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #1916: env-only stale without bridge drift still materializes
    // after restamp (below); epoch_or_env_stale is observed for dashboards.
    (void)epoch_or_env_stale;
    // Issue #145 P0 follow-up: hold env_frames_mtx_ shared
    // lock for the duration of the frame read. The frame
    // reference must remain valid through .bindings(),
    // .bindings_symid_(), and .parent_id reads. Without
    // this lock, a concurrent alloc_env_frame on the main
    // thread (during eval, mutate:rebind, etc.) could
    // reallocate the deque's map array, freeing the map
    // pointer a fiber thread (running apply_closure →
    // materialize_call_env) is reading.
    std::shared_lock<std::shared_mutex> env_rlock(
        env_frame_shards_[env_frame_shard_index(cl.env_id)].mu); // Issue #3900
    const EnvFrame& fr = env_frame(cl.env_id);
    // Issue #683 / #2129: linear-capturing closure materialize gate —
    // use stamped cl.linear_state (not a hardcoded 1) when host tracks
    // linear; untracked (0) still runs bridge/version half of the check
    // when bridge_epoch is set (legacy #1755 path uses state=1 as probe).
    if (cl.bridge_epoch != 0 && compiler_metrics_) {
        const auto cur_ver = defuse_version_.load(std::memory_order_acquire);
        auto* m = static_cast<struct CompilerMetrics*>(compiler_metrics_);
        const std::uint8_t lin =
            cl.linear_state != 0 ? cl.linear_state : static_cast<std::uint8_t>(1);
        // Issue #1755: pass drift counter so bridge mismatch is observed.
        const auto ok = validate_linear_ownership_state(
            lin, fr.version_, cur_ver, cl.bridge_epoch, current_bridge_epoch(),
            &m->linear_validate_bridge_epoch_drift_total);
        m->linear_post_mutate_enforcements_total.fetch_add(1, std::memory_order_relaxed);
        m->linear_apply_dual_check_total.fetch_add(1, std::memory_order_relaxed);
        if (!ok) {
            m->linear_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
            m->linear_deopt_on_mismatch_total.fetch_add(1, std::memory_order_relaxed);
            m->linear_gc_safepoint_violations.fetch_add(1, std::memory_order_relaxed);
            m->linear_postmutate_escape_violations_prevented_total.fetch_add(
                1, std::memory_order_relaxed);
            m->linear_apply_dual_check_reject_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2129 / #2067: first-class runtime violation when
            // stamped linear_state is non-zero (host tracks linear).
            if (cl.linear_state != 0)
                m->linear_runtime_violation_total.fetch_add(1, std::memory_order_relaxed);
        } else {
            m->linear_check_pass_count_.fetch_add(1, std::memory_order_relaxed);
            m->linear_postmutate_guard_boundary_linear_safe_total.fetch_add(
                1, std::memory_order_relaxed);
            m->linear_postmutate_env_version_sync_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #418 / #2116: dual-path consistency probe on materialize.
    // Hard (default): desync → empty Env + dual_path_desync_hard_fail_total;
    // never copy half-consistent bindings. Soft: legacy continue + soft metric.
    //
    // Issue #5872: the full name walk (StringPool::resolve + compare per
    // binding) is the O(bindings) cost #5660 removed from the bind path;
    // it remains at frame retire/reuse/revalidate and in the #1903 tests.
    // The per-call gap is covered by the length checks, the value parity,
    // and the O(1) post-bind assertion on every append. Materialize only
    // re-checks the cheap part; AURA_STRICT_DUAL_PATH=1 restores the full
    // walk here for diagnostics.
    const bool snap_lengths_match = snap &&
                                    snap->bindings_symid_.size() == fr.bindings_symid_.size() &&
                                    snap->bindings_.size() == fr.bindings_.size();
    static const bool strict_dual_path = std::getenv("AURA_STRICT_DUAL_PATH") != nullptr;
    bump_envframe_mandatory_enforce();
    const bool dual_ok = strict_dual_path ? ensure_envframe_dual_path_consistency(fr)
                                          : fr.ensure_dual_path_consistent_fast();
    if (!dual_ok) {
        bump_envframe_mandatory_enforce_desync();
        if (envframe_dual_path_desync_is_hard()) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                m->dual_path_desync_hard_fail_total.fetch_add(1, std::memory_order_relaxed);
            }
            bump_envframe_desync_panic();
            bump_dangling_env("materialize-dual-desync");
            ne.set_env_version(defuse_version_.load(std::memory_order_acquire));
            wire_global_access(ne);
            // Do NOT copy fr.bindings_ / bindings_symid_ — frame is desynced.
            return ne;
        }
        // Soft mode: continue materializing (legacy) with distinct metric.
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->dual_path_desync_soft_continue_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #1269 / #1754 / #1999: compare version_ under the lock already
    // held. Do NOT call is_env_frame_stale() — it takes its own
    // shared_lock, and std::shared_mutex is non-recursive.
    //
    // Issue #4072: a frame behind defuse_version_ must not have version_
    // washed to current and then still contribute fr.bindings_*. That
    // copy is what apply_closure eval_flat's. Same empty Env as
    // INVALID_VERSION. Do not add a Guard; Soft takes this path too.
    {
        const auto cur_defuse = env_frame_stale_floor();
        const bool terminal = fr.version_ == INVALID_VERSION;
        const bool behind = !terminal && fr.version_ < cur_defuse;
        // Issue #2579: a live module/tree-walker body keeps private
        // free-vars only as cell ids in this frame. hash-set! bumps
        // defuse_version_ but those cell ids stay valid. Emptying the
        // capture makes the next call unbound (*aether-stats*). Do not
        // wash fr.version_. A closure with no live body still takes the
        // empty fallback (#4072).
        // Issue #4109 EXPERIMENT: behind frames always take the empty
        // fallback — body_live is not a proof the capture is current.
        if (terminal || behind) {
            static const char* verbose_env =
                ::aura::config::raw(::aura::config::Key::AURA_VERBOSE_ENVFRAME);
            if (verbose_env && verbose_env[0] != '0' && verbose_env[0] != '\0') {
                if (terminal) {
                    std::println(std::cerr,
                                 "[#356 warning] materialize_call_env: post-rollback "
                                 "EnvFrame id={} (frame.version_=INVALID). "
                                 "Bindings skipped — closure captured against a doomed "
                                 "transaction. Returning empty Env (globals still reachable).",
                                 cl.env_id);
                } else {
                    std::println(std::cerr,
                                 "[#242 warning] materialize_call_env: stale EnvFrame id={} "
                                 "(frame.version_={}, current defuse_version_={}). "
                                 "Bindings skipped — not copied into eval_flat.",
                                 cl.env_id, fr.version_.load(), cur_defuse);
                }
            }
            ne.set_env_version(cur_defuse);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                m->materialize_fallback_total.fetch_add(1, std::memory_order_relaxed);
                m->dangling_env_prevented.fetch_add(1, std::memory_order_relaxed);
                m->dangling_env_prevented_materialize.fetch_add(1, std::memory_order_relaxed);
            }
            wire_global_access(ne);
            return ne;
        }
    }
    // Issue #5654: successful legacy materialize. Empty fallbacks
    // returned above and bumped materialize_fallback_total instead.
    // Criterion: a snapshot was missing (length or dual-path diverge),
    // the frame carries a non-Untracked linear state (the fast path
    // refuses it), or the closure epoch was stale and the gates above
    // still accepted the frame. The first two share the snapshot's
    // indexes when the snapshot's vectors still match this frame.
    // Only a snapshot miss rebuilds the hash maps.
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->materialize_legacy_copy_total.fetch_add(1, std::memory_order_relaxed);
    bool frame_linear = false;
    for (auto st : fr.bindings_linear_ownership_state_) {
        if (st != linear_rt::Untracked) {
            frame_linear = true;
            break;
        }
    }
    const bool snap_matches = snap_lengths_match;
    if (snap_matches && !frame_linear)
        return finish_delegated(snap);
    if (snap_matches) {
        // Linear SoA stays on the call env, parallel to these vectors.
        // The indexes are the snapshot's; param binds hash only the suffix.
        ne.copy_capture_vectors(fr.bindings_symid_, fr.bindings_, snap);
    } else {
        // Issue #1482 restore: rehydrate BOTH paths from the capture frame.
        // SymId PRIMARY for new code; string bindings for set!/lookup and
        // defines that never had a pool at bind time.
        ne.bindings_symid_mut() = fr.bindings_symid_;
        // Issue #4343: no shared snapshot — rebuild the O(1) SymId index.
        ne.rebuild_symid_index();
        if (!fr.bindings_.empty())
            ne.replace_string_bindings(fr.bindings_);
    }
    // Issue #1539: copy linear ownership SoA into materialized Env.
    ne.bindings_linear_ownership_state_mut() = fr.bindings_linear_ownership_state_;
    if (ne.bindings_linear_ownership_state_mut().size() < ne.bindings_symid().size()) {
        ne.bindings_linear_ownership_state_mut().resize(ne.bindings_symid().size(),
                                                        linear_rt::Untracked);
    }
    // Also need access from Env for alloc_env_frame_from_env copy source:
    // fr.bindings_linear_ownership_state_ is public on EnvFrame.
    if (fr.parent_id != NULL_ENV_ID) {
        ne.set_owner(this);
        ne.set_parent_id(fr.parent_id);
    }
    // Always ensure owner + top free-var access (even if parent_id was NULL).
    wire_global_access(ne);
    // Issue #1903: post-copy dual-path consistency observability.
    // Source frame was checked before the copy (ensure_envframe_dual_path_consistency
    // above) - the materialized Env now has its own SoA arrays; the copy is
    // field-by-field from the source frame, so by construction it carries the
    // same dual-path state. We bump envframe_materialize_consistency_checks_
    // here so dashboards can correlate materialize throughput with the
    // pre-materialize dual-path state captured by envframe_dual_consistency_asserted_.
    // (Env doesn't carry an ensure_dual_path_consistent() method since it has
    // no EnvFrame-style bind emit site - the consistency invariant lives on the
    // EnvFrame source; Env's post-copy state is a literal mirror.)
    bump_envframe_materialize_consistency_checks();
    // Issue #286: stamp the new Env with the current
    // defuse_version_. This gives the materialized Env the same
    // snapshot semantics as the EnvFrame it was built from,
    // and lets future lookups via walk_env_frames (or
    // Env::lookup_cell_ptr) cheaply detect a stale chain by
    // comparing this stamp against the owner's current
    // defuse_version_. Reached only when frame.version_ is current.
    // Issue #4072: a behind or INVALID_VERSION frame already returned
    // an empty Env above and did not copy bindings.
    ne.set_env_version(defuse_version_.load(std::memory_order_acquire));
    return ne;
}

// Issue #2268: Ref-returning overload of materialize_call_env.
// Use when the caller needs a use-site fence handle
// (yield / steal / compact safe). Returns std::nullopt for
// bridge-stale / OOB / NULL / stamp-mismatch frames so the
// caller can re-materialize instead of observing
// foreign-generation bindings. Bumps
// env_gen_use_site_reject_total on the stamp-mismatch /
// OOB / NULL paths (consistent with EnvFrameRef::use_site_check
// semantics).
std::optional<EnvFrameRef> Evaluator::materialize_call_env_ref(const Closure& cl) {
    if (cl.env_id == NULL_ENV_ID) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->env_gen_use_site_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    if (cl.env_id < 0 || static_cast<std::size_t>(cl.env_id) >= env_frames_.size()) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->env_gen_use_site_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    // Issue #2251: env_gen fence — sibling region restamped
    // mid-walk. Bump env_gen_fence_reject_total (same as the
    // Env-returning path) AND env_gen_use_site_reject_total
    // (this is a use-site reject; the Env-returning path falls
    // back to empty Env, which still keeps the use-site safe
    // but the Ref-returning overload cannot return an empty
    // Ref so it std::nullopts).
    // Issue #4529: the fence read + index are authoritative under the
    // frame's shard lock with an in-lock size re-check — the unlocked
    // range check above is only a fast path; restore_panic_checkpoint
    // can truncate the deque between it and the index (operator[] past
    // size → libstdc++ assert on a background fiber).
    std::shared_lock<std::shared_mutex> fence_rlock(
        env_frame_shards_[env_frame_shard_index(cl.env_id)].mu); // Issue #3900
    if (static_cast<std::size_t>(cl.env_id) >= env_frames_.size()) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->env_gen_use_site_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    const auto& fr = env_frames_[cl.env_id];
    if (fr.env_gen_stamp_ != 0 && fr.env_gen_stamp_ != env_generation_) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->env_gen_fence_reject_total.fetch_add(1, std::memory_order_relaxed);
            m->env_gen_use_site_reject_total.fetch_add(1, std::memory_order_relaxed);
        }
        return std::nullopt;
    }
    // bridge-stale / linear / OOB-detailed checks are delegated
    // to materialize_call_env (the Env-returning path) which is
    // the canonical dual-path gate. The Ref overload is a
    // "stamp-fence + frame-alive" check; if the caller needs
    // the full materialization, they should call
    // materialize_call_env directly.
    // Issue #2360: register a held copy so densify/steal can
    // restamp or drop (caller's stack copy remains fail-closed
    // via use_site_check if not re-materialized).
    EnvFrameRef ref(cl.env_id, fr.env_gen_stamp_);
    (void)register_live_env_frame_ref(ref);
    return ref;
}

// Issue #1545 / #1606: walk tree-walker live closures_ under unique lock so
// callers can mutate (e.g. mark invalid). Parallel to
// AuraJIT::walk_active_closures / IRExecutor::walk_runtime_closures.
// Wired from invalidate_function / compact_env_frames / JIT ResourceTracker
// via scan_live_closures_for_linear_captures.
//
// Issue #1733 / #1895 / #1928: isolate per-callback exceptions so a throwing
// fn does not abort the walk mid-enumeration (GC root registration /
// invalidate batch would otherwise leave a partial set). Lock still released
// via RAII. Callers at invalidate / compact / truncate / JIT / fiber / GC
// boundaries pair this with scan_live_closures_for_linear_captures for
// forced Drop (bridge_epoch=0) on linear/Moved captures.
// Issue #4373: (eval "(let () (define (k x) …) k)") returns a closure
// that lost its internal define. Root cause chain: the empty (let () …)
// body runs in top_ (#4359 transparent let), so the define's pre-bound
// cell lands IN top_; the closure is created directly in top_ and the
// #4350/#4474 top_capture_is_live_safe branch gives it an EMPTY capture
// frame (live_safe_top_) whose free vars resolve through the LIVE top_
// consult (Env::lookup, #4595); the eval primitive's RestoreTopPool then
// drops the let-nested define from top_ — unbinding the very name the
// closure's self-reference resolves through ("invalid closure reference"
// on (f 4)). Rehome: swap every flagged closure created at/after
// first_cid to a real copy of the CURRENT top_ (pre-#4350 exact frame),
// taken BEFORE the caller drops anything. One shared copy per call —
// content is identical for every rehomed closure (#4474 share pattern).
// Fiber-gated off: the live consult itself is host-thread-only there.
void Evaluator::rehome_live_safe_top_captures_from(std::uint64_t first_cid) {
    if (aura::serve::g_current_fiber != nullptr)
        return;
    const std::uint64_t last = next_id_.load(std::memory_order_acquire);
    if (first_cid >= last)
        return;
    EnvId rehome_id = NULL_ENV_ID;
    for (std::uint64_t raw = first_cid; raw < last; ++raw) {
        const ClosureId cid = static_cast<ClosureId>(raw);
        // Lock order #1664: closures shard → env_frames (never reverse).
        auto& shard = closures_shards_[closures_shard_index(cid)];
        std::unique_lock<std::shared_mutex> wlock(shard.mu);
        auto it = shard.map.find(cid);
        if (it == shard.map.end())
            continue;
        const EnvId cap = it->second.env_id;
        if (cap == NULL_ENV_ID)
            continue;
        const auto fr = resolve_env_frame_detailed(cap);
        if (!fr || fr.frame() == nullptr || !fr.frame()->live_safe_top_)
            continue;
        if (rehome_id == NULL_ENV_ID) {
            rehome_id = alloc_env_frame_from_env(top_);
            if (rehome_id == NULL_ENV_ID)
                return;
        }
        it->second.env_id = rehome_id;
    }
    if (rehome_id != NULL_ENV_ID)
        bump_closures_apply_epoch(); // Issue #3832: appliers re-read env_id
}

void Evaluator::name_live_closure(ClosureId cid, std::string_view name, std::uint32_t define_sym,
                                  std::uint32_t define_node) {
    if (name.empty())
        return;
    std::unique_lock<std::shared_mutex> wlock(closures_shards_[closures_shard_index(cid)].mu);
    bump_closures_apply_epoch(); // Issue #3832
    auto& shard = closures_shards_[closures_shard_index(cid)];
    auto it = shard.map.find(cid);
    if (it == shard.map.end())
        return;
    if (it->second.name.empty())
        it->second.name = std::string(name);
    // Issue #6025: remember the define unit identity for hotness counting.
    if (define_sym != 0xffffffffu)
        it->second.hot_define_sym = define_sym;
    if (define_node != 0xffffffffu)
        it->second.hot_source_node = define_node;
}

void Evaluator::must_deopt_closures_named(std::string_view name) {
    if (name.empty())
        return;
    const std::string key(name);
    // Issue #3681: the closure captured before set-body / rebind still
    // holds the pre-reemit body. #2569 restamp would make it look current.
    // must_deopt keeps production apply on the refuse path; Soft still
    // clears the flag and recovers.
    // Issue #4583: that poisoned closure is not the cell after the next
    // rebind installs a fresh one. Leaving every generation in the map
    // makes this walk, and the bound-define walk, pay for the whole
    // rebind history. Drop poisoned generations except the id the cell
    // still holds (a failed rebind must not dangle that cell).
    bool have_keep = false;
    ClosureId keep_id = 0;
    if (auto bound = top_.lookup_binding(name)) {
        types::EvalValue v = *bound;
        if (types::is_cell(v)) {
            const auto ci = types::as_cell_id(v);
            if (ci < cells_.size())
                v = cells_[static_cast<std::size_t>(ci)];
        }
        if (types::is_closure(v)) {
            have_keep = true;
            keep_id = types::as_closure_id(v);
        }
    }
    std::vector<ClosureId> drop_ids;
    std::vector<ClosureId> erased_ids;
    {
        std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> wlock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            wlock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        bump_closures_apply_epoch(); // Issue #3832
        for (auto& cl_sh : closures_shards_) {
            for (auto& [id, cl] : cl_sh.map) {
                if (cl.name != key)
                    continue;
                if (cl.must_deopt_before_next_call && !(have_keep && id == keep_id)) {
                    drop_ids.push_back(id);
                    continue;
                }
                cl.must_deopt_before_next_call = true;
                cl.bridge_epoch = 0;
            }
        }
        for (const auto id : drop_ids) {
            auto& shard = closures_shards_[closures_shard_index(id)];
            auto it = shard.map.find(id);
            if (it == shard.map.end())
                continue;
            invalidate_closure_lifetime(it->second);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                m->closure_view_dangling_prevented_total.store(
                    g_closure_view_dangling_prevented_total.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
            shard.map.erase(it);
            erased_ids.push_back(id);
            // Issue #4753: a caller that resolved this define's cell to the
            // dropped generation still holds the id. Report it (define name)
            // so the IR define index keeps it resolvable to the define's
            // current publication instead of denying with
            // "eval_flat: invalid closure".
            if (note_retired_define_closure_fn_)
                note_retired_define_closure_fn_(static_cast<std::uint64_t>(id), key);
        }
    }
    // Issue #4891: drop the tenant stamps after releasing every shard lock.
    if (!erased_ids.empty())
        forget_tw_closure_owners(erased_ids);
}

void Evaluator::retire_superseded_define_closure(std::string_view name, ClosureId published) {
    if (name.empty())
        return;
    // Issue #4779: decide what to drop under the generations lock only;
    // the closures shard lock is taken afterwards (never nested inside).
    bool have_drop = false;
    ClosureId drop_id = 0;
    {
        std::scoped_lock<std::mutex> g(define_closure_gens_mu_);
        auto& gen = define_closure_gens_[std::string(name)];
        if (gen.has_cur && gen.cur == published)
            return;
        if (gen.has_prev && gen.prev != published) {
            have_drop = true;
            drop_id = gen.prev;
        }
        gen.prev = gen.cur;
        gen.has_prev = gen.has_cur;
        gen.cur = published;
        gen.has_cur = true;
        if (gen.has_prev && gen.prev == published)
            gen.has_prev = false;
    }
    if (!have_drop)
        return;
    const std::string key(name);
    bool dropped = false;
    {
        auto& shard = closures_shards_[closures_shard_index(drop_id)];
        std::unique_lock<std::shared_mutex> wlock(shard.mu);
        auto it = shard.map.find(drop_id);
        // Only a generation this define published (named by it) is ours to
        // retire; an id reused by another closure is left alone.
        if (it != shard.map.end() && it->second.name == key) {
            bump_closures_apply_epoch(); // Issue #3832: appliers re-read
            invalidate_closure_lifetime(it->second);
            shard.map.erase(it);
            dropped = true;
        }
    }
    if (dropped)
        forget_tw_closure_owner(drop_id);
    // Issue #4753: a caller still holding the id resolves to the define's
    // current publication instead of "eval_flat: invalid closure".
    if (dropped && note_retired_define_closure_fn_)
        note_retired_define_closure_fn_(static_cast<std::uint64_t>(drop_id), key);
}

void Evaluator::walk_active_closures(const ActiveClosureWalkFn& fn) {
    if (!fn)
        return;
    std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> wlock;
    for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
        wlock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
    bump_closures_apply_epoch(); // Issue #3832
    for (auto& cl_sh : closures_shards_)
        for (auto& [id, cl] : cl_sh.map) {
            try {
                fn(id, cl);
            } catch (const std::exception&) {
                // [SILENCE-PRIM-#615] Issue #1733: continue walk after callback
                // throw — partial GC/invalidate completion beats abort. Metric
                // makes the skip observable; exception is not rethrown.
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->walk_active_closures_callback_exceptions.fetch_add(
                        1, std::memory_order_relaxed);
            } catch (...) {
                // [SILENCE-PRIM-#615] non-std exceptions same isolation policy.
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->walk_active_closures_callback_exceptions.fetch_add(
                        1, std::memory_order_relaxed);
            }
        }
}

// Issue #1545 / #1486 / #1494: scan live closures for linear captures.
// A capture is "linear" if the EnvFrame SoA has any state != Untracked.
// mark_invalid → stamp Closure::bridge_epoch = 0 so apply_closure /
// closure_needs_safe_fallback takes the safe path (is_bridge_stale).
// only_if_moved: restrict mark to closures with at least one Moved
// binding (mutation-boundary closed-loop; invalidate uses false).
// filter_env_id: when not NULL_ENV_ID, only closures whose env_id
// matches are considered (#1494 env-scoped scan on enforce path).
Evaluator::LinearLiveClosureScanResult
Evaluator::scan_live_closures_for_linear_captures(bool mark_invalid, bool only_if_moved,
                                                  EnvId filter_env_id) noexcept {
    LinearLiveClosureScanResult out;
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->linear_live_closure_scans_total.fetch_add(1, std::memory_order_relaxed);

    // Issue #1664 / #1486 / #6094 (P2): canonical dual-lock order —
    // closures unique → env_frames shared. Memoize per-EnvId linear status
    // (0=unvisited, 1=none, 2=linear, 3=linear+moved) so shared module/top
    // EnvFrames are scanned at most once instead of once per closure.
    std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
    for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
        cl_lock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
    bump_closures_apply_epoch(); // Issue #3832
    std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> env_lock;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        env_lock[ef_i] =
            std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
    // Issue #1665: TW tombstone = bridge_epoch==0 while tracking is active
    // (current_bridge_epoch != 0). bridge_epoch==0 with tracking inactive is
    // the unstamped/default stamp, NOT a free. Never gate on JIT
    // g_closure_freed / aura_closure_is_freed (separate heap; OOB → "freed").
    const auto cur_bridge = current_bridge_epoch();
    const std::size_t n_env_frames = env_frames_.size();
    std::vector<std::uint8_t> env_lin_cache(n_env_frames, 0u);
    for (auto& cl_sh : closures_shards_)
        for (auto& [id, cl] : cl_sh.map) {
            (void)id;
            ++out.examined;
            // Issue #1895 / #1731: NULL_ENV_ID or OOB env — no SoA linear column
            // to inspect. On bulk mark paths (invalidate / compact / JIT,
            // mark_invalid && !only_if_moved) force Drop (bridge_epoch=0) for
            // still-live stamps so materialize_call_env / apply take safe
            // fallback rather than trusting an untracked linear body.
            if (cl.env_id == NULL_ENV_ID || cl.env_id >= env_frames_.size()) {
                if (mark_invalid && !only_if_moved && cur_bridge != 0 && cl.bridge_epoch != 0) {
                    cl.bridge_epoch = 0;
                    ++out.marked_invalid;
                    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                        m->linear_force_drop_total.fetch_add(1, std::memory_order_relaxed);
                        m->linear_live_closures_marked_invalid_total.fetch_add(
                            1, std::memory_order_relaxed);
                        m->linear_ownership_violation_prevented.fetch_add(
                            1, std::memory_order_relaxed);
                        m->linear_null_env_force_drop_total.fetch_add(1, std::memory_order_relaxed);
                        m->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                continue;
            }
            if (filter_env_id != NULL_ENV_ID && cl.env_id != filter_env_id)
                continue;
            std::uint8_t cached = env_lin_cache[cl.env_id];
            if (cached == 0u) {
                const EnvFrame& fr = env_frames_[cl.env_id];
                bool f_lin = false;
                bool f_mov = false;
                for (const auto s : fr.bindings_linear_ownership_state_) {
                    if (s != linear_rt::Untracked)
                        f_lin = true;
                    if (s == linear_rt::Moved) {
                        f_mov = true;
                        break;
                    }
                }
                cached = f_mov ? 3u : (f_lin ? 2u : 1u);
                env_lin_cache[cl.env_id] = cached;
            }
            const bool has_linear = cached >= 2u;
            const bool has_moved = cached == 3u;
            if (!has_linear)
                continue;
            ++out.with_linear_capture;
            if (has_moved)
                ++out.with_moved_capture;
            // Already force-dropped under active tracking: skip re-mark /
            // counter inflation (#1665). Still counted above for audit.
            if (cur_bridge != 0 && cl.bridge_epoch == 0)
                continue;
            const bool should_mark = mark_invalid && (!only_if_moved || has_moved);
            if (should_mark) {
                // Force safe_fallback on next apply regardless of later
                // restamp attempts that only update matching epochs.
                cl.bridge_epoch = 0;
                ++out.marked_invalid;
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                    m->linear_live_closures_marked_invalid_total.fetch_add(
                        1, std::memory_order_relaxed);
                    // Also surface on the safe-fallback family so agents
                    // correlating #1475 / #1545 see the invalidate path.
                    m->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
                    // Issue #1494 AC1: mark-invalid on Moved is a prevented
                    // use-after-move (align with linear_post_mutate_enforce).
                    if (has_moved)
                        m->linear_ownership_violation_prevented.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
        }
    return out;
}

ClosureId Evaluator::register_active_closure(Closure cl) {
    stamp_closure_bridge_epoch(cl);
    const ClosureId id = next_id();
    note_tw_closure_owner(id); // Issue #4428: before the map insert is visible
    std::unique_lock<std::shared_mutex> wlock(closures_shards_[closures_shard_index(id)].mu);
    // Issue #4386: shard lock, then the published old→new map, then insert.
    if (aura::ast::moving_compact_feature_enabled()) {
        std::scoped_lock<std::mutex> rewrite_lock(densify_rewrite_mu_);
        cl.flat = static_cast<decltype(cl.flat)>(densify_rewrite_lookup_locked_(cl.flat));
        cl.pool = static_cast<decltype(cl.pool)>(densify_rewrite_lookup_locked_(cl.pool));
    }
    // Issue #5532: next_id() is a fresh cid. publish bumps only on replace.
    publish_closure_locked(id, std::move(cl));
    return id;
}

// Issue #1665: durable free for tree-walker closures_ map (Option B).
// JIT runtime free uses aura_free_closure + g_closure_freed (#1361) —
// that table is separate from Evaluator::closures_shards_[closures_shard_index(id)].map. Erasing
// here is the TW equivalent so scan_live_closures never iterates dead entries. Issue #1888:
// tombstone lifetime before erase so any view stamped from this Closure fails
// is_closure_view_valid(view, cl) if cl was snapshotted.
bool Evaluator::erase_active_closure(ClosureId id) noexcept {
    {
        std::unique_lock<std::shared_mutex> wlock(closures_shards_[closures_shard_index(id)].mu);
        bump_closures_apply_epoch(); // Issue #3832
        auto it = closures_shards_[closures_shard_index(id)].map.find(id);
        if (it == closures_shards_[closures_shard_index(id)].map.end())
            return false;
        invalidate_closure_lifetime(it->second);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
            m->closure_view_dangling_prevented_total.store(
                g_closure_view_dangling_prevented_total.load(std::memory_order_relaxed),
                std::memory_order_relaxed);
        }
        closures_shards_[closures_shard_index(id)].map.erase(it);
    }
    // Issue #4891: the closure is gone; its owner stamp goes with it (after
    // the shard lock — the stamp mutex is never nested under it).
    forget_tw_closure_owner(id);
    return true;
}

std::optional<Closure> Evaluator::find_active_closure(ClosureId id) const {
    std::shared_lock<std::shared_mutex> rlock(closures_shards_[closures_shard_index(id)].mu);
    auto it = closures_shards_[closures_shard_index(id)].map.find(id);
    if (it == closures_shards_[closures_shard_index(id)].map.end())
        return std::nullopt;
    // Issue #1926: do not hand out tombstoned / moved-from snapshots.
    if (!it->second.lifetime_valid_for_views()) {
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    return it->second;
}

bool Evaluator::revalidate_closure_snapshot(ClosureId id, const Closure& snap) const noexcept {
    // Issue #1926: under lock, ensure map entry still live with matching
    // lifetime_version (and bridge_epoch when both stamped). Prevents UAF
    // when apply_closure holds a copy while GC/erase races.
    std::shared_lock<std::shared_mutex> rlock(closures_shards_[closures_shard_index(id)].mu);
    auto it = closures_shards_[closures_shard_index(id)].map.find(id);
    if (it == closures_shards_[closures_shard_index(id)].map.end()) {
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        g_closure_view_invalid_access_total.fetch_add(1, std::memory_order_relaxed);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
            m->closure_view_dangling_prevented_total.store(
                g_closure_view_dangling_prevented_total.load(std::memory_order_relaxed),
                std::memory_order_relaxed);
            m->closure_view_invalid_access_total.store(
                g_closure_view_invalid_access_total.load(std::memory_order_relaxed),
                std::memory_order_relaxed);
        }
        return false;
    }
    const auto& live = it->second;
    if (!live.lifetime_valid_for_views()) {
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        g_closure_view_invalid_access_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (snap.lifetime_version != 0 && live.lifetime_version != snap.lifetime_version) {
        g_closure_view_invalid_access_total.fetch_add(1, std::memory_order_relaxed);
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Dual-epoch: if both stamped, bridge_epoch mismatch ⇒ compact/inval raced.
    if (snap.bridge_epoch != 0 && live.bridge_epoch != 0 &&
        live.bridge_epoch != snap.bridge_epoch) {
        g_closure_view_invalid_access_total.fetch_add(1, std::memory_order_relaxed);
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

// Issue #242 / #1754 / #1890: is_env_frame_stale — true if the frame
// exists AND its stamped version is older than the current
// defuse_version_ (captured before a mutation that may have
// invalidated the captured scope).
//
// Issue #1754 / #1890: NULL / OOB ids return false (no frame exists —
// not "stale"). Callers that need the old defensive combined
// check should use is_env_frame_invalid_id(id) ||
// is_env_frame_invalid(id) || is_env_frame_stale(id), or
// resolve_env_frame_detailed (returns STALE_VERSION vs OOB/NULL).
bool Evaluator::is_env_frame_stale(EnvId id) const {
    if (is_env_frame_invalid_id(id))
        return false;
    // env_frames_ is a deque guarded by env_frames_mtx_; a
    // shared_lock keeps the frame alive across the load.
    std::shared_lock<std::shared_mutex> rlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    // Issue #4529: size re-check under the shard lock — the unlocked
    // is_env_frame_invalid_id pre-filter raced restore_panic_checkpoint's
    // truncate (index past the shrunken size asserts / SIGABRT).
    if (id >= env_frames_.size())
        return false;
    return env_frames_[id].version_ < env_frame_stale_floor();
}

// Issue #1478 / #1539 / #1542: linear post-mutate enforcement.
// Parallel to is_env_frame_stale — extends pre-call safety to
// linear ownership state on captured bindings.
//
// Behavior (#1539 real scan):
//   - Bumps linear_post_mutate_enforcements on every call when
//     env_id has a valid frame.
//   - Walks bindings_linear_ownership_state_; returns false if
//     any binding is Moved (use-after-move / post-mutate).
//
// Entry points:
//   1. apply_closure → closure_needs_safe_fallback (#1478)
//   2. materialize_call_env (#1542) — covers TCO / non-apply sites
//   3. linear_post_mutate_enforce_all (#1538) + JIT probe (#1540)
//
// Coordination with dual-epoch contract:
//   - Read-side: #1475 is_env_frame_stale + this helper.
//   - Write-side: #1476 atomic_bump_epochs_and_stamp_bridge.
//   - JIT-side: #1477 capture_fn_epoch + is_fn_epoch_stale.
bool Evaluator::linear_post_mutate_enforce(EnvId env_id) const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    // Issue #1731: NULL_ENV_ID has no captures — enforce is a no-op by
    // design (#1478). Count separately so materialize_call_env / TCO /
    // JIT can audit how often linear validation is skipped this way.
    if (env_id == NULL_ENV_ID) {
        if (m)
            m->linear_post_mutate_null_env_id_total.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (env_id >= env_frames_.size())
        return true; // invalid id (safety net) — no captures to validate
    if (m) {
        m->linear_post_mutate_enforcements.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #1539: real per-cell linear scan via bindings_linear_ownership_state_.
    // Return false if any captured binding is Moved (use-after-move / post-mutate
    // violation). Other states (Owned/Borrowed/MutBorrowed/Untracked) are safe.
    std::shared_lock<std::shared_mutex> rlock(
        env_frame_shards_[env_frame_shard_index(env_id)].mu); // Issue #3900
    if (env_id >= env_frames_.size())
        return true;
    const EnvFrame& fr = env_frames_[env_id];
    const std::size_t n =
        std::min(fr.bindings_symid_.size(), fr.bindings_linear_ownership_state_.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (fr.bindings_linear_ownership_state_[i] == linear_rt::Moved) {
            if (m) {
                m->linear_ownership_violation_prevented.fetch_add(1, std::memory_order_relaxed);
                m->linear_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        }
    }
    return true;
}

bool Evaluator::mark_linear_binding_moved(Env& env, aura::ast::SymId sym) {
    bool any = env.set_linear_ownership_state(sym, linear_rt::Moved).has_value();
    const EnvId pid = env.parent_id();
    if (pid != NULL_ENV_ID && pid < env_frames_.size()) {
        std::unique_lock<std::shared_mutex> wlock(
            env_frame_shards_[env_frame_shard_index(pid)].mu); // Issue #3900
        if (pid < env_frames_.size()) {
            const bool wrote = env_frames_[pid].set_linear_ownership_state(sym, linear_rt::Moved);
            if (wrote)
                drop_cap_snap_cache(pid);
            any = wrote || any;
        }
    }
    return any;
}

std::uint8_t Evaluator::linear_binding_state(const Env& env, aura::ast::SymId sym) const {
    auto bs = env.bindings_symid();
    auto st = env.bindings_linear_ownership_state();
    for (std::size_t i = 0; i < bs.size(); ++i) {
        if (bs[i].first == sym)
            return i < st.size() ? st[i] : linear_rt::Untracked;
    }
    EnvId pid = env.parent_id();
    while (pid != NULL_ENV_ID && pid < env_frames_.size()) {
        std::shared_lock<std::shared_mutex> rlock(env_frame_shards_[env_frame_shard_index(pid)].mu);
        if (pid >= env_frames_.size())
            break;
        const EnvFrame& fr = env_frames_[pid];
        if (fr.bindings_linear_ownership_state_.size() != fr.bindings_symid_.size() &&
            !fr.bindings_linear_ownership_state_.empty())
            break;
        for (std::size_t i = 0; i < fr.bindings_symid_.size(); ++i) {
            if (fr.bindings_symid_[i].first == sym)
                return i < fr.bindings_linear_ownership_state_.size()
                           ? fr.bindings_linear_ownership_state_[i]
                           : linear_rt::Untracked;
        }
        pid = fr.parent_id;
    }
    return linear_rt::Untracked;
}

bool Evaluator::mark_linear_binding_moved_by_name(Env& env, std::string_view name) {
    bool any = env.set_linear_ownership_state_by_name(name, linear_rt::Moved).has_value();
    const EnvId pid = env.parent_id();
    if (pid != NULL_ENV_ID && pid < env_frames_.size()) {
        std::unique_lock<std::shared_mutex> wlock(
            env_frame_shards_[env_frame_shard_index(pid)].mu); // Issue #3900
        if (pid < env_frames_.size()) {
            const bool wrote = env_frames_[pid].set_linear_ownership_state_by_name(
                std::string(name), linear_rt::Moved);
            if (wrote)
                drop_cap_snap_cache(pid);
            any = wrote || any;
        }
    }
    return any;
}

// Issue #1538: combined post-mutation linear pipeline — runtime half.
// Snapshot frame ids under env_frames_mtx_, then call
// linear_post_mutate_enforce per id (avoids nested shared_lock).
// O(F) in number of live frames.
Evaluator::LinearPostMutateSweepResult Evaluator::linear_post_mutate_enforce_all() const noexcept {
    LinearPostMutateSweepResult out;
    // Issue #6069: while no binding has ever entered a tracked linear state
    // (#4683), every frame's bindings_linear_ownership_state_ is Untracked and
    // linear_post_mutate_enforce() cannot fail. Skip the 64-shard shared-lock
    // sweep that otherwise contends with alloc_env_frame's shard unique_locks.
    if (!linear_rt::state_ever_written()) {
        const std::size_t published = env_frames_published_size_.load(std::memory_order_acquire);
        if (published != 0) {
            const std::size_t take =
                published <= kLinearFrameSweepSlice ? published : kLinearFrameSweepSlice;
            if (published > kLinearFrameSweepSlice) {
                const std::size_t start =
                    linear_frame_sweep_cursor_.load(std::memory_order_relaxed) % published;
                linear_frame_sweep_cursor_.store((start + take) % published,
                                                 std::memory_order_relaxed);
            }
            out.frames_checked = take;
        }
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
            m && out.frames_checked > 0) {
            m->linear_post_mutate_enforcements_total.fetch_add(1, std::memory_order_relaxed);
        }
        return out;
    }
    std::vector<EnvId> ids;
    {
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            rlock[ef_i] =
                std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
        // Issue #5274: bounded slice + exact pre-filter.
        //
        // The arena is append-only: a slot is only reused through the GC
        // sweeper's env_frame_reuse_ freelist, and that sweep stands down
        // whenever a foreign tree-walker body is parked (a long-lived serve
        // program that keeps one spawned thread waiting does exactly that).
        // Walking the whole extent per boundary made every mutate cost grow
        // with the process's allocation history (65ms -> 973ms holds in the
        // 240s game repro), which tripped the #2349 hold-SLO breaker.
        //
        // Two bounds, neither of which changes the answer:
        //   * a frame with an empty bindings_linear_ownership_state_ has no
        //     Moved entry to find — linear_post_mutate_enforce() can only
        //     return false from that array — so it is skipped without
        //     taking its shard lock (the #4459 per-slot lock was the actual
        //     cost, not the scan);
        //   * the slot walk is sliced and round-robin (kLinearFrameSweepSlice
        //     slots per call), so one boundary pays a fixed budget and every
        //     slot is still re-examined within one full pass of the extent.
        // Deferred: slot coverage of THIS sweep only, by at most
        // ceil(extent / slice) boundaries. The per-closure linear capture
        // scan (scan_live_closures_for_linear_captures) stays exact and
        // complete on every boundary, and apply / materialize_call_env keep
        // their per-frame linear_post_mutate_enforce intercepts.
        const std::size_t n = env_frames_.size();
        if (n != 0) {
            const std::size_t take = n <= kLinearFrameSweepSlice ? n : kLinearFrameSweepSlice;
            const std::size_t start =
                n <= kLinearFrameSweepSlice
                    ? 0
                    : linear_frame_sweep_cursor_.load(std::memory_order_relaxed) % n;
            ids.reserve(take);
            for (std::size_t k = 0; k < take; ++k) {
                const std::size_t i = start + k < n ? start + k : start + k - n;
                const EnvFrame& fr = env_frames_[i];
                if (fr.version_ == INVALID_VERSION)
                    continue;
                ++out.frames_checked;
                if (fr.bindings_linear_ownership_state_.empty())
                    continue;
                ids.push_back(static_cast<EnvId>(i));
            }
            if (n > kLinearFrameSweepSlice)
                linear_frame_sweep_cursor_.store((start + take) % n, std::memory_order_relaxed);
        }
    }
    for (EnvId id : ids) {
        if (!linear_post_mutate_enforce(id))
            out.all_safe = false;
    }
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_); m && out.frames_checked > 0) {
        m->linear_post_mutate_enforcements_total.fetch_add(1, std::memory_order_relaxed);
    }
    return out;
}

// Issue #2353: post-densify / post-steal unified Linear+Type revalidate phase.
// Complements #2341 object-axis DensifyConsistencyReport with ownership + type.
// AC3: Soft / no linear / empty densify → single early return (no new atomics).
bool Evaluator::run_post_densify_linear_type_revalidate(bool had_moving_densify) noexcept {
    // AC3: no Moving densify work → zero extra cost.
    if (!had_moving_densify)
        return true;

    // AC3: no live linear roots → skip steps 2–3 (env-frame sweep is the
    // remaining ownership path only when linear roots exist; empty densify
    // without linear is already handled by !had_moving_densify).
    const auto lin = aura::core::lifetime::linear_root_snapshot();
    if (lin.live_count == 0 && lin.pin_total == 0) {
        // Still may have EnvFrame linear bindings without pin_linear_root;
        // cheap frames_checked path below only runs if we decide to sweep.
        // Production wants ownership proof when densify moved objects even
        // without pin registry — run enforce_all only if any env frames exist.
        std::size_t n_frames = 0;
        {
            std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
            for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
                rlock[ef_i] =
                    std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
            n_frames = env_frames_.size();
        }
        if (n_frames == 0)
            return true; // true empty: zero atomics
    }

    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    if (m)
        m->post_densify_linear_type_revalidate_total.fetch_add(1, std::memory_order_relaxed);

    // Step 2: linear_post_mutate_enforce_all (ownership state machines).
    const auto sweep = linear_post_mutate_enforce_all();
    bool linear_ok = sweep.all_safe || sweep.frames_checked == 0;

    // Step 3: production dual-path type/ownership scan when linear present.
    bool type_ok = true;
    const bool production = [&]() noexcept {
        const char* sandbox = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
        if (sandbox && sandbox[0] != '\0' && std::string_view(sandbox) == "off")
            return false;
        return true; // production default (same Soft table as residual Clear)
    }();
    if (linear_ok && production &&
        (lin.live_count > 0 || lin.pin_total > 0 || sweep.frames_checked > 0)) {
        // Dual-path linear capture scan (mark_invalid) — type_id on AST is
        // stable across densify; ownership lag is the real hole this closes.
        scan_live_closures_for_linear_captures(/*mark_invalid=*/true, /*only_if_moved=*/false);
        type_ok = true; // scan is fail-closed via mark; enforce already covered Moved
    }

    const bool ok = linear_ok && type_ok;
    if (!ok && m)
        m->post_densify_linear_type_fail_total.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

// Issue #355: refresh_stale_frame_in_walk — single source of
// truth for the "saw a stale frame during a walk" pattern.
//
// Records the skip and the [#242 warning]. Does not bump version_
// (Issue #4099). Walks
// (lookup_by_symid_chain / walk_env_frame_roots / Env::lookup_
// cell_ptr / Env::lookup_cell_index) call this on the const ref
// they hold via walk_env_frames so the staleness is observed
// the same way across every consumer path.
//
// Issue #4099: do not advance version_. Bindings are not rewritten
// to the current defuse, so a stamp would make later walks treat
// pre-compact cells and pool strings as current. Callers skip the
// frame (same as INVALID_VERSION). The stale-refresh counter still
// records the skip. Callers hold the shared env frame lock.
void Evaluator::refresh_stale_frame_in_walk(EnvId id, const char* site) const {
    if (id == NULL_ENV_ID || id >= env_frames_.size())
        return; // invalid frame — let the walk skip it as before
    // Caller already holds the shared lock; re-entering would
    // deadlock under a shared_mutex. Use the existing reference
    // path. We index env_frames_ directly since we're in a
    // member function (the frame lifetime is safe because the
    // caller's shared lock excludes alloc_env_frame writes).
    const std::uint64_t current = env_frame_stale_floor();
    const EnvFrame& fr = env_frames_[id];
    // Issue #356: never "refresh" a post-rollback invalid
    // frame. INVALID_VERSION is terminal — the bindings may
    // reference AST nodes / pool strings that no longer exist
    // after restore_panic_checkpoint truncated cells_/pairs_/
    // string_heap_. The walker should skip and emit a
    // distinct [#356 warning], not bump version_ + log a
    // stale-refresh that would imply the frame is safe to use.
    if (fr.version_ == INVALID_VERSION) {
        static const char* verbose_env =
            ::aura::config::raw(::aura::config::Key::AURA_VERBOSE_ENVFRAME);
        if (verbose_env && verbose_env[0] != '0' && verbose_env[0] != '\0') {
            std::println(std::cerr,
                         "[#356 warning] {}: post-rollback EnvFrame id={} "
                         "(frame.version_=INVALID). Walk stopped at this frame.",
                         site, id);
        }
        return;
    }
    if (fr.version_ >= current) {
        // Already at the current defuse. Nothing to record.
        return;
    }
    // Issue #4099: behind, not invalid. Leave version_ and the
    // bindings. A stamp without a rewrite is what let lookup and
    // materialize treat a pre-compact cell index as current.
    bump_envframe_stale_refresh_count();
    // Optional stderr warning, gated behind AURA_VERBOSE_ENVFRAME
    // (same env var as materialize_call_env uses, so operators
    // can opt into all staleness diagnostics at once).
    static const char* verbose_env =
        ::aura::config::raw(::aura::config::Key::AURA_VERBOSE_ENVFRAME);
    if (verbose_env && verbose_env[0] != '0' && verbose_env[0] != '\0') {
        std::println(std::cerr,
                     "[#242 warning] {}: stale EnvFrame id={} "
                     "(frame.version_={}, current defuse_version_={}). "
                     "Bindings left in place; version_ not advanced.",
                     site, id, fr.version_.load(), current);
    }
}

// Issue #4109: ride still-valid capture frames up to the current
// defuse_version_ in the same critical section as the boundary bump
// (enter/exit_mutation_boundary). A frame whose captured cell still
// matches the live workspace binding for that name (module captures,
// #2579 — hash-set! bumps defuse but the cell id did not change) is
// restamped so the next materialize_call_env does not strand it. A
// frame whose captured cell differs from the workspace cell for that
// name (mutate :rebind / set-code replaced the define and allocated a
// new cell) is NOT restamped — it stays behind and materialize
// returns the empty Env instead of copying pre-mutate bindings into
// the call. Frame-local captures (lambda params / let bindings with
// no workspace define) ride up: nothing outside the frame can have
// invalidated them. INVALID_VERSION is terminal and never restamped
// (#356). No new query key — the check reuses the frame's own
// bindings_symid_ / bindings_ columns and the live top_env binding.
void Evaluator::restamp_live_capture_frames(std::uint64_t cur_defuse, std::uint64_t entry_version,
                                            std::size_t log_from) noexcept {
    if (cur_defuse == 0)
        return;
    // Issue #4717 (P4): #4707 removed the whole-body fiber mutex, so one
    // body boundary exit now runs this walk while a sibling body
    // materialize_call_env / alloc_env_frame touches the same deque. The
    // old lock-free fast path scanned env_frames_ with NO container lock
    // (racing push_back map reallocation: TSan flagged the deque walk
    // against alloc_env_frame) and only took the shard barrier once it had
    // decided to restamp. Take the 16-shard barrier FIRST - that is the
    // #3900 / #4542 canonical order (env shards before env_frames_mtx_) and
    // it is the same barrier alloc_env_frame / truncate / compact take
    // before touching the deque, so holding all 16 shards freezes the
    // container for this walk. Steady state therefore costs 16 uncontended
    // shard locks and still returns before any string interning.
    std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> barrier;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // #3900
    restamp_live_capture_frames_locked(cur_defuse, entry_version, log_from);
}

// Issue #4730: the restamp body, run with the all-shard barrier held.
void Evaluator::restamp_live_capture_frames_locked(std::uint64_t cur_defuse,
                                                   std::uint64_t entry_version,
                                                   std::size_t log_from) noexcept {
    if (cur_defuse == 0)
        return;
    if (env_frames_.empty())
        return;
    bool any_behind = false;
    for (const auto& fr : env_frames_) {
        if (fr.version_ != INVALID_VERSION && fr.version_ < cur_defuse) {
            any_behind = true;
            break;
        }
    }
    if (!any_behind)
        return;
    // Issue #4109: the boundary's OWN re-definitions decide which captures
    // are invalidated. Walk the mutation-log window this boundary recorded
    // ([log_from, size)) and collect the SymIds whose Define nodes it
    // replaced (mutate :rebind / set-body / set-code define rewrite). A
    // predating frame is stranded ONLY when it captures one of those names
    // — its cell was replaced by the boundary and the next materialize
    // must return the empty Env instead of copying pre-mutate bindings.
    // Cell-id equality is deliberately NOT the test: set-code + eval-current
    // re-create workspace cells for untouched names (#2579 module captures
    // keep the live table in the captured cell), so id drift is not
    // invalidation. No new query key — the log window is the boundary's own
    // record.
    std::vector<aura::ast::SymId> mutated_syms;
    if (workspace_flat_) {
        const auto& log = workspace_flat_->all_mutations();
        for (std::size_t i = log_from; i < log.size(); ++i) {
            const auto node = log[i].target_node;
            if (node == aura::ast::NULL_NODE || node >= workspace_flat_->size())
                continue;
            if (workspace_flat_->is_free_slot(node))
                continue;
            const auto v = workspace_flat_->get(node);
            if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM)
                mutated_syms.push_back(v.sym_id);
        }
    }
    // Issue #4357: restamp_live_capture_frames_to_current passes
    // log_from == size_t(-1), so this list is empty and every predating
    // frame rides. An empty list cannot strand anyone; interning every
    // string binding of every frame (prelude included) is pure overhead
    // and a one-line rebind was paying it on every epoch bump.
    if (mutated_syms.empty()) {
        for (auto& fr : env_frames_) {
            if (fr.version_ == INVALID_VERSION || fr.version_ >= cur_defuse)
                continue;
            fr.version_ = cur_defuse;
        }
        return;
    }
    const auto sym_mutated = [&mutated_syms](aura::ast::SymId s) {
        for (auto m : mutated_syms)
            if (m == s)
                return true;
        return false;
    };
    for (std::size_t fr_i = 0; fr_i < env_frames_.size(); ++fr_i) {
        auto& fr = env_frames_[fr_i];
        if (fr.version_ == INVALID_VERSION || fr.version_ >= cur_defuse)
            continue;
        // Frames allocated during THIS boundary (version_ > entry_version,
        // i.e. stamped with the post-enter defuse) captured post-enter
        // state — the boundary's own define creations. Ride unconditionally.
        if (fr.version_ > entry_version) {
            fr.version_ = cur_defuse;
            continue;
        }
        // Predating frames: stranded only when the boundary re-defined a
        // name they capture. SymId column directly; string column via the
        // canonical pool intern (defines that never had a pool at bind
        // time).
        bool stranded = false;
        for (const auto& b : fr.bindings_symid_) {
            if (sym_mutated(b.first)) {
                stranded = true;
                break;
            }
        }
        if (!stranded) {
            // workspace_pool_ is null before the first workspace load
            // (raw Evaluator / early boundaries) — string-column intern
            // is only possible with a live canonical pool.
            auto* cpool = canonical_pool();
            for (const auto& b : fr.bindings_) {
                if (b.first.empty() || cpool == nullptr)
                    continue;
                const auto s = cpool->intern(b.first);
                if (s != aura::ast::INVALID_SYM && sym_mutated(s)) {
                    stranded = true;
                    break;
                }
            }
        }
        if (!stranded)
            fr.version_ = cur_defuse;
    }
}

// Issue #4730: publish a defuse_version_ bump and ride the still-valid
// capture frames up to it under ONE shard barrier. The bump used to come
// first and restamp_live_capture_frames took the barrier afterwards: in
// that window any sibling body's materialize_call_env held its frame's
// shard, read fr.version_ (one behind) and the freshly bumped defuse, and
// took the #4072/#4109 empty-Env arm -- so the call lost every lexical
// binding it captured ("unbound variable: loop" on the joiner while four
// bodies ran hash-set!). Taking the barrier before the fetch_add makes
// bump+restamp atomic for readers: a reader that holds a shard sees the
// pre-bump pair, a reader that acquires after sees the restamped pair.
std::uint64_t Evaluator::bump_defuse_and_restamp(std::uint64_t entry_version,
                                                 std::size_t log_from) noexcept {
    std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> barrier;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // #3900
    const auto cur = defuse_version_.fetch_add(1, std::memory_order_release) + 1;
    advance_defuse_stale_floor(cur);
    total_mutations_.fetch_add(1, std::memory_order_relaxed);
    restamp_live_capture_frames_locked(cur, entry_version, log_from);
    return cur;
}

// Issue #4730: bare counter advance (service dual-epoch lockstep bump,
// hygiene-checkpoint metadata restore). It re-defines no name, so every
// behind frame that is not INVALID_VERSION rides up; the empty invalidation
// window is the #4357 shape.
std::uint64_t Evaluator::bump_defuse_and_ride_frames() noexcept {
    const std::size_t log_from = workspace_flat_ ? workspace_flat_->all_mutations().size() : 0;
    std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> barrier;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // #3900
    const auto cur = defuse_version_.fetch_add(1, std::memory_order_release) + 1;
    advance_defuse_stale_floor(cur);
    // No total_mutations_ bump here: the pre-#4730 call sites (service
    // dual-epoch lockstep, hygiene-checkpoint restore) only advanced the
    // version. Keep their stats byte-identical.
    restamp_live_capture_frames_locked(cur, cur, log_from);
    return cur;
}

// Issue #356: is_env_frame_invalid — true if the frame has
// been marked INVALID_VERSION by a post-rollback invalidation
// pass. Distinct from is_env_frame_stale (which tests against
// the current defuse_version_ and can be self-healing); an
// invalid frame is terminal — never refreshable.
bool Evaluator::is_env_frame_invalid(EnvId id) const {
    if (id == NULL_ENV_ID)
        return true;
    // Shared lock to keep the frame reference alive across the
    // load (consistent with is_env_frame_stale). The version_
    // load is atomic-friendly (uint64_t) but the shared_mutex
    // guards against an alloc_env_frame concurrent reallocation.
    std::shared_lock<std::shared_mutex> rlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    // Issue #4529: size re-check under the shard lock — the unlocked
    // range check raced restore_panic_checkpoint's truncate (index
    // past the shrunken size asserts / SIGABRT on a background fiber).
    if (id >= env_frames_.size())
        return true;
    return env_frames_[id].version_ == INVALID_VERSION;
}

// Issue #741: proactive EnvFrame version re-stamp for live
// tree-walker closures after invalidate_function / impact_scope
// partial re-lower. Walks closures_ and refreshes stale captured
// env frames so long-lived quote/lambda closures don't trip
// closure_needs_safe_fallback on their next apply.
std::uint64_t Evaluator::resync_live_closure_env_versions_on_invalidate() {
    std::uint64_t resynced = 0;
    const std::uint64_t current = env_frame_stale_floor();
    std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
    for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
        cl_lock[cl_i] = std::shared_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
    std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> ef_lock;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        ef_lock[ef_i] =
            std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
    for (const auto& cl_sh : closures_shards_)
        for (const auto& [cid, cl] : cl_sh.map) {
            (void)cid;
            if (cl.env_id == NULL_ENV_ID || cl.env_id >= env_frames_.size())
                continue;
            const EnvFrame& fr = env_frames_[cl.env_id];
            if (fr.version_ == INVALID_VERSION || fr.version_ >= current)
                continue;
            // Issue #4099: a behind capture is a mismatch, not a
            // repaired resync. Do not advance version_ or count it
            // as rewritten.
            bump_envframe_version_mismatch_in_walk();
            refresh_stale_frame_in_walk(cl.env_id, "resync_live_closure_env_on_invalidate");
        }
    return resynced;
}

// Issue #356: invalidate_post_rollback_env_frames — mark
// every env_frames_ entry at indices
// [panic_safe_env_frames_size_, env_frames_.size()) as
// INVALID_VERSION without shrinking the deque.
//
// Issue #1360 supersedes this on the restore path with
// truncate_env_frames_to_checkpoint() (actual shrink). This
// helper remains for unit tests and as a soft-fail path.
//
// Thread-safety: exclusive env_frames_lock(). Callers must NOT
// hold any reader lock at the time of the call.
void Evaluator::invalidate_post_rollback_env_frames() {
    const std::size_t checkpoint_size = panic_safe_env_frames_size_;
    const std::size_t current_size = env_frames_.size();
    if (checkpoint_size >= current_size)
        return; // nothing to invalidate
    std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> wlock;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        wlock[ef_i] =
            std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
    std::uint64_t invalidated = 0;
    for (std::size_t i = checkpoint_size; i < current_size; ++i) {
        if (env_frames_[i].version_ != INVALID_VERSION) {
            env_frames_[i].version_ = INVALID_VERSION;
            ++invalidated;
        }
    }
    if (invalidated > 0) {
        bump_envframe_post_rollback_invalidations(invalidated);
    }
}

// Issue #1360 / #1739 / #1889: shrink env_frames_ to the panic checkpoint size.
// Append-only EnvId: pre-checkpoint indices [0, N) are unchanged
// and remain valid for live Closure::env_id. Post-checkpoint
// EnvIds become OOB; resolve_env_frame returns nullptr (no UAF).
// Also marks doomed frames INVALID_VERSION before erase so any
// concurrent reader that raced before resize sees terminal
// invalid, then bumps env_generation_ + truncate counters.
//
// Dual-epoch contract (#1485 / #1889 / #1927 / #1955): after truncate we
// MUST bump bridge_epoch + defuse_version_ so apply_closure's
// is_bridge_stale / is_env_frame_stale reject closures stamped pre-truncate.
// Without the bump, a Closure with env_id past the checkpoint can pass
// freshness and then materialize an OOB frame. Structural mutation of
// env_frames_ is paired with this dual-epoch pair + doomed-closure
// bridge_epoch=0 restamp (compact_env_frames has the same lockstep).
std::size_t Evaluator::truncate_env_frames_to_checkpoint() {
    const std::size_t checkpoint_size = panic_safe_env_frames_size_;
    // Issue #1927 / #1955: fast no-op BEFORE Guard acquire — avoids enter/exit
    // defuse_version_ bumps (2 per boundary) when nothing is truncated.
    {
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            rlock[ef_i] =
                std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
        if (checkpoint_size >= env_frames_.size())
            return 0;
    }
    // Issue #1927 / #1948 / #1955: MutationBoundaryGuard wrap ONLY when not
    // already inside a boundary. Panic restore / run_post_restore_lifecycle_close
    // call truncate under an outer Guard (failure path); nested
    // try_acquire with success=true would fight outer rollback. Outer
    // path: dual-epoch + doomed restamp alone is the AC contract.
    // Free-standing truncate (tests / non-boundary callers): acquire Guard.
    std::unique_ptr<MutationBoundaryGuard> held_guard;
    bool guard_ok = true;
    const bool already_in_boundary = mutation_boundary_held() || mutation_boundary_depth() > 0;
    if (!already_in_boundary) {
        auto gr = MutationBoundaryGuard::try_acquire(*this, /*pending=*/1, &guard_ok);
        if (!gr) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->mutation_boundary_violation_on_env_truncate_total.fetch_add(
                    1, std::memory_order_relaxed);
            // Continue — dual-epoch bump still protects post-truncate state.
        } else {
            held_guard = std::move(*gr);
        }
    }
    // Issue #1928 / #1895 / #1949: BEFORE resize, force linear Drop on
    // live/Moved captures (env_id still in-range for SoA column inspect).
    // Replaces no-op walk_active_closures metric-only pre-scan.
    // mark_invalid=true, only_if_moved=false → also NULL_ENV_ID force Drop.
    (void)scan_live_closures_for_linear_captures(/*mark_invalid=*/true,
                                                 /*only_if_moved=*/false);
    // Issue #4542: canonical order is closures shards → env shards →
    // env_frames_mtx_ (see the EnvFramesShard comment in evaluator.ixx).
    // The doomed-closure restamp below used to take the closures shards
    // while this function still held the env shard barrier + the
    // structure mutex — the env→closures edge that inverted against
    // scan_live_closures_for_linear_captures (closures→env) and TSan
    // reported as a potential deadlock on the MutationBoundaryGuard dtor
    // path. Take every closures shard FIRST (ascending, #3867) and keep
    // it across the barrier so the doomed restamp stays atomic with the
    // resize without ever acquiring closures under an env lock.
    std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_hold;
    for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
        cl_hold[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
    bump_closures_apply_epoch(); // Issue #3832
    // Issue #3900: shard barrier (index order) before the structure mutex —
    // shard readers no longer hold env_frames_mtx_, and taking the
    // structure mutex before the shards would AB-BA against in-flight
    // walkers.
    std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> ef_barrier;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i) {
        ef_barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
    }
    std::unique_lock<std::shared_mutex> wlock(env_frames_lock());
    const std::size_t current_size = env_frames_.size();
    if (checkpoint_size >= current_size)
        return 0;
    const std::size_t dropped = current_size - checkpoint_size;
    // Soft-mark first (helps race windows + keeps #356 counter hot)
    std::uint64_t invalidated = 0;
    for (std::size_t i = checkpoint_size; i < current_size; ++i) {
        if (env_frames_[i].version_ != INVALID_VERSION) {
            env_frames_[i].version_ = INVALID_VERSION;
            ++invalidated;
        }
    }
    if (invalidated > 0)
        bump_envframe_post_rollback_invalidations(invalidated);
    // Actually reclaim memory / cap growth
    env_frames_.resize(checkpoint_size);
    env_frame_tlab_epoch_.fetch_add(1, std::memory_order_release);
    // Issue #4580: publish the shrunk size so is_valid_env_id drops the
    // truncated tail immediately (release pairs with the acquire load).
    env_frames_published_size_.store(checkpoint_size, std::memory_order_release);
    ++env_generation_;
    // Issue #4448: doomed frames' snapshots die with them, and the
    // truncated tail's EnvIds are immediately reusable — a stale cached
    // snapshot would hand the reused id's next occupant the old frame's
    // captures (bypassing the #2251/#4109 env_gen fence entirely, since
    // the fast path returns before it). Clear in the same critical
    // section as the generation bump; cap_snap_mtx_ is a leaf lock.
    {
        clear_all_cap_snap_shards();
        cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
    }
    // Issue #4109: restamp survivor env_gen_stamp_ in the same critical
    // section as the env_generation_ bump — the materialize env_gen fence
    // (always-empty on mismatch now that body_live is gone) must not strand
    // frames this truncate did NOT doom. Doomed frames [checkpoint, size)
    // are already INVALID_VERSION and stay empty.
    for (auto& fr : env_frames_) {
        if (fr.env_gen_stamp_ != 0)
            fr.env_gen_stamp_ = env_generation_;
    }
    // Issue #2091 / #3267: publish under the unique_lock already
    // held here. env_frames_mtx_ is non-recursive — do not call
    // publish_live_env_linear_to_bridge() (takes shared_lock).
    publish_live_env_linear_to_bridge_holding_env_lock();
    // Issue #4459: the resize above dropped the tail. Holes below the
    // checkpoint stay reusable; indices at or past it must not be popped.
    if (env_frame_on_freelist_.size() > checkpoint_size)
        env_frame_on_freelist_.resize(checkpoint_size);
    std::erase_if(env_frame_reuse_, [checkpoint_size](EnvId id) {
        return static_cast<std::size_t>(id) >= checkpoint_size;
    });
    // Issue #1927 / #1955: dual-epoch lockstep with compact_env_frames —
    // defuse_version_ (EnvFrame freshness) + bridge_epoch (closure).
    const auto truncate_ver = defuse_version_.fetch_add(1, std::memory_order_release) + 1;
    advance_defuse_stale_floor(truncate_ver);
    // Issue #4109: the dual-epoch bump re-definitions nothing — ride the
    // surviving frames to the new defuse under the barrier this function
    // already holds, so panic-restore does not strand captures behind a
    // pure-counter advance (materialize #4109 empties behind frames).
    // Doomed post-checkpoint frames stay INVALID (#356). Bridge-epoch
    // staleness for pre-truncate closures is unchanged.
    for (auto& fr : env_frames_) {
        if (fr.version_ != INVALID_VERSION)
            fr.version_ = defuse_version_.load(std::memory_order_acquire);
    }
    bump_envframe_truncate(dropped);
    // Issue #1889 / #1927: defense-in-depth — force dual-check stale for
    // any Closure still holding an env_id past the checkpoint (OOB after
    // resize). bridge_epoch=0 is STALE under active tracking (#1365).
    std::size_t doomed = 0;
    // Issue #4542: runs under the closures shards taken BEFORE the env
    // barrier above (closures → env order); never re-acquire them here.
    {
        for (auto& cl_sh : closures_shards_)
            for (auto& kv : cl_sh.map) {
                const auto id = kv.second.env_id;
                if (id != NULL_ENV_ID && id >= checkpoint_size) {
                    // Force bridge_epoch=0 (STALE under active tracking #1365)
                    // without full tombstone_for_views — closure stays registered
                    // for diagnostics, apply_closure dual-check refuses it.
                    kv.second.bridge_epoch = 0;
                    // Leave env_id so resolve_env_frame_detailed reports OOB;
                    // safe_fallback path uses dual-check.
                    ++doomed;
                }
            }
    }
    // Issue #4542: closures shards are done — release them before the
    // bridge-epoch hook (it fans out to HotUpdateRegistry listeners, which
    // must not run under the closures locks).
    for (auto& cl_l : cl_hold)
        cl_l.unlock();
    // Issue #1739 / #1889 / #1927 / #1955: bump bridge_epoch so cross-COW /
    // cross-evaluator closure freshness checks (is_bridge_stale /
    // aura_closure_call) observe that post-checkpoint EnvIds are no
    // longer valid. Same hook used by compact_env_frames (#1510) and
    // commit_panic_checkpoint (#1728). No-op when service not bound.
    if (bridge_epoch_bump_fn_ && compiler_service_) {
        bridge_epoch_bump_fn_(compiler_service_);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->bridge_epoch_bump_on_truncate_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (doomed > 0) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->envframe_truncate_doomed_closures_total.fetch_add(doomed, std::memory_order_relaxed);
        }
    }
    // Issue #2295: release env_frames unique lock BEFORE ownership-exit
    // scan. scan_live_closures takes closures_mtx_ and may touch env
    // frames — holding wlock here is a Resource deadlock avoided footgun
    // (NEVER env_frames then closures under the same thread).
    // Issue #2295 / #3900: release env_frames unique lock AND the env shard
    // barrier BEFORE ownership-exit scan. scan_live_closures takes closures
    // shards first, then env shards shared — entering it with env_frames_mtx_
    // or the env shard uniques still held is the env-to-closures order
    // footgun (#1664) and same-thread EDEADLKs the shared re-acquisition
    // (observed 100% in run_1360). Barrier protection is done: soft-mark,
    // resize and publish all completed above.
    wlock.unlock();
    for (auto& ef_b : ef_barrier)
        ef_b.unlock();
    // Ownership protocol after truncate: skip-freed scan closes dual-path
    // stale windows for resume-hint / bare-chain holders. EnvFrameRef
    // holders outside this function still call drop() after use_site_check
    // fails (AC1).
    if (dropped > 0) {
        (void)scan_live_closures_for_linear_captures(/*mark_invalid=*/true,
                                                     /*only_if_moved=*/true);
    }
    return dropped;
}

// Issue #1360: stable resolve — nullptr only for NULL / OOB (BC).
// Terminal INVALID_VERSION still returns a live pointer; callers use
// is_env_frame_invalid / resolve_env_frame_detailed for that case.
// Issue #4529: resolve under the frame's shard lock with an in-lock
// size re-check — the unlocked range check raced
// restore_panic_checkpoint's truncate (deque operator[] past size →
// libstdc++ assert on a background fiber). Same shard-lock + re-check
// contract as is_env_frame_stale / linear_post_mutate_enforce. The
// returned pointer is still governed by the documented #1360 SoA
// lifetime model (use-site revalidation), not by this lock.
const EnvFrame* Evaluator::resolve_env_frame(EnvId id) const noexcept {
    if (id == NULL_ENV_ID)
        return nullptr;
    std::shared_lock<std::shared_mutex> rlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    if (id >= env_frames_.size())
        return nullptr;
    return &env_frames_[id];
}

EnvFrame* Evaluator::resolve_env_frame_mut(EnvId id) noexcept {
    if (id == NULL_ENV_ID)
        return nullptr;
    std::shared_lock<std::shared_mutex> rlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    if (id >= env_frames_.size())
        return nullptr;
    return &env_frames_[id];
}

// Issue #1756 / #1890: distinguish NULL_ID / OOB / INVALID_VERSION /
// STALE_VERSION / OK so callers do not conflate "no env" with "truncated"
// with "terminal invalid" with "refreshable stale".
// - frame non-null for OK and STALE_VERSION (refreshable live slot)
// - frame null for NULL_ID / OOB / INVALID_VERSION (no usable walk)
// Every call bumps envframe_invalid_vs_stale_distinguished_total (#1890).
//
// Issue #4529: public face takes the frame's shard lock around the
// range check + index so the resolve is mutually exclusive with
// restore_panic_checkpoint's truncate / compact's deque swap. Walkers
// that ALREADY hold the env-frame shard locks (walk_env_frames
// contract: Env::lookup_cell_ptr / Env::lookup_cell_index /
// lookup_by_symid_chain_ref hold the full array) must call
// resolve_env_frame_detailed_assume_env_frame_locks instead —
// re-entering a shared_mutex deadlocks under a waiting writer.
EnvFrameResolveResult Evaluator::resolve_env_frame_detailed(EnvId id) const noexcept {
    if (id == NULL_ENV_ID)
        return resolve_env_frame_detailed_assume_env_frame_locks(id);
    std::shared_lock<std::shared_mutex> rlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    return resolve_env_frame_detailed_assume_env_frame_locks(id);
}

// Issue #4529: unlocked core — caller holds the env-frame shard locks
// (full array), so the size check + index below are authoritative.
EnvFrameResolveResult
Evaluator::resolve_env_frame_detailed_assume_env_frame_locks(EnvId id) const noexcept {
    auto note_distinguished = [this]() noexcept {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->envframe_invalid_vs_stale_distinguished_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
    };
    if (id == NULL_ENV_ID) {
        note_distinguished();
        return {nullptr, EnvFrameResolveStatus::NULL_ID};
    }
    if (id >= env_frames_.size()) {
        note_distinguished();
        return {nullptr, EnvFrameResolveStatus::OOB};
    }
    const EnvFrame& fr = env_frames_[id];
    if (fr.version_ == INVALID_VERSION) {
        note_distinguished();
        return {nullptr, EnvFrameResolveStatus::INVALID_VERSION};
    }
    // Issue #1890: version drift is STALE (refreshable), not invalid.
    const auto cur = env_frame_stale_floor();
    if (cur != 0 && fr.version_ < cur) {
        note_distinguished();
        return {&fr, EnvFrameResolveStatus::STALE_VERSION, fr.version_};
    }
    note_distinguished();
    // GENERATION_MISMATCH reserved for free-list reuse (#1360 follow-up).
    return {&fr, EnvFrameResolveStatus::OK, fr.version_};
}

EnvFrameResolveResultMut Evaluator::resolve_env_frame_mut_detailed(EnvId id) noexcept {
    auto note_distinguished = [this]() noexcept {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->envframe_invalid_vs_stale_distinguished_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
    };
    if (id == NULL_ENV_ID) {
        note_distinguished();
        return {nullptr, EnvFrameResolveStatus::NULL_ID};
    }
    // Issue #4529: shard lock around the range check + index — same
    // contract as resolve_env_frame_detailed's public face (no separate
    // locked-caller core: no current caller holds the shard locks).
    std::shared_lock<std::shared_mutex> rlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    if (id >= env_frames_.size()) {
        note_distinguished();
        return {nullptr, EnvFrameResolveStatus::OOB};
    }
    EnvFrame& fr = env_frames_[id];
    if (fr.version_ == INVALID_VERSION) {
        note_distinguished();
        return {nullptr, EnvFrameResolveStatus::INVALID_VERSION};
    }
    const auto cur = env_frame_stale_floor();
    if (cur != 0 && fr.version_ < cur) {
        note_distinguished();
        return {&fr, EnvFrameResolveStatus::STALE_VERSION};
    }
    note_distinguished();
    return {&fr, EnvFrameResolveStatus::OK};
}

// Issue #1386: compact env_frames_ arena — reclaim stale frames
// that are not referenced by any live Closure. Rewrites
// Closure::env_id via a remap table so apply_closure materializes
// the right frame post-compact. Bumps defuse_version_ so any
// stale bridge_epoch snapshot re-bridges via closure_bridge_.
//
// Algorithm:
//   1. unique_lock ALL closures shards (ascending), then the env shard
//      barrier, then unique_lock(env_frames_mtx_) (#4542 canonical order)
//   2. build referenced set from the closures map (shards already held)
//   3. live[i] = (version_ >= defuse_version_) || referenced[i]
//   4. Build new_env_frames + remap[old -> new or -1]
//   5. rewrite Closure::env_id (same hold), release the closures shards
//   6. swap env_frames_, defuse_version_.fetch_add(1), ride survivors,
//      release barrier; drop env_frames_mtx_ before the closures restamp
//
// Issue #4448: the #4350 cap_snap_cache_ is cleared in the same critical
// section as the env_generation_ bump (EnvIds are renumbered here, so
// every cached snapshot is keyed by — and describes — a pre-compact
// frame). The ctor-allocated root frame (top_'s parent) is pinned into
// the referenced set and top_.parent_id remapped, so the live top
// parent chain never dangles across a reclaim.
// Locking order (Issue #4542, global): closures shards → env shards →
// env_frames_mtx_, never the reverse. The pre-#4542 comment here
// documented env_frames_mtx_ -> closures_mtx_, which inverted against
// scan_live_closures_for_linear_captures / apply (closures first) and
// TSan flagged it as a potential deadlock. A fiber holding a shared
// closures shard still blocks our unique take (no upgrade deadlock).
std::size_t Evaluator::compact_env_frames() {
    // Issue #4542 (found by the AC8 stress): the post-compact tail calls
    // refresh_stale_frames_after_steal(), which calls compact_env_frames()
    // again whenever some closure still names an OOB env_id (truncate
    // deliberately leaves doomed closures OOB) or an INVALID frame (never
    // reclaimed: INVALID_VERSION >= any defuse). Neither is changed by a
    // second compact, so the pair recursed until the stack overflowed.
    // A nested compact on the same thread can never make progress — the
    // outer one already did the reclaim — so it is a no-op.
    static thread_local int compact_depth = 0;
    if (compact_depth > 0)
        return 0;
    struct CompactDepthScope {
        int& d;
        explicit CompactDepthScope(int& depth) noexcept
            : d(depth) {
            ++d;
        }
        ~CompactDepthScope() { --d; }
        CompactDepthScope(const CompactDepthScope&) = delete;
        CompactDepthScope& operator=(const CompactDepthScope&) = delete;
        CompactDepthScope(CompactDepthScope&&) = delete;
        CompactDepthScope& operator=(CompactDepthScope&&) = delete;
    } compact_depth_scope(compact_depth);
    // Issue #2164: hold-pin gate — defer reclaim while any EnvFrameLifetimeGuard
    // is live (process-wide depth). Exit scan remains mandatory on Guard
    // dtor; this closes the post-facto window where compact rewrites env_id
    // under a concurrent FiberSteal / BoundaryExit hold.
    if (aura::core::envframe_lifetime::should_block_compact_for_guards()) {
        const auto n = aura::core::envframe_lifetime::note_blocked_compact_while_guard_held();
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->envframe_compact_blocked_while_guard_held_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        }
        (void)n;
        return 0; // busy / no reclaim
    }
    // Issue #4576: do not move-assign env_frames_ while Moving densify has
    // published &EnvFrame::pool_. Phase-5 and auto-arm set the bit before
    // that publish. Soft / Off never arm it, so the probe stays false.
    if (aura::core::densify_consistency::densify_in_flight_for(this))
        return 0;
    // Issue #1401: acquire the interlock FIRST so we serialize with
    // load_module_file. compact_env_frames rewrites Closure::env_id
    // via remap; without the interlock, a concurrent load_module_file
    // could add closures_ to a stale view of env_frames_ (frame
    // already reclaimed or remap table wrong).
    //
    // Issue #2017: after reclaim + dual-epoch bump, notify HotUpdateRegistry
    // epoch listeners once and targeted-invalidate g_closure_cache for
    // remapped cids (first-class hot-update epoch participant). Notify +
    // invalidate stay under this interlock (+ caller MutationBoundaryGuard
    // on the primitive path) so they are atomic w.r.t. other mutations.
    std::scoped_lock interlock(compact_env_frames_lock_);
    // Issue #2131: GcCoordScope PrePin → Cascade → PostAudit for compact.
    gc_coord::Scope compact_gc_coord(gc_coord::Path::Compact);
    // Issue #2087: clear env_id_remap_ at start of compact (mirrors
    // the old pair remap, removed in #5931). After all
    // rewrites below, env_id_remap_ is moved-from the local remap
    // vector so resolve_env() can answer the env_id remap from any
    // post-compact caller (test, JIT, FFI).
    env_id_remap_.clear();
    // Issue #1545 / #1568 / #1928: pre-compact full boundary consistency —
    // scan + force Drop linear/Moved/NULL_ENV captures + EnvFrame enforce
    // before env_id remap so apply never walks remapped frames with
    // use-after-move. (GC root audit deferred to end of compact.)
    {
        (void)scan_live_closures_for_linear_captures(/*mark_invalid=*/true,
                                                     /*only_if_moved=*/false);
        (void)linear_post_mutate_enforce_all();
    }
    compact_gc_coord.enter_cascade();
    // Issue #4542: closures shards FIRST (ascending, #3867), then the env
    // shard barrier, then env_frames_mtx_ — the canonical order. Steps 2
    // and 5 below used to take the closures shards under the barrier
    // (env→closures, inverted vs scan_live_closures_for_linear_captures).
    // Held unique through Step 5 only (released before the IR remap hook).
    std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_hold;
    for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
        cl_hold[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
    bump_closures_apply_epoch(); // Issue #3832
    // Issue #3900: shard barrier (index order) before the structure mutex —
    // shard readers no longer hold env_frames_mtx_, and taking the
    // structure mutex before the shards would AB-BA against in-flight
    // walkers.
    std::array<std::unique_lock<std::shared_mutex>, kEnvFramesShardCount> ef_barrier;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        ef_barrier[ef_i] = std::unique_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
    std::unique_lock<std::shared_mutex> env_lock(env_frames_mtx_);
    const std::size_t orig_size = env_frames_.size();
    if (orig_size == 0) {
        // Issue #4542: no closure rewrite on an empty arena — drop the
        // closures shards before the hook / notify fan-out.
        for (auto& cl_l : cl_hold)
            cl_l.unlock();
        // Still bump defuse_version_ so the caller sees a
        // post-compact epoch marker (consistency with the
        // non-empty path). Issue #1510/#1526: also bump bridge_epoch
        // (+ AOT table via service hook) for dual-domain lockstep.
        const auto empty_compact_ver = defuse_version_.fetch_add(1, std::memory_order_release) + 1;
        advance_defuse_stale_floor(empty_compact_ver);
        const bool bumped_via_hook = bridge_epoch_bump_fn_ && compiler_service_;
        if (bumped_via_hook)
            bridge_epoch_bump_fn_(compiler_service_);
        // Issue #2017: empty compact still advances epochs — notify once.
        // When the service bump hook is bound it already fans out via
        // aura_aot_bump_func_table_epoch → notify_epoch_bump; a second
        // notify here double-fires epoch listeners.
        if (!bumped_via_hook) {
            std::uint64_t notify_epoch = current_bridge_epoch();
            if (notify_epoch == 0)
                notify_epoch = defuse_version_.load(std::memory_order_acquire);
            aura_hot_update_notify_epoch_bump(notify_epoch);
        }
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->envframe_compact_epoch_bumps_total.fetch_add(1, std::memory_order_relaxed);
            m->env_compact_epoch_notify_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #4448: hygienic clear — no frames, so no cached snapshot
        // can be valid; drop any residue so later frame growth starts
        // from a clean cache (idempotent with the gen-validated hits).
        {
            clear_all_cap_snap_shards();
            cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
        }
        env_frame_reuse_.clear();
        env_frame_tlab_epoch_.fetch_add(1, std::memory_order_release);
        env_frame_on_freelist_.clear();
        // Issue #6001: run_linear_gc_root_audit collects compiler-managed
        // roots and takes every closures shard; the canonical order is
        // closures_shards_ -> env_frame_shards_ -> env_frames_mtx_. Drop the
        // empty-path env barrier + structure lock before the audit instead of
        // holding env locks while acquiring closures.
        for (auto& ef_b : ef_barrier)
            ef_b.unlock();
        env_lock.unlock();
        // Issue #2131: empty compact still closes PostAudit (no roots).
        (void)run_linear_gc_root_audit(kLinearGcRootAuditCompact);
        compact_gc_coord.after_cascade();
        return 0;
    }
    const auto current_defuse = env_frame_stale_floor();

    // Issue #4448: the ctor-allocated root frame (top_'s parent) is a live
    // root even when no Closure references it. Without this pin, a compact
    // sweep reclaims it and top_'s parent chain dangles (top_env() lookups
    // resolve through a moved-from / reused slot).
    const EnvId top_parent_frame = top_.parent_id();
    const bool top_parent_in_range =
        top_parent_frame != NULL_ENV_ID && static_cast<std::size_t>(top_parent_frame) < orig_size;

    // Step 2: build referenced set from closures_ (shared lock).
    // A frame is referenced if any live Closure's env_id == i.
    std::vector<bool> referenced(orig_size, false);
    // Issue #4448: pin the root frame into the live set BEFORE the
    // closure scan so the sweep below can never reclaim it.
    if (top_parent_in_range)
        referenced[top_parent_frame] = true;
    {
        // Issue #4542: closures shards already held (taken before the barrier).
        for (const auto& cl_sh : closures_shards_)
            for (const auto& kv : cl_sh.map) {
                const auto id = kv.second.env_id;
                if (id != NULL_ENV_ID && id < orig_size) {
                    referenced[id] = true;
                }
            }
    }

    // Step 3 + 4: build new_env_frames + remap. Iterate env_frames_
    // once; move live frames into new_env_frames, record remap[i] =
    // new index for live frames, -1 for dead frames. After the loop
    // env_frames_ contains a mix of valid (dead) and moved-from (live)
    // frames — but we replace it with new_env_frames anyway, so the
    // state is transient and harmless.
    std::vector<std::int64_t> remap(orig_size, -1);
    std::deque<EnvFrame> new_env_frames;
    for (std::size_t i = 0; i < orig_size; ++i) {
        const bool live = env_frames_[i].version_ >= current_defuse || referenced[i];
        if (live) {
            remap[i] = static_cast<std::int64_t>(new_env_frames.size());
            new_env_frames.push_back(std::move(env_frames_[i]));
        }
        // else: remap[i] stays -1 (from init), don't touch
    }

    // Issue #1510: rewrite EnvFrame::parent_id through the same
    // remap table. Without this, SoA parent walks post-compact
    // resolve to wrong (or reclaimed) slots — UAF / wrong capture.
    std::size_t parent_rewrites = 0;
    for (auto& fr : new_env_frames) {
        if (fr.parent_id == NULL_ENV_ID || fr.parent_id >= remap.size())
            continue;
        const auto np = remap[fr.parent_id];
        if (np >= 0) {
            fr.parent_id = static_cast<EnvId>(np);
            ++parent_rewrites;
        } else {
            fr.parent_id = NULL_ENV_ID;
            ++parent_rewrites;
        }
    }

    // Step 5: rewrite Closure::env_id (unique lock).
    // All closures pointing to a freed frame would have been
    // marked non-referenced in step 2, so the frame would have
    // been reclaimed. But — defense in depth — if any closure
    // got env_id pointing to a freed frame between the shared
    // read and the unique take (closure was added/updated),
    // remap returns -1 and we clear env_id to NULL_ENV_ID.
    // Issue #2017: collect remapped cids for targeted cache invalidate.
    std::size_t rewritten = 0;
    std::vector<std::int64_t> remapped_cids;
    {
        // Issue #4542: closures shards already held unique since before the
        // env barrier — Steps 2..5 see one consistent closure map.
        std::size_t cl_total = 0;
        for (auto& cl_sh : closures_shards_)
            cl_total += cl_sh.map.size();
        remapped_cids.reserve(cl_total);
        for (auto& cl_sh : closures_shards_)
            for (auto& kv : cl_sh.map) {
                const auto id = kv.second.env_id;
                if (id == NULL_ENV_ID || id >= remap.size())
                    continue;
                const auto new_id = remap[id];
                if (new_id >= 0) {
                    kv.second.env_id = static_cast<EnvId>(new_id);
                    ++rewritten;
                    remapped_cids.push_back(static_cast<std::int64_t>(kv.first));
                } else {
                    // Frame was reclaimed; clear the dangling env_id.
                    kv.second.env_id = NULL_ENV_ID;
                    remapped_cids.push_back(static_cast<std::int64_t>(kv.first));
                }
            }
    }

    // Issue #4542: Step 5 was the last closures-map access under the env
    // locks. Release before the IR remap hook (service-owned state).
    for (auto& cl_l : cl_hold)
        cl_l.unlock();

    // Issue #1510: optional IR / external env_id remap (runtime_closures_).
    // Still under compact_env_frames_lock_ (interlock held). Restamp of
    // IRClosure::bridge_epoch happens after dual-epoch bump below.
    if (compact_env_remap_fn_)
        compact_env_remap_fn_(compact_env_remap_ctx_, remap.data(), remap.size());

    // Issue #2017: publish env_id_remap_ for post-compact resolve_env()
    // callers (test, JIT, FFI). Empty until next compact. Mirrors the
    // pair/string remap lifecycle removed in #5931.
    // Issue #4448 (before the move): keep top_'s parent pointer on the
    // frame it was built from — the pinned frame just moved to its
    // post-compact index.
    if (top_parent_in_range && remap[top_parent_frame] >= 0)
        top_.set_parent_id(static_cast<EnvId>(remap[top_parent_frame]));
    env_id_remap_ = std::move(remap);

    // Issue #2087: bump process-wide remap counters for Agent-visible
    // observability (mirrors gc_pairs_remapped_total / gc_strings_compacted_total
    // wiring from #2001). gc_closures_compacted_total counts the # of
    // Closure entries touched this sweep; gc_env_frames_remapped_total
    // counts the size of env_id_remap_ populated this sweep.
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->gc_closures_compacted_total.fetch_add(rewritten, std::memory_order_relaxed);
        m->gc_env_frames_remapped_total.fetch_add(static_cast<std::uint64_t>(env_id_remap_.size()),
                                                  std::memory_order_relaxed);
    }

    const std::size_t reclaimed = orig_size - new_env_frames.size();
    // Issue #4717 step 2: env_frames_ is a stable-address slot store, not a
    // movable container. Rebuild it from the packed frames; the whole compact
    // already holds every EnvFramesShard + env_frames_mtx_ exclusive, so no
    // reader can observe the intermediate state.
    env_frames_.clear();
    for (auto& packed : new_env_frames)
        (void)env_frames_.push_back(std::move(packed));
    // Issue #4459: remap invalidates freelist indices. Drop them;
    // the packed deque has no holes to reuse.
    env_frame_reuse_.clear();
    env_frame_tlab_epoch_.fetch_add(1, std::memory_order_release);
    env_frame_on_freelist_.clear();
    // Issue #2164: advance hold-generation stamp so Guard dtor can detect
    // compact that proceeded under a hold (should be impossible when gate works).
    if (reclaimed > 0 || !env_id_remap_.empty())
        aura::core::envframe_lifetime::note_compact_generation_bump();

    // Issue #1510 / #1526: atomic dual-epoch pair under interlock —
    // defuse_version_ (EnvFrame freshness) + bridge_epoch (closure
    // is_bridge_stale) + AOT table epoch (via service bump hook).
    // Then restamp survivor Closure::bridge_epoch to the NEW epoch so
    // remapped env_id + matching bridge_epoch stay dual-check consistent
    // (JIT will not see "fresh epoch + dangling env_id" race).
    const auto compact_ver = defuse_version_.fetch_add(1, std::memory_order_release) + 1;
    advance_defuse_stale_floor(compact_ver);
    ++env_generation_;
    // Issue #4448: clear the #4350 capture-snapshot cache in the same
    // critical section as the env_generation_ bump — EnvIds were just
    // renumbered, so every cached snapshot is keyed by (and describes)
    // a pre-compact frame. cap_snap_for_frame rebuilds from the
    // remapped survivor frames on demand; cap_snap_mtx_ is a leaf lock
    // (no path takes env locks under it), so clearing under
    // env_frames_mtx_ cannot invert.
    {
        clear_all_cap_snap_shards();
        cap_snap_epoch_5521_.fetch_add(1, std::memory_order_release);
    }
    // Issue #4109: restamp survivor env_gen_stamp_ in the same critical
    // section as the env_generation_ bump. The materialize env_gen fence
    // takes the empty fallback on EVERY stamp mismatch now (body_live is
    // not a proof the mismatch is not a compact of this frame), so frames
    // this compact kept must leave with the new generation or the next
    // call would strand them (#2579 module captures). Reclaimed frames
    // are gone; their closures carry NULL_ENV_ID. Plain writes match the
    // publish_layout_stamp restamp protocol (#759 workspace_mtx_ mutators
    // are race-free against shard readers; env_frames_mtx_ is held here).
    for (auto& fr : env_frames_) {
        if (fr.env_gen_stamp_ != 0)
            fr.env_gen_stamp_ = env_generation_;
    }
    // Issue #4109: the dual-epoch bump re-definitions nothing — ride the
    // surviving frames to the new defuse (empty log window: compact
    // reclaims, it does not re-define), so #2579 module captures survive
    // a reclaim that kept them referenced. Survivors' cell ids stay valid
    // (#2579 premise); reclaimed frames are gone with NULL_ENV_ID
    // closures. Issue #4542: ridden inline under the barrier this function
    // still holds. restamp_live_capture_frames() takes its own shard
    // barrier, and calling it after the release (with env_frames_mtx_
    // still held) was a structure-mutex → shard inversion vs every
    // shards → structure op (alloc / truncate). compact passes an empty
    // invalidation window (log_from == log size), so the ride is exactly
    // "every non-INVALID behind frame → cur defuse".
    {
        const auto cur_defuse = defuse_version_.load(std::memory_order_acquire);
        for (auto& fr : env_frames_) {
            if (fr.version_ != INVALID_VERSION && fr.version_ < cur_defuse)
                fr.version_ = cur_defuse;
        }
    }
    // Issue #3900: the shard barrier's job is done — the env_frames_
    // rewrite completed above. The downstream tail (bridge publish,
    // restamp callbacks, targeted cache invalidate, epoch notify) relies
    // on the interlock / env_frames_mtx_ and takes closures locks in
    // canonical order; entering those with the env shard uniques still
    // held is the env-to-closures inversion (#1664) and same-thread
    // EDEADLKs any env shard re-acquisition (observed in run_2017).
    // Release after the dual-epoch bump + frame restamps (#4542: those
    // write frames and now run under the barrier) and before the
    // publish/hook tail.
    for (auto& ef_b : ef_barrier)
        ef_b.unlock();
    // Issue #2091 / #3267: publish under the unique_lock already
    // held here. env_frames_mtx_ is non-recursive — do not call
    // publish_live_env_linear_to_bridge() (takes shared_lock).
    publish_live_env_linear_to_bridge_holding_env_lock();
    const bool bumped_via_hook = bridge_epoch_bump_fn_ && compiler_service_;
    if (bumped_via_hook)
        bridge_epoch_bump_fn_(compiler_service_);

    // Issue #4542: env_frames_ is fully rewritten, restamped and published.
    // Drop the structure mutex BEFORE re-taking the closures shards for the
    // bridge restamp — closures under env_frames_mtx_ is the env→closures
    // inversion. The compact interlock stays held for the tail.
    env_lock.unlock();

    // Issue #1526: restamp tree-walker Closure::bridge_epoch → current.
    std::size_t restamped = 0;
    {
        const auto cur_bridge = current_bridge_epoch();
        std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> cl_lock;
        for (std::size_t cl_i = 0; cl_i < kClosuresShardCount; ++cl_i)
            cl_lock[cl_i] = std::unique_lock<std::shared_mutex>(closures_shards_[cl_i].mu);
        bump_closures_apply_epoch(); // Issue #3832
        for (auto& cl_sh : closures_shards_)
            for (auto& kv : cl_sh.map) {
                // Restamp any previously-tracked closure (non-zero) so it
                // matches post-compact dual-epoch. Leave 0 (untracked) alone.
                if (kv.second.bridge_epoch != 0) {
                    kv.second.bridge_epoch = cur_bridge;
                    ++restamped;
                }
            }
    }
    // IR restamp: service-installed remap already rewrote env_id; if the
    // ctx supports a second restamp pass it is invoked via the same hook
    // with n==0 as a restamp signal, OR via dedicated restamp after bump.
    // Prefer explicit restamp callback when set.
    if (compact_env_restamp_fn_) {
        const auto cur_bridge = current_bridge_epoch();
        restamped += compact_env_restamp_fn_(compact_env_remap_ctx_, cur_bridge);
    }

    bump_envframe_compact(reclaimed, rewritten);

    // Issue #2017: targeted inline-cache invalidate for remapped cids
    // (before epoch notify so listeners never observe remapped env +
    // stale generation). No forced deopt — dual-check remains the
    // recovery path; this only clears g_closure_cache.
    std::uint64_t cache_invals = 0;
    for (const auto cid : remapped_cids) {
        aura_invalidate_closure_cache_for(cid);
        ++cache_invals;
    }

    // Issue #2017: notify HotUpdateRegistry epoch listeners exactly once
    // with the post-compact epoch (bridge preferred; defuse fallback).
    // Skip when the service bump hook already notified (AOT table epoch).
    if (!bumped_via_hook) {
        std::uint64_t notify_epoch = current_bridge_epoch();
        if (notify_epoch == 0)
            notify_epoch = defuse_version_.load(std::memory_order_acquire);
        aura_hot_update_notify_epoch_bump(notify_epoch);
    }

    // Issue #1510 / #1526 / #2017 metrics (CompilerMetrics surface).
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->envframe_compact_rewrites_total.fetch_add(rewritten + parent_rewrites,
                                                     std::memory_order_relaxed);
        m->envframe_compact_epoch_bumps_total.fetch_add(1, std::memory_order_relaxed);
        m->envframe_compact_bridge_restamps_total.fetch_add(restamped, std::memory_order_relaxed);
        m->env_compact_epoch_notify_total.fetch_add(1, std::memory_order_relaxed);
        if (cache_invals > 0) {
            m->env_compact_cache_invalidate_total.fetch_add(cache_invals,
                                                            std::memory_order_relaxed);
        }
        // Issue #1543: restamped survivor closures are re-registered as
        // GC roots under the post-compact bridge_epoch (env_id remapped).
        if (restamped > 0) {
            m->linear_ownership_gc_root_registrations_total.fetch_add(restamped,
                                                                      std::memory_order_relaxed);
        }
    }
    // env_frames exclusive lock already dropped above (#4542) — the #1543
    // audit only needs the closures shards.
    (void)run_linear_gc_root_audit(kLinearGcRootAuditCompact);
    // Issue #2131: PostAudit after compact root audit.
    compact_gc_coord.after_cascade();
    // Issue #1598 AC3: post-compact EnvFrame + linear pin refresh (same
    // helpers as Fiber::resume post-steal). Remap/restamp above already
    // fixed env_id/bridge; this walk repairs any residual version_ drift
    // and re-pins StableNodeRef/linear under the new dual-epoch.
    (void)refresh_stale_frames_after_steal(/*hint_env_id=*/0, /*expected_epoch=*/0);
    probe_and_repin_linear_on_steal();
    return reclaimed;
}

// Evaluator::lookup_by_symid_chain — demonstrate the SoA walk.
// Walks env_frames_ via index lookup (no pointer chase) and
// returns the first match (closest frame wins, shadowing
// semantics match Env::lookup_by_symid).
//
// P0: Cell deref is now centralized here using the Evaluator's
// own central `cells_` pmr vector (the only owner of the
// re-allocatable cell heap). EnvFrame no longer stores a
// cells_ pointer; frames are pure data + indices. This is
// the canonical path for new SoA code. Legacy Env paths
// (still using Env::cells_ pointer) remain for transition.
std::optional<types::EvalValue>
Evaluator::lookup_by_symid_chain(EnvId start, aura::ast::SymId s,
                                 const aura::ast::StringPool* query_pool)
    const { // Issue #2251: env_gen fence on parent walks. If the start
    // frame has a non-zero stamp that does NOT match current
    // env_gen, treat as foreign-generation (sibling region parent
    // restamped mid-walk). Empty-Env safe fallback: return
    // std::nullopt (caller treats as unbound). No silent use of
    // foreign-generation bindings.
    std::optional<types::EvalValue> result;
    const auto version_snap = env_frame_stale_floor();
    // Issue #6119: 沿 #4558 / #5523 模式改为逐跳单分片共享锁，替代一次锁全 64 分片。
    // 结构性写者（compact / truncate）会独占全部 64 分片，因此单跳共享锁在读当前帧期间
    // 足以排除并发缩容，且每跳在锁内重新校验 size() 以捕获跨跳发生的截断。
    // Issue #4072: do not use walk_env_frames here. That helper treats
    // INVALID_VERSION as !OK and aborts the chain, and a visitor that
    // only checks version_ < snap never sees INVALID_VERSION (uint64
    // max). Skip the invalid frame and keep walking parents.
    EnvId cur = start;
    std::size_t hops = 0;
    const auto hop_cap = env_frames_.size() + 1;
    while (cur != NULL_ENV_ID && hops < hop_cap) {
        std::shared_lock<std::shared_mutex> hop_rlock(
            env_frame_shards_[env_frame_shard_index(cur)].mu);
        if (static_cast<std::size_t>(cur) >= env_frames_.size())
            break;
        const EnvFrame& fr = env_frames_[cur];
        if (hops == 0 && fr.env_gen_stamp_ != 0 && fr.env_gen_stamp_ != env_generation_) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->env_gen_fence_reject_total.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        // Issue #4351/#4352: skip SymId-only frames whose keys were
        // interned in a different pool than the query (raw-id cross-pool
        // match = collision). Their string bindings (if any) were already
        // consulted by the caller's string walk.
        const bool sym_pool_ok = (query_pool == nullptr) || (fr.pool_ == query_pool);
        if (fr.version_ == INVALID_VERSION) {
            bump_envframe_version_mismatch_in_walk();
            cur = fr.parent_id;
            ++hops;
            continue;
        }
        // Issue #264: frames stamped before the current mutation epoch.
        // Issue #4099: skip the frame and continue at parent_id, same
        // as INVALID_VERSION. Refreshing without rewriting bindings
        // returned a pre-compact cell index as if the frame were current.
        if (fr.version_ < version_snap) {
            bump_envframe_version_mismatch_in_walk();
            refresh_stale_frame_in_walk(cur, "lookup_by_symid_chain");
            cur = fr.parent_id;
            ++hops;
            continue;
        }
        auto v = sym_pool_ok ? fr.lookup_local_by_symid(s) : std::nullopt;
        if (!v.has_value() && !fr.export_views_.empty()) {
            const auto* resolve_pool = query_pool ? query_pool : fr.pool_;
            if (resolve_pool) {
                const auto name = resolve_pool->resolve(s);
                if (!name.empty())
                    v = fr.lookup_export_views(name);
            }
        }
        if (v.has_value()) {
            auto val = *v;
            if (is_cell(val)) {
                auto idx = as_cell_id(val);
                aura::util::thread_fence(std::memory_order_acquire);
                const auto n = cells_.size();
                if (idx < n)
                    result = cells_[idx];
                else
                    result = val;
            } else {
                result = std::move(val);
            }
            break;
        }
        cur = fr.parent_id;
        ++hops;
    }
    return result;
}

// Issue #5969: name-keyed parent-chain lookup returning the raw binding.
// Mirrors lookup_by_symid_chain's fence / per-hop shard-lock protocol, but does
// NOT dereference a cell sentinel: the TW native tier passes the loop env
// prefix through to the JIT, and the self binding must stay a cell so the
// snapshot's CellGet rewrite can find it.
std::optional<types::EvalValue> Evaluator::lookup_raw_by_name_chain(EnvId start,
                                                                    std::string_view name) const {
    std::optional<types::EvalValue> result;
    const auto version_snap = env_frame_stale_floor();
    EnvId cur = start;
    std::size_t hops = 0;
    const auto hop_cap = env_frames_.size() + 1;
    while (cur != NULL_ENV_ID && hops < hop_cap) {
        std::shared_lock<std::shared_mutex> hop_rlock(
            env_frame_shards_[env_frame_shard_index(cur)].mu);
        if (static_cast<std::size_t>(cur) >= env_frames_.size())
            break;
        const EnvFrame& fr = env_frames_[cur];
        if (hops == 0 && fr.env_gen_stamp_ != 0 && fr.env_gen_stamp_ != env_generation_) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->env_gen_fence_reject_total.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        if (fr.version_ == INVALID_VERSION) {
            bump_envframe_version_mismatch_in_walk();
            cur = fr.parent_id;
            ++hops;
            continue;
        }
        if (fr.version_ < version_snap) {
            bump_envframe_version_mismatch_in_walk();
            refresh_stale_frame_in_walk(cur, "lookup_raw_by_name_chain");
            cur = fr.parent_id;
            ++hops;
            continue;
        }
        auto v = fr.lookup_local_name_only(name);
        if (!v.has_value() && !fr.export_views_.empty())
            v = fr.lookup_export_views(name);
        if (v.has_value()) {
            result = *v;
            break;
        }
        cur = fr.parent_id;
        ++hops;
    }
    return result;
}

// Issue #2268: Ref-returning parent-chain lookup. Returns the
// EnvFrameRef of the first frame whose bindings_symid_
// contains s (closest frame wins, shadowing semantics match
// lookup_by_symid_chain). The caller can then
// resolve_if_valid() at use-site time to detect stamp drift
// between capture and use.
std::optional<EnvFrameRef> Evaluator::lookup_by_symid_chain_ref(EnvId start,
                                                                aura::ast::SymId s) const {
    std::optional<EnvFrameRef> result;
    EnvId cur = start;
    std::size_t hops = 0;
    const auto hop_cap = env_frames_.size() + 1;
    while (cur != NULL_ENV_ID && hops < hop_cap) {
        std::shared_lock<std::shared_mutex> hop_rlock(
            env_frame_shards_[env_frame_shard_index(cur)].mu);
        const auto r = resolve_env_frame_detailed_assume_env_frame_locks(cur);
        if (!r)
            break;
        const EnvFrame& fr = *r.frame();
        if (hops == 0 && fr.env_gen_stamp_ != 0 && fr.env_gen_stamp_ != env_generation_) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->env_gen_fence_reject_total.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        auto v = fr.lookup_local_by_symid(s);
        if (v.has_value()) {
            result = EnvFrameRef(cur, fr.env_gen_stamp_);
            break;
        }
        cur = fr.parent_id;
        ++hops;
    }
    // Issue #2360: track the held lookup Ref for densify/steal.
    if (result.has_value())
        (void)register_live_env_frame_ref(*result);
    return result;
}

// Issue #2268: EnvFrameRef use-site fence methods. Default-
// constructed refs (NULL_ENV_ID + stamp 0) are always
// invalid; capture-time refs compare captured stamp to
// current env_generation_ + verify the index is in-range.
// Read-only callers use still_valid(); fail-closed callers
// use use_site_check() / resolve_if_valid() which bump
// env_gen_use_site_reject_total on failure.
bool EnvFrameRef::still_valid(Evaluator const& ev) const noexcept {
    if (index == NULL_ENV_ID)
        return false;
    if (index < 0 || static_cast<std::size_t>(index) >= ev.env_frames_size())
        return false;
    if (env_gen_stamp != 0 && env_gen_stamp != ev.env_generation())
        return false;
    // Issue #3021: INVALID_VERSION / tombstoned frame is not a live
    // use-site (same skip as scan_skip_freed). Thin resolve_env_frame
    // still returns the in-range pointer; is_env_frame_invalid is
    // the terminal-tombstone predicate.
    if (ev.is_env_frame_invalid(index))
        return false;
    return true;
}

bool EnvFrameRef::use_site_check(Evaluator const& ev) const noexcept {
    if (still_valid(ev))
        return true;
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
        m->env_gen_use_site_reject_total.fetch_add(1, std::memory_order_relaxed);
    return false;
}

std::optional<EnvFrame const*> EnvFrameRef::resolve_if_valid(Evaluator const& ev) const noexcept {
    if (!use_site_check(ev))
        return std::nullopt;
    if (const EnvFrame* p = ev.resolve_env_frame(index))
        return p;
    // Index is in-range per still_valid, but resolve_env_frame
    // returned nullptr — bump the use-site reject counter and
    // report invalid (defensive against OOB race).
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
        m->env_gen_use_site_reject_total.fetch_add(1, std::memory_order_relaxed);
    return std::nullopt;
}

// Issue #4536: run the dual-path consistency update under the frame's
// shard lock — resolve_env_frame_mut's pointer escapes that lock on
// return, and compact's deque move (steal repair, no MBG) invalidates it
// before ensure_dual_path_consistent() derefs.
void Evaluator::ensure_env_frame_dual_path_consistent(EnvId id) noexcept {
    if (id == NULL_ENV_ID)
        return;
    std::shared_lock<std::shared_mutex> rlock(
        env_frame_shards_[env_frame_shard_index(id)].mu); // Issue #3900
    if (id >= env_frames_.size())
        return;
    (void)env_frames_[id].ensure_dual_path_consistent();
}

// Issue #2295: ownership transfer protocol.
// transfer_to restamps dst from the live env_generation_, moves the
// index, clears *this. Prefer this over a silent generation bump when
// a live Ref is observed at steal / remount sites.
void EnvFrameRef::transfer_to(Evaluator& ev, EnvFrameRef& dst) noexcept {
    if (!has_ownership()) {
        dst = invalid();
        return;
    }
    // OOB / truncated source → drop rather than mint a dangling dst.
    if (index < 0 || static_cast<std::size_t>(index) >= ev.env_frames_size()) {
        drop(ev);
        dst = invalid();
        return;
    }
    const EnvId moved = index;
    dst = EnvFrameRef(moved, ev.env_generation());
    index = NULL_ENV_ID;
    env_gen_stamp = 0;
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
        m->envframe_ownership_transfer_total.fetch_add(1, std::memory_order_relaxed);
    // Dual-path update on the live frame (string/SymId parity).
    // Issue #4536: under the frame's shard lock — the resolve_mut pointer
    // escapes the lock on return; compact's deque move must not race the
    // ensure.
    ev.ensure_env_frame_dual_path_consistent(moved);
}

// drop: tombstone the source Ref, bump drop metric, run a skip-freed
// ownership scan. When the Ref was already stale at drop time, also
// bump env_gen_use_site_reject_total so AC1 observability holds
// (truncate → use-site fails → explicit drop → scan + reject).
void EnvFrameRef::drop(Evaluator& ev) noexcept {
    if (!has_ownership())
        return;
    const bool was_valid = still_valid(ev);
    index = NULL_ENV_ID;
    env_gen_stamp = 0;
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
        m->envframe_ownership_drop_total.fetch_add(1, std::memory_order_relaxed);
        // Stale-at-drop: caller held dual-path ownership past gen bump.
        if (!was_valid)
            m->env_gen_use_site_reject_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Ownership-exit scan (same shape as EnvFrameLifetimeGuard exit):
    // skip freed/tombstoned linear captures without full boundary.
    (void)ev.scan_live_closures_for_linear_captures(/*mark_invalid=*/true,
                                                    /*only_if_moved=*/true);
}

// Issue #2360 / #2362: production live EnvFrameRef set.
// register stores a stable slot; densify + steal iterate and
// transfer_to / drop under sync_live_env_frame_refs_ownership.
EnvFrameRef* Evaluator::register_live_env_frame_ref(EnvFrameRef ref) const noexcept {
    if (!ref.has_ownership())
        return nullptr;
    std::scoped_lock<std::mutex> lock(live_env_frame_refs_mtx_);
    // Bounded retention (mirrors cow_boundary_pinned_refs_ drop-oldest).
    if (live_env_frame_ref_slots_.size() >= kMaxLiveEnvFrameRefs)
        live_env_frame_ref_slots_.pop_front();
    live_env_frame_ref_slots_.push_back(ref);
    auto* slot = &live_env_frame_ref_slots_.back();
    // Issue #2498: register a drop callback with the current Fiber so
    // that on hard-reclaim (JoinStatus::Reclaimed path) the global table
    // entry is released without touching the body's running stack. The
    // body's local stack copies remain valid; only the global table
    // entries (which the body isn't directly accessing) are released.
    // Off-stack / host-thread (g_current_fiber == nullptr) registrations
    // are unchanged — lifetime is tied to the Evaluator, not a Fiber.
    // capture-by-value via std::function is safe: the callback only runs
    // before the Fiber is destroyed, and the Evaluator outlives all fibers
    // in production (scheduler teardown ensures fibers stop first).
    if (auto* f = aura::serve::g_current_fiber) {
        f->register_orphan_root_release(
            [this, slot]() noexcept { this->unregister_live_env_frame_ref(slot); });
    }
    return slot;
}

void Evaluator::unregister_live_env_frame_ref(EnvFrameRef* p) const noexcept {
    if (!p)
        return;
    std::scoped_lock<std::mutex> lock(live_env_frame_refs_mtx_);
    for (auto it = live_env_frame_ref_slots_.begin(); it != live_env_frame_ref_slots_.end(); ++it) {
        if (&*it == p) {
            live_env_frame_ref_slots_.erase(it);
            return;
        }
    }
}

EnvFrameRef* Evaluator::inject_live_env_frame_ref_for_test(EnvFrameRef ref) noexcept {
    return register_live_env_frame_ref(ref);
}

std::size_t Evaluator::live_env_frame_ref_count() const noexcept {
    std::scoped_lock<std::mutex> lock(live_env_frame_refs_mtx_);
    std::size_t n = 0;
    for (const auto& r : live_env_frame_ref_slots_) {
        if (r.has_ownership())
            ++n;
    }
    return n;
}

std::vector<EnvFrameRef*> Evaluator::live_env_frame_refs() noexcept {
    std::scoped_lock<std::mutex> lock(live_env_frame_refs_mtx_);
    std::vector<EnvFrameRef*> out;
    out.reserve(live_env_frame_ref_slots_.size());
    for (auto& r : live_env_frame_ref_slots_) {
        if (r.has_ownership())
            out.push_back(&r);
    }
    return out;
}

// Issue #2362: shared densify + fiber-steal ownership protocol.
//   - empty live set → return immediately (Soft / no-hold free)
//   - still_valid → no-op (no transfer/drop atomics)
//   - OOB / reclaimed → drop
//   - generation advanced (in-range, stamp lag) → transfer_to restamp
//
// Holds live_env_frame_refs_mtx_ for the whole pass so concurrent
// register cannot pop_front a slot under our feet. transfer_to/drop
// must not re-enter this mutex (leaf lock; they only touch metrics +
// dual-path / linear scan).
void Evaluator::sync_live_env_frame_refs_ownership() noexcept {
    std::scoped_lock<std::mutex> lock(live_env_frame_refs_mtx_);
    if (live_env_frame_ref_slots_.empty())
        return; // Soft / no-hold: free
    for (auto& r : live_env_frame_ref_slots_) {
        if (!r.has_ownership())
            continue;
        if (r.still_valid(*this))
            continue; // already clean at current gen
        // Not valid: OOB/reclaimed or gen advanced.
        // transfer_to: OOB → drop; in-range → restamp into dst.
        EnvFrameRef restamped;
        r.transfer_to(*this, restamped);
        r = restamped; // invalid if dropped; restamped if transferred
    }
    // Prune empty slots (post-drop).
    auto it = live_env_frame_ref_slots_.begin();
    while (it != live_env_frame_ref_slots_.end()) {
        if (!it->has_ownership())
            it = live_env_frame_ref_slots_.erase(it);
        else
            ++it;
    }
}

// Issue #2340 / #2360 / #2362: post-densify ownership-exit scan.
// Real transfer/drop via sync_live_env_frame_refs_ownership; always
// bumps densify_ownership_scan_total so observability sees the site.
// Soft / empty set: empty early-out + one atomic.
void Evaluator::scan_live_env_frame_refs_after_densify() noexcept {
    sync_live_env_frame_refs_ownership();
    aura::core::envframe_lifetime::bump_envframe_lifetime_densify_ownership_scan_total();
}

// Issue #2365: dual-epoch closed-loop after densify (step 5 of the
// densify-success order). Shared lock so concurrent readers can still
// resolve; ensure_dual_path_consistent is const and bumps desync
// counters on drift. Empty / all-INVALID → true (vacuous).
bool Evaluator::revalidate_dual_epoch_after_densify() noexcept {
    const auto desync0 = envframe_desync_detected_.load(std::memory_order_relaxed);
    std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        rlock[ef_i] =
            std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
    if (env_frames_.empty())
        return true;
    bool ok = true;
    for (const auto& fr : env_frames_) {
        if (fr.version_ == INVALID_VERSION)
            continue;
        if (!fr.ensure_dual_path_consistent())
            ok = false;
    }
    const auto desync1 = envframe_desync_detected_.load(std::memory_order_relaxed);
    return ok && (desync1 == desync0);
}

// Issue #2368 / #2376: force densify remap-context pairing. Single Moving-
// success entry that encodes the permanent order so future changes cannot
// skip or reorder into a partial-remap window:
//   1 RootRemap probe (remaps already ran inside densify)
//   2 EnvFrame live-ref transfer  (last-call envframe_ok — #2361/#2376)
//   3 closure remount scan        (last-call fail delta — #2365/#2376)
//   4 dual-epoch restamp (always last before report axes)
// Soft densify never calls this (Phase 5 leaves axes vacuous true).
// Issue #2376: axes are always last-call (never cumulative process fails;
// never trivial true under Moving). Fail codes published for Agent debug.
aura::core::densify_consistency::DensifyRemapPairingResult
Evaluator::force_densify_remap_pairing() noexcept {
    using aura::core::densify_consistency::DensifyRemapPairingResult;
    using aura::core::densify_consistency::kDensifyClosureFailCaptureRemap;
    using aura::core::densify_consistency::kDensifyClosureFailDualEpoch;
    using aura::core::densify_consistency::kDensifyEnvframeFailDualEpoch;
    using aura::core::densify_consistency::kDensifyEnvframeFailOwnershipScan;
    using aura::core::densify_consistency::kDensifyFailNone;
    DensifyRemapPairingResult r;
    r.forced = true;

    // (1) RootRemap last-call probe — densify's run_root_remap_pass result.
    r.root_remap_ok = !last_root_remap_any_fail();

    // (2) EnvFrame live-ref ownership transfer (#2360/#2362) — last-call.
    using aura::core::envframe_lifetime::envframe_lifetime_densify_ownership_scan_fail_total;
    using aura::core::envframe_lifetime::envframe_lifetime_densify_ownership_scan_total;
    const auto scan0 = envframe_lifetime_densify_ownership_scan_total();
    const auto fail0 = envframe_lifetime_densify_ownership_scan_fail_total();
    scan_live_env_frame_refs_after_densify();
    const auto scan1 = envframe_lifetime_densify_ownership_scan_total();
    const auto fail1 = envframe_lifetime_densify_ownership_scan_fail_total();
    const bool env_scan_ok = (scan1 > scan0) && (fail1 == fail0);

    // (3) closure remount: last-call fail delta (not process-lifetime).
    const auto cl_fail0 = get_closure_capture_cell_remap_fail_total();
    (void)scan_live_closures_for_linear_captures(/*mark_invalid=*/true,
                                                 /*only_if_moved=*/true);
    const auto cl_fail1 = get_closure_capture_cell_remap_fail_total();
    const bool cl_ok = (cl_fail1 == cl_fail0);

    // (4) dual-epoch restamp — always last under densify generation stamp.
    r.dual_epoch_ok = revalidate_dual_epoch_after_densify();

    // Axes from real last-call probes; dual-epoch feeds remount + envframe.
    r.envframe_ok = env_scan_ok && r.dual_epoch_ok;
    r.closure_remount_ok = cl_ok && r.dual_epoch_ok;

    // Issue #2376: publish fail codes with last-call axes (Phase 5 also
    // notes overall ok after linear_type composition).
    std::uint8_t env_code = kDensifyFailNone;
    if (!env_scan_ok)
        env_code = kDensifyEnvframeFailOwnershipScan;
    else if (!r.dual_epoch_ok)
        env_code = kDensifyEnvframeFailDualEpoch;
    std::uint8_t cl_code = kDensifyFailNone;
    if (!cl_ok)
        cl_code = kDensifyClosureFailCaptureRemap;
    else if (!r.dual_epoch_ok)
        cl_code = kDensifyClosureFailDualEpoch;
    aura::core::densify_consistency::note_last_densify_envframe_ok(r.envframe_ok, env_code);
    aura::core::densify_consistency::note_last_densify_closure_remount_ok(r.closure_remount_ok,
                                                                          cl_code);
    // Issue #3612: a densify pairing fail is the same remount-last-zero
    // outcome the JIT residual walks strip for (#3548) — this path only
    // published the health atomic, so a still-green TypeLinearCommitProof
    // stayed servable until the next outermost restamp (silent
    // linear_fast_path_ok). Share the existing strip: Quiet outcome +
    // invalidate_gen advance, no process-global Reject (#3510-residual),
    // no second proof model. Soft never enters the pairing (Moving-only;
    // Soft leaves axes vacuous true — AC3) and the helper self-gates
    // Soft / Off to observe-only.
    if (!r.closure_remount_ok && (typed_audit::production_defaults_active() ||
                                  typed_audit::get_strategy() == typed_audit::AuditStrategy::Full))
        typed_audit::strip_green_face_on_remount_last_zero();
    return r;
}

void Evaluator::walk_env_frame_roots(std::vector<std::int64_t>& pair_roots_out,
                                     std::vector<std::int64_t>& closure_roots_out) const {
    // De-dup: a pair/closure may be bound in multiple envs.
    // Using a small set per pass; if the size grows beyond
    // a threshold, we fall back to dedup-after-the-fact
    // (mark vectors also de-dup via the set() semantic).
    // For now, just always set — the GC's mark_env_frame_roots
    // is idempotent (set() is a no-op if already set).
    const auto version_snap = env_frame_stale_floor();
    // Hold the shared lock across the iteration so refresh_stale_frame_in_walk
    // can safely bump the frame's version_ (same precondition as
    // materialize_call_env + lookup_by_symid_chain).
    std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
    for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
        rlock[ef_i] =
            std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
    for (EnvId cur = 0; cur < env_frames_.size(); ++cur) {
        const EnvFrame& fr = env_frames_[cur];
        // Issue #1903: skip frames marked INVALID_VERSION (post-rollback
        // / doomed transaction). These are never walk-safe: their bindings
        // may reference AST nodes / pool strings that no longer exist.
        // The legacy [#356] fallback in materialize_call_env returns an
        // empty Env for these; the GC walk must match - never include
        // an INVALID_VERSION frame's roots in the mark set.
        if (fr.version_ == INVALID_VERSION) {
            bump_envframe_gc_walk_safe_skips();
            continue;
        }
        // Issue #543: skip frames stamped before the current
        // mutation epoch (stale under concurrent mutate/compact).
        // Bumping gc_walk_safe_skips_ lets
        // (query:envframe-dualpath-stats) report how many
        // frames the GC walk safely skipped. Stats-only
        // (relaxed-ordering); doesn't affect control flow.
        if (fr.version_ < version_snap) {
            bump_envframe_gc_walk_safe_skips();
            // Issue #355: refresh the stale frame (bump its
            // version_ + emit the [#242 warning] gated behind
            // AURA_VERBOSE_ENVFRAME) so the GC walk surfaces
            // the same staleness diagnostic that
            // materialize_call_env + lookup_by_symid_chain do.
            refresh_stale_frame_in_walk(cur, "walk_env_frame_roots");
            continue;
        }
        // Issue #1903 / #2116: dual-path consistency check (length parity +
        // linear-ownership SoA + content when pool_ set). Routes through
        // the canonical EnvFrame helper which bumps the dedicated
        // observability counters via the frame's owner_ back-pointer.
        // Hard mode (default): skip roots from desynced frames — never
        // silent walk half-consistent bindings (AC2). Soft: legacy walk.
        bool dual_ok = true;
        if (fr.owner())
            dual_ok = fr.ensure_dual_path_consistent();
        else if (fr.bindings_.size() != fr.bindings_symid_.size()) {
            dual_ok = false;
            bump_envframe_desync_detected();
        }
        if (!dual_ok) {
            bump_envframe_gc_stale_desync_hit();
            if (envframe_dual_path_desync_is_hard()) {
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                    m->dual_path_desync_gc_walk_skipped_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                    m->dual_path_desync_hard_fail_total.fetch_add(1, std::memory_order_relaxed);
                }
                bump_envframe_gc_walk_safe_skips();
                continue; // AC2: no silent walk of desynced frame
            }
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                m->dual_path_desync_soft_continue_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Soft: fall through to walk roots (legacy).
        }
        // Issue #1903: prefer bindings_symid_ for GC root discovery
        // (the SymId-keyed array is the canonical primary store per
        // the Phase 2.3 migration; bindings_ is the legacy secondary).
        // Fall back to bindings_ only when symid is empty (rare; only
        // happens when no pool was set at bind time) and bump the
        // legacy-fallback counter so dashboards can monitor how often
        // the legacy path is exercised.
        if (!fr.bindings_symid_.empty()) {
            for (const auto& [sym, val] : fr.bindings_symid_) {
                (void)sym;
                if (is_pair(val))
                    pair_roots_out.push_back(static_cast<std::int64_t>(as_pair_idx(val)));
                else if (is_closure(val))
                    closure_roots_out.push_back(static_cast<std::int64_t>(as_closure_id(val)));
            }
        } else if (!fr.bindings_.empty()) {
            bump_envframe_gc_walk_legacy_fallback_uses();
            for (const auto& [name, val] : fr.bindings_) {
                (void)name;
                if (is_pair(val))
                    pair_roots_out.push_back(static_cast<std::int64_t>(as_pair_idx(val)));
                else if (is_closure(val))
                    closure_roots_out.push_back(static_cast<std::int64_t>(as_closure_id(val)));
            }
        }
    }
}
// ── Issue #145: EnvView / ClosureView impls ──────────────────
//
// make_env_view: zero-copy view over Env's bindings vectors.
// Issue #1868: spans dangle if env is mutated (vector realloc on
// bind*). Not locked — same Env single-writer contract as #1861.
// Callers must not retain the view across bind / replace on `env`.
// See EnvView class comment (evaluator.ixx) for the full contract.
EnvView make_env_view(const Env& env) {
    EnvView v;
    v.string_bindings = env.bindings();
    // The SymId-keyed array is private; access via a const
    // accessor friend. We add the accessor below.
    v.symid_bindings = env.bindings_symid();
    v.parent = env.parent();
    return v;
}

// Issue #1869 / #2650: share aura_env_lookup_depth_slot / MAX_ENV_DEPTH with Env::lookup
// so a cyclic parent Env graph cannot stack-overflow via EnvView.
// parent is const Env* — fallthrough uses Env::{lookup,lookup_by_*}
// which also enter the same counter (one hop per frame, #1858).
std::optional<EvalValue> EnvView::lookup(const std::string& name) const {
    if (!env_lookup_enter())
        return std::nullopt;
    EnvLookupDepthGuard dec(true);
    for (auto it = string_bindings.rbegin(); it != string_bindings.rend(); ++it)
        if (it->first == name)
            return it->second;
    return parent ? parent->lookup(name) : std::nullopt;
}

std::optional<EvalValue> EnvView::lookup_by_intern(const std::string& n,
                                                   const aura::ast::StringPool* pool) const {
    // Mirror Env::lookup_by_intern: intern via the resolved
    // pool, route through lookup_by_symid, return local
    // symid_bindings lookup if not found, then fall through
    // to the parent walk. EnvView has no primitive/ADT
    // fallbacks (those live on Env, not EnvView), so the
    // behavior matches EnvView::lookup for the "name not
    // found" case: nullopt.
    // Issue #1869: depth-guard entry (same as lookup / lookup_by_symid).
    if (!env_lookup_enter())
        return std::nullopt;
    EnvLookupDepthGuard dec(true);
    if (!pool)
        return std::nullopt; // EnvView: no fallback pool
    auto sym = pool->intern(n);
    for (auto it = symid_bindings.rbegin(); it != symid_bindings.rend(); ++it)
        if (it->first == sym)
            return it->second;
    return parent ? parent->lookup_by_intern(n, pool) : std::nullopt;
}

std::optional<EvalValue> EnvView::lookup_by_symid(aura::ast::SymId s) const {
    // Issue #1869: depth-guard entry (see EnvView::lookup).
    if (!env_lookup_enter())
        return std::nullopt;
    EnvLookupDepthGuard dec(true);
    for (auto it = symid_bindings.rbegin(); it != symid_bindings.rend(); ++it)
        if (it->first == s)
            return it->second;
    return parent ? parent->lookup_by_symid(s) : std::nullopt;
}

// Issue #1870 / #1888 / #1926 / #1929: zero-copy ClosureView.
// params span + name string_view + flat/pool/owner_arena raw pointers dangle
// if the Closure is moved/freed. Same lifetime class as EnvView (#1868).
// #1888/#1929/#1954: reject tombstoned sources; stamp source_lifetime_version
// for is_closure_view_valid(view, cl) revalidation after concurrent GC/move.
// #1926 dual-epoch (bridge) + #1929/#1954 unified hot-update Closure Bridge AC.
// See ClosureView comment in evaluator.ixx.
ClosureView make_invalid_closure_view() noexcept {
    return ClosureView{};
}

void invalidate_closure_lifetime(Closure& cl) noexcept {
    cl.tombstone_for_views();
}

bool is_closure_view_valid(const ClosureView& v) noexcept {
    return v.live && v.source_lifetime_version != 0;
}

bool is_closure_view_valid(const ClosureView& v, const Closure& cl) noexcept {
    if (!v.live || v.source_lifetime_version == 0)
        return false;
    if (!cl.lifetime_valid_for_views()) {
        // Issue #1926: live map entry tombstoned after view creation.
        g_closure_view_invalid_access_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (v.source_lifetime_version != cl.lifetime_version) {
        // Issue #1947 / #1926: lifetime_version mismatch → concurrent move/GC/compact
        // between view creation and access. Bump invalid-access counter.
        g_closure_view_invalid_access_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Issue #1926: dual-epoch — bridge_epoch drift under compact/inval.
    if (v.source_bridge_epoch != 0 && cl.bridge_epoch != 0 &&
        v.source_bridge_epoch != cl.bridge_epoch) {
        g_closure_view_invalid_access_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Pointees nulled on tombstone — refuse if view still carries them but
    // source no longer does (should already fail lifetime_version).
    if (cl.flat == nullptr && v.flat != nullptr) {
        g_closure_view_invalid_access_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

const aura::ast::FlatAST* closure_view_flat(const ClosureView& v) noexcept {
    if (!is_closure_view_valid(v)) {
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    return v.flat;
}

const aura::ast::StringPool* closure_view_pool(const ClosureView& v) noexcept {
    if (!is_closure_view_valid(v)) {
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    return v.pool;
}

const aura::ast::ASTArena* closure_view_owner_arena(const ClosureView& v) noexcept {
    if (!is_closure_view_valid(v)) {
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    return v.owner_arena;
}

ClosureView make_closure_view(const Closure& cl) {
    // Issue #1888 / #1926 / #1929 / #1954: no raw pointer view from a
    // tombstoned / moved-from Closure. Also refuse lifetime_version==0 even
    // if pointers non-null (defensive against partial init). Callers under
    // concurrent mutation/GC/compact/fiber-steal must revalidate via
    // is_closure_view_valid(view, live_cl) or revalidate_closure_snapshot
    // before deref of flat/pool/owner_arena (or use safe accessors).
    // (aura_closure_is_freed is the C ABI id-based gate; C++ path uses
    // lifetime_version + tombstone_for_views instead — Issue #1954.)
    if (!cl.lifetime_valid_for_views() || cl.lifetime_version == 0) {
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        return make_invalid_closure_view();
    }
    ClosureView v;
    v.params = std::span<const aura::ast::SymId>(cl.params.data(), cl.params.size());
    v.body_id = cl.body_id;
    v.dotted = cl.dotted;
    v.flat = cl.flat;
    v.pool = cl.pool;
    // P0: no more cl.env; only env_id.
    v.env_id = cl.env_id;
    v.owner_arena = cl.owner_arena;
    v.name = cl.name;
    v.source_lifetime_version = cl.lifetime_version;
    v.source_bridge_epoch = cl.bridge_epoch; // Issue #1926 dual-epoch
    v.live = true;
    return v;
}

// Issue #4350: set! writes the capture-snapshot cell.
// materialize rides a shared snapshot instead of copying the frame,
// so the cell id is not in the call env. A hit shadows outer frames.
// Absent means the caller keeps walking.
static bool cap_snap_cell(const std::shared_ptr<const CapSnapshot>& root, std::string_view n,
                          std::optional<std::uint64_t>& cell_out) {
    cell_out.reset();
    for (const CapSnapshot* snap = root.get(); snap; snap = snap->parent.get()) {
        auto it = snap->name_index_.find(n);
        if (it != snap->name_index_.end()) {
            const auto& bound = snap->bindings_[it->second].second;
            if (is_cell(bound))
                cell_out = as_cell_id(bound);
            return true;
        }
        if (auto val =
                lookup_indexed_export_views(snap->export_views_, snap->export_view_index_, n)) {
            if (is_cell(*val))
                cell_out = as_cell_id(*val);
            return true;
        }
    }
    return false;
}

// ── Env::lookup_cell_ptr: returns EvalValue* ──────────────────
//
// Issue #145 Phase 2.2: parent walk migrates to
// walk_env_frames when owner_ + parent_id_ are set (SoA path).
// Legacy Env* walk preserved as fallback for stack-allocated
// Envs that aren't registered in env_frames_ (local eval scopes
// before Phase 2.6 ships the rename).
EvalValue* Env::lookup_cell_ptr(std::string_view n, std::vector<EvalValue>* cells) const {
    if (!cells)
        return nullptr;
    // Issue #4715 residual: a fiber body resolves a define through the
    // SHARED top env while a parent eval-current rekeys that env's
    // bindings (set_pool assigns bindings_symid_ under the exclusive
    // binding lock). The cell paths read the binding vectors directly,
    // so they need the shared half of that lock: without it the rekey
    // frees the vector under a live body (ASan heap-use-after-free in
    // find_symid_slot / lookup_cell_index, CI SIGSEGV in unordered_map).
    auto bind_guard = lock_bindings_shared();
    // 1. Local bindings (no walk needed).
    // Issue #2571: prefer binding_index_ / last append — multi-define
    // (begin with ≥2 defines) and loop re-entry may stack same-name
    // cells via bind(); set!/lookup must hit the newest cell so
    // `(define x 0)` + `(set! x …)` inside `(while …)` stay coherent.
    // Issue #5654: the local index may be only the param suffix. The
    // shared capture index still answers a free var in O(1). A miss
    // keeps the reverse scan (stale-index safety).
    if (auto slot = find_name_slot(n)) {
        if (is_cell(bindings_[*slot].second)) {
            auto ci = as_cell_id(bindings_[*slot].second);
            if (ci < cells->size())
                return &(*cells)[ci];
        }
        return nullptr;
    }
    // Issue #5838: find_name_slot already reverse-scanned when it owns no
    // index (small frame). With an index present, a miss is authoritative —
    // the #894/#4350 contract — so do not rescan K top-level defines for
    // every primitive reference.
    if (binding_index_.empty()) {
        for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it) {
            if (it->first == n) {
                if (is_cell(it->second)) {
                    auto ci = as_cell_id(it->second);
                    if (ci < cells->size())
                        return &(*cells)[ci];
                }
                return nullptr;
            }
        }
    }
    if (!export_views_.empty()) {
        if (auto v = lookup_export_views(n)) {
            if (is_cell(*v)) {
                auto ci = as_cell_id(*v);
                if (ci < cells->size())
                    return &(*cells)[ci];
            }
            return nullptr;
        }
    }
    // Issue #4350: set! writes the capture-snapshot cell.
    if (cap_snap_) {
        std::optional<std::uint64_t> snap_cell;
        if (cap_snap_cell(cap_snap_, n, snap_cell)) {
            if (!snap_cell || *snap_cell >= cells->size())
                return nullptr;
            return &(*cells)[*snap_cell];
        }
    }
    // Issue #4595: live top_ BEFORE the SoA walk for live-safe EMPTY
    // captures (see Env::lookup) — keeps set! writing the same (newest)
    // cell the read path returns.
    // Fiber-gated (#4595): see Env::lookup — host-thread only, and only
    // for truly-empty captures (symid-only snapshots keep capture order).
    // Issue #4595 (#4618): see Env::lookup — the consult is for a
    // MATERIALIZED capture env (no raw parent_); a stack child env resolves
    // set! lexically through parent_ first.
    // Issue #5059: both arrays empty, not just the legacy string mirror.
    const bool host_empty_capture4595 =
        aura::serve::g_current_fiber == nullptr && bindings_.empty() && bindings_symid_.empty();
    if (owner_ && parent_ == nullptr && host_empty_capture4595 && export_views_.empty() &&
        (!cap_snap_ ||
         ((cap_snap_->bindings_.empty() && cap_snap_->bindings_symid_.empty()) &&
          cap_snap_->export_views_.empty()) ||
         cap_snap_->live_safe_top)) {
        auto top_bind_guard = owner_->top_env().lock_bindings_shared(); // #4717
        // Issue #5838: the live top env answers from its O(1) name index;
        // a reverse scan here made every zero-capture free-var lookup O(K)
        // in the number of top-level defines.
        if (auto slot = owner_->top_env().find_name_slot(n)) {
            const auto& b = owner_->top_env().bindings_[*slot].second;
            if (is_cell(b)) {
                auto ci = as_cell_id(b);
                if (ci < cells->size())
                    return &(*cells)[ci];
            }
            return nullptr;
        }
    }
    // 2. Walk parent chain — prefer SoA walk via env_frames_
    //    when owner_ + parent_id_ are both set. Canonical path
    //    for registered Envs (top_, modules_, arena-allocated
    //    envs). Cache-friendly index lookup replaces pointer
    //    chase; shadowing semantics preserved (closest frame
    //    wins, walk_env_frames stops at first match).
    //
    //    Issue #286: snapshot defuse_version_ once at walk
    //    start, then skip frames whose version_ is older than
    //    the snapshot (the stale-frames check from #242). This
    //    keeps lookup behavior consistent with
    //    lookup_by_symid_chain (which already does the check).
    // Issue #5838: the shared top env is the live authority; its frame-0
    // parent is the stale module snapshot (see Env::lookup).
    if (owner_ && parent_id_ != NULL_ENV_ID && !is_shared_top_env()) {
        const auto version_snap = owner_->env_frame_stale_floor();
        EvalValue* result = nullptr;
        // Issue #355: take the shared lock for the duration of
        // the walk so refresh_stale_frame_in_walk can bump the
        // stale frame's version_ safely (consistent with
        // materialize_call_env + lookup_by_symid_chain +
        // walk_env_frame_roots). The shared lock also keeps the
        // frame reference alive across the visitor call.
        std::array<std::shared_lock<std::shared_mutex>, Evaluator::env_frame_shard_count()> rlock;
        for (std::size_t ef_i = 0; ef_i < Evaluator::env_frame_shard_count(); ++ef_i)
            rlock[ef_i] = std::shared_lock<std::shared_mutex>(
                owner_->env_frame_shard_mu(ef_i)); // Issue #3900
        // Issue #4529: locked-caller face — the full shard array is held
        // above; per-hop re-locking would deadlock under a waiting writer.
        owner_->walk_env_frames_locked_caller(parent_id_, [&](EnvId cur, const EnvFrame& f) {
            // Skip frames stamped before the current mutation epoch.
            if (f.version_ < version_snap) {
                // Issue #355: refresh the stale frame (bump
                // version_ + emit [#242 warning] gated behind
                // AURA_VERBOSE_ENVFRAME) so this parent walk
                // path surfaces the same staleness diagnostic
                // as materialize_call_env.
                owner_->refresh_stale_frame_in_walk(cur, "Env::lookup_cell_ptr");
                return true; // continue walking past the stale frame
            }
            // 保持原有前向扫描（首个匹配即停）语义；此处不改用反向的索引查找。
            for (auto& b : f.bindings_) {
                if (b.first == n) {
                    if (is_cell(b.second)) {
                        auto ci = as_cell_id(b.second);
                        if (ci < cells->size())
                            result = &(*cells)[ci];
                    }
                    return false; // stop walking
                }
            }
            return true;
        });
        if (result)
            return result;
        // Fall through to parent_ walk + live top_ (#2870) — do not return
        // early: let* free-var cells may live only on the parent_ Env chain.
    }
    // 3. Legacy pointer walk (preserved for unregistered Envs).
    //    Same shadowing semantics: closest frame wins.
    for (auto* p = parent_; p; p = p->parent_) {
        for (auto& b : p->bindings_) {
            if (b.first == n) {
                if (is_cell(b.second)) {
                    auto ci = as_cell_id(b.second);
                    if (ci < cells->size())
                        return &(*cells)[ci];
                }
                return nullptr;
            }
        }
        // Issue #4781: the hop's delegated capture (see Env::lookup).
        if (p->cap_snap_) {
            std::optional<std::uint64_t> snap_cell;
            if (cap_snap_cell(p->cap_snap_, n, snap_cell)) {
                if (snap_cell && *snap_cell < cells->size())
                    return &(*cells)[*snap_cell];
                return nullptr;
            }
        }
    }
    // 4. Issue #2870 / #2566: live top_ free-var cells after parent miss
    //    (named-let free-var set! of top-level define; empty materialize).
    if (owner_) {
        auto top_bind_guard = owner_->top_env().lock_bindings_shared(); // #4717
        // Issue #5838: O(1) top name index instead of a K-binding scan.
        if (auto slot = owner_->top_env().find_name_slot(n)) {
            const auto& b = owner_->top_env().bindings_[*slot].second;
            if (is_cell(b)) {
                auto ci = as_cell_id(b);
                if (ci < cells->size())
                    return &(*cells)[ci];
            }
            return nullptr;
        }
        if (auto v = owner_->top_env().lookup_export_views(n)) {
            if (is_cell(*v)) {
                auto ci = as_cell_id(*v);
                if (ci < cells->size())
                    return &(*cells)[ci];
            }
            return nullptr;
        }
    }
    return nullptr;
}

// ── Env::lookup_cell_index: returns uint64_t (stable) ─────────────
//
// Issue #145 Phase 2.2: same dual-path pattern as
// lookup_cell_ptr. SoA walk via env_frames_ when registered,
// legacy pointer walk otherwise.
std::optional<std::uint64_t> Env::lookup_local_cell_index_symid(aura::ast::SymId s) const {
    // Issue #5740: local-only fast path for set!. The SymId comes from the
    // same pool as this call frame's bindings, so no StringPool::intern and
    // no top-env walk is needed. A shared top env still takes its binding
    // lock inside lock_bindings_shared (the same guard the string path uses).
    if (s == aura::ast::INVALID_SYM || bindings_symid_.empty())
        return std::nullopt;
    auto guard = lock_bindings_shared();
    if (auto slot = find_symid_slot(s)) {
        if (types::is_cell(bindings_symid_[*slot].second))
            return static_cast<std::uint64_t>(types::as_cell_id(bindings_symid_[*slot].second));
    }
    return std::nullopt;
}

std::optional<std::uint64_t> Env::lookup_cell_index(std::string_view n) const {
    // Issue #4715 AC2: a binding the open overlay captured as a private cell
    // resolves to THAT cell, so set! / IR cell loads inside the fiber stay
    // private. Fast path: one thread_local load.
    if (primitives_detail::t_fiber_cow_overlay_depth != 0 && owner_ != nullptr) {
        if (auto cell = primitives_detail::fiber_cow_overlay_env_cell(*owner_, n))
            return cell;
    }
    // Issue #4715 residual: see lookup_cell_ptr. A live fiber body reads
    // the shared top env's binding vectors while eval-current's set_pool
    // rekeys them; take the shared binding lock for the reads below.
    auto bind_guard = lock_bindings_shared();
    // 1. Local bindings (string path) — newest wins (#2571).
    // Forward scan used to return the first (oldest) cell when
    // multi-define re-bound the same name in a while body; set!
    // then mutated the stale cell while Variable read the new one
    // (inner loop counters freeze or spin forever).
    // Issue #5654: param-suffix index, then the shared capture index.
    // A miss keeps the reverse scan below.
    if (auto slot = find_name_slot(n)) {
        if (is_cell(bindings_[*slot].second))
            return as_cell_id(bindings_[*slot].second);
        return std::nullopt;
    }
    // Issue #5838: see lookup_cell_ptr — an indexed miss is authoritative.
    if (binding_index_.empty()) {
        for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it) {
            if (it->first == n) {
                if (is_cell(it->second))
                    return as_cell_id(it->second);
                return std::nullopt;
            }
        }
    }
    // 1b. Issue #1482: SymId PRIMARY when string bindings empty
    // (materialize may only have rehydrated bindings_symid_).
    if (pool_ && !bindings_symid_.empty()) {
        auto s = pool_.load(std::memory_order_acquire)->intern(n);
        // Issue #5654: same shared-index hit as the string path.
        if (auto slot = find_symid_slot(s)) {
            if (is_cell(bindings_symid_[*slot].second))
                return as_cell_id(bindings_symid_[*slot].second);
            return std::nullopt;
        }
        if (symid_index_.empty()) {
            for (auto it = bindings_symid_.rbegin(); it != bindings_symid_.rend(); ++it) {
                if (it->first == s) {
                    if (is_cell(it->second))
                        return as_cell_id(it->second);
                    return std::nullopt;
                }
            }
        }
    }
    if (!export_views_.empty()) {
        if (auto v = lookup_export_views(n)) {
            if (is_cell(*v))
                return as_cell_id(*v);
            return std::nullopt;
        }
    }
    // Issue #4350: set! writes the capture-snapshot cell.
    if (cap_snap_) {
        std::optional<std::uint64_t> snap_cell;
        if (cap_snap_cell(cap_snap_, n, snap_cell))
            return snap_cell;
    }
    // Issue #4595: live top_ BEFORE the SoA walk for live-safe EMPTY
    // captures (see Env::lookup) — keeps set! writing the same (newest)
    // cell the read path returns.
    // Fiber-gated (#4595): see Env::lookup — host-thread only, and only
    // for truly-empty captures (symid-only snapshots keep capture order).
    // Issue #4595 (#4618): see Env::lookup — the consult is for a
    // MATERIALIZED capture env (no raw parent_); a stack child env resolves
    // its cell lexically through parent_ first.
    // Issue #5059: both arrays empty, not just the legacy string mirror.
    const bool host_empty_capture4595 =
        aura::serve::g_current_fiber == nullptr && bindings_.empty() && bindings_symid_.empty();
    if (owner_ && parent_ == nullptr && host_empty_capture4595 && export_views_.empty() &&
        (!cap_snap_ ||
         ((cap_snap_->bindings_.empty() && cap_snap_->bindings_symid_.empty()) &&
          cap_snap_->export_views_.empty()) ||
         cap_snap_->live_safe_top)) {
        auto top_bind_guard = owner_->top_env().lock_bindings_shared(); // #4717
        // Issue #5838: the live top env answers from its O(1) name index.
        if (auto slot = owner_->top_env().find_name_slot(n)) {
            const auto& b = owner_->top_env().bindings_[*slot].second;
            if (is_cell(b))
                return as_cell_id(b);
            return std::nullopt;
        }
        if (auto v = owner_->top_env().lookup_export_views(n)) {
            if (is_cell(*v))
                return as_cell_id(*v);
            return std::nullopt;
        }
    }
    // 2. SoA walk via env_frames_ when registered
    // Issue #5838: the shared top env is the live authority; its frame-0
    // parent is the stale module snapshot (see Env::lookup).
    if (owner_ && parent_id_ != NULL_ENV_ID && !is_shared_top_env()) {
        const auto version_snap = owner_->env_frame_stale_floor();
        // Issue #5523: intern once for the whole SoA walk (the #4558
        // Env::lookup pattern) instead of once per hop under the shard locks.
        std::uint64_t hop_sym = aura::ast::INVALID_SYM;
        if (pool_) {
            hop_sym = static_cast<std::uint64_t>(pool_.load(std::memory_order_acquire)->intern(n));
        }
        // Issue #5523: per-hop shard lock, not all 16 shards per set!.
        // Structural writers take every shard unique, so the hop's shared
        // lock excludes a concurrent shrink while that frame is read; the
        // size check under the lock catches a truncate between hops.
        EnvId cur = parent_id_;
        std::size_t hops = 0;
        while (cur != NULL_ENV_ID && hops < MAX_ENV_DEPTH) {
            ++hops;
            std::shared_lock<std::shared_mutex> hop_rlock(
                owner_->env_frame_shard_mu(Evaluator::env_frame_shard_index(cur)));
            if (static_cast<std::size_t>(cur) >= owner_->env_frames_size())
                break;
            const EnvFrame& f = owner_->env_frame(cur);
            // Issue #355/#4122: a behind capture still owns the cell the
            // read path returns; refresh it under this hop's lock. A
            // non-cell on a behind frame does not shadow a parent cell.
            const bool behind = f.version_ < version_snap;
            if (behind)
                owner_->refresh_stale_frame_in_walk(cur, "Env::lookup_cell_index");
            if (!behind) {
                if (auto v = f.lookup_local_name_only(n)) {
                    if (is_cell(*v))
                        return as_cell_id(*v);
                    return std::nullopt;
                }
                // SymId path on parent frames (pool-local keys only, #4351).
                if (hop_sym != aura::ast::INVALID_SYM && !f.bindings_symid_.empty() &&
                    f.pool_ == pool_) {
                    if (auto v = f.lookup_local_by_symid(hop_sym)) {
                        if (is_cell(*v))
                            return as_cell_id(*v);
                        return std::nullopt;
                    }
                }
            } else {
                for (auto it = f.bindings_.rbegin(); it != f.bindings_.rend(); ++it) {
                    if (it->first == n) {
                        if (is_cell(it->second))
                            return as_cell_id(it->second);
                    }
                }
                if (hop_sym != aura::ast::INVALID_SYM && !f.bindings_symid_.empty() &&
                    f.pool_ == pool_) {
                    for (auto it = f.bindings_symid_.rbegin(); it != f.bindings_symid_.rend();
                         ++it) {
                        if (it->first == hop_sym) {
                            if (is_cell(it->second))
                                return as_cell_id(it->second);
                        }
                    }
                }
            }
            if (!f.export_views_.empty()) {
                if (auto v = f.lookup_export_views(n)) {
                    if (is_cell(*v))
                        return as_cell_id(*v);
                    if (!behind)
                        return std::nullopt;
                }
            }
            cur = f.parent_id;
        }
        // Fall through to parent_ walk + live top_ (#2870).
    }
    // 3. Legacy pointer walk (let*/named-let free-var cells often here)
    for (auto* p = parent_; p; p = p->parent_) {
        for (auto& b : p->bindings_) {
            if (b.first == n) {
                if (is_cell(b.second))
                    return as_cell_id(b.second);
                return std::nullopt;
            }
        }
        if (!p->export_views_.empty()) {
            if (auto v = p->lookup_export_views(n)) {
                if (is_cell(*v))
                    return as_cell_id(*v);
                return std::nullopt;
            }
        }
        // Issue #4781: the hop's delegated capture (see Env::lookup).
        if (p->cap_snap_) {
            std::optional<std::uint64_t> snap_cell;
            if (cap_snap_cell(p->cap_snap_, n, snap_cell))
                return snap_cell;
        }
    }
    // 4. Issue #2870 / #2566: live top_ free-var cells after parent miss.
    //    Named-let/letrec call envs use non-zero parent_id_; free-var set!
    //    of a top-level define was unbound while Variable read worked
    //    (Env::lookup hits live top_ at cur==0). Prefer parent_ above so
    //    let* locals shadow same-named top_ defines.
    if (owner_) {
        auto top_bind_guard = owner_->top_env().lock_bindings_shared(); // #4717
        // Issue #5838: O(1) top name/symid indexes instead of K-binding scans.
        if (auto slot = owner_->top_env().find_name_slot(n)) {
            const auto& b = owner_->top_env().bindings_[*slot].second;
            if (is_cell(b))
                return as_cell_id(b);
            return std::nullopt;
        }
        if (pool_) {
            auto s = pool_.load(std::memory_order_acquire)->intern(n);
            if (auto slot = owner_->top_env().find_symid_slot(s)) {
                const auto& b = owner_->top_env().bindings_symid_[*slot].second;
                if (is_cell(b))
                    return as_cell_id(b);
                return std::nullopt;
            }
        }
        if (auto v = owner_->top_env().lookup_export_views(n)) {
            if (is_cell(*v))
                return as_cell_id(*v);
            return std::nullopt;
        }
    }
    return std::nullopt;
}

} // namespace aura::compiler
