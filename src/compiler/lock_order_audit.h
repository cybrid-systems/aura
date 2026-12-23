#include "core/scale_constants.hh"
// lock_order_audit.h — Issue #1523 / #1388 / #2043 / #2316 / #2354 / #2557 / #3119
// canonical lock-order verifier.
//
// Canonical acquire order (never reverse):
//   Mailbox → Mutate → HotUpdate → Workspace → EnvFrames → CompactEnv → DepGraph
//   → Orphan → WaitMap → Joiner → OwnedFibers → FiberRegistry → Closures → Module
//
// Issue #2043 — linear ownership + GC window (soft/hard invalidate):
//   While Level::Mutate is held:
//     1. prepare_unified_invalidation_pre_cascade_ (linear scan + GC coord)
//     2. dual-epoch bump + live-closure expire
//     3. dirty cascade / re-lower (may take Workspace / DepGraph)
//     4. finalize_linear_gc_invalidation_window_ (scan + enforce +
//        sync_linear_roots + linear_ownership_epoch bump + root audit)
//   Apply / fiber steal / GC must observe a complete window: either
//   pre-bump state or post-finalize state — never half-updated linear
//   ownership_state with live apply.
//
// Issue #2131 — GcCoordScope phase machine (same order every path):
//   PrePin → Cascade → PostAudit → Released
//   (gc_coord_scope.h). invalidate / soft-dirty / boundary / hot-swap /
//   compact open a Scope; reverse order or missing after_cascade bumps
//   phase_violations_total (+ abort when gc_coord::strict_mode).
//
// Issue #2316 — extended rank table (mailbox + hot-update + compact_env):
//   Mailbox    — multi_fiber_mailbox mu_ (delivery gate, #2312)
//   Mutate     — workspace_mtx_ exclusive (MutationBoundary, #2184 / #2253)
//   HotUpdate  — HotUpdateRegistry mutex (reemit / drain, #2205 / #2208 / #2273)
//   Workspace  — workspace_mtx_ (MutationBoundaryGuard outermost)
//   EnvFrames  — env_frames_mtx_
//   CompactEnv — compact_env_frames_lock_
//   DepGraph   — dep_graph_mtx_
//
// Issue #2354 — scheduler / worker / closures / module ranks (production
// review 建议 6). Append-only so #2316 numeric ranks stay stable:
//   Orphan        — Scheduler::orphan_mutex_
//   WaitMap       — Scheduler::wait_map_mutex_
//   Joiner        — Scheduler::joiner_map_mutex_
//   OwnedFibers   — Scheduler::owned_fibers_mutex_
//   FiberRegistry — WorkerThread::fiber_registry_mutex_
//   Closures      — Evaluator::closures shard locks (closures_shards_[i] — one logical lock node;
//   multi-shard holds take ascending index order, #3867) Module        — Evaluator::module_mtx_
//
// Issue #2676 (P0 — shared Evaluator heap serialization, extend #2651):
// Per-heap `alloc_storage_lock_` (Evaluator member) wraps the closures shard locks
// (closures_shards_[i] — one logical lock node; multi-shard holds take ascending index order,
// #3867) critical section for the full push / resize / compact of string_heap_, pairs_, closures_,
// live-closure remount tables, and IR-cache bridge roots. Acquire order vs. closures shard locks
// (closures_shards_[i] — one logical lock node; multi-shard holds take ascending index order,
// #3867) is documented at the call site (typically alloc_storage_lock_ is held by the calling
// Evaluator method first, then closures shard locks (closures_shards_[i] — one logical lock node;
// multi-shard holds take ascending index order, #3867) is acquired as the per-heap mutex; the
// shared Evaluator heap mutation must observe the rank). Held only for
// the critical section of a single push / resize / compact — uncontended
// in single-fiber / Soft / sandbox=off mode (AC6). For the closures_
// critical section, acquire closures shard locks (closures_shards_[i] — one logical lock node;
// multi-shard holds take ascending index order, #3867) (write) then optionally shared_lock(closures
// shard locks (closures_shards_[i] — one logical lock node; multi-shard holds take ascending index
// order, #3867)) (read of make_closure). 8+ fibers × concurrent closure materialization +
// live-closure refresh + IR-cache bridge root must observe the rank (AC3 + AC4 chaos). Documented
// Scheduler reap_orphans_now order:
//   orphan_mutex_ → wait_map_mutex_ → joiner_map_mutex_ → owned_fibers_mutex_
//
// Issue #4542 — Evaluator closures vs env-frame families. The numeric
// rank above puts EnvFrames (4) before Closures (12), but the code-level
// order for these families is the reverse and is the one that holds:
//     closures_shards_[*].mu → env_frame_shards_[*].mu → env_frames_mtx_
// (apply / scan_live_closures / GC probe / truncate / compact all follow
// it; see the EnvFramesShard comment in evaluator.ixx). No audited site
// nests Level::Closures with Level::EnvFrames, so the rank table is not
// consulted for this pair; do not add such a nesting under AuditScope
// without first giving Closures a rank below EnvFrames.
// Issue #6001: a path that already owns an env shard (or env_frames_mtx_)
// must release it before calling collect_compiler_managed_gc_roots /
// run_linear_gc_root_audit (both acquire the closures shards): probe-scope
// locks in enforce_linear_boundary_consistency and the compact empty tail
// are leaf-only and drop env locks first.
//
// Forbidden inversions (rank check fail → record metric or abort under
// canary / audit hard mode):
//   - Acquiring lower rank while any higher rank is held
//   - Scheduler: WaitMap while OwnedFibers held, etc.
//
// Runtime modes (lazy-init from env; production defaults via
// apply_production_lock_order_default in apply_production_security_defaults):
//
//   Mode  value  atomics  abort  How enabled
//   ────  ─────  ───────  ─────  ─────────────────────────────────────────
//   unset 0      —        —      not yet resolved (first mode() call)
//   off   1      no       no     AURA_SANDBOX=off default (non-test,
//                                non-sanitizer); AUDIT=0/off;
//                                pre-#2557 lazy default when defaults
//                                not applied
//   soft  2      yes      no     AURA_LOCK_ORDER_AUDIT=1|soft (explicit)
//   hard  3      yes      yes    production Restricted/Strict default
//                                (#3119); AURA_LOCK_ORDER_CANARY=1;
//                                sanitizer/test builds (#6140)
//
// Env precedence (highest first):
//   1. AURA_LOCK_ORDER_CANARY=1  → hard (3)
//   2. AURA_LOCK_ORDER_AUDIT=1|soft|on → soft (2)
//   3. AURA_LOCK_ORDER_AUDIT=0|off|false → force off (1)
//   4. apply_production_lock_order_default(!sandbox_off):
//        sandbox != off → hard (3); sandbox=off → off (1) unless
//        sanitizer/test build (AURA_LOCK_ORDER_HARD_BUILD) → hard (3)
//   5. Lazy first-touch without production defaults → hard (3) in
//        sanitizer/test builds, otherwise off (1)
//
// TLS depth is ALWAYS tracked (nest safety for
// OrderedUniqueLock::acquire_if_needed) regardless of mode.
//
// Thread-local depth counters detect inversions (acquiring a lower
// level while a higher level is held). Used by CompilerService
// invalidate paths + Evaluator workspace/env locks + Scheduler/Worker.
//
// Contended mutate: try_lock fails → bump mutate_mtx_contended_total,
// then blocking lock.
//
#ifndef AURA_COMPILER_LOCK_ORDER_AUDIT_H
#define AURA_COMPILER_LOCK_ORDER_AUDIT_H

#include "core/runtime_config.hh"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
// Issue #6140: sanitizer builds and test builds default to Hard lock-order
// audit instead of being switched off together with AURA_SANDBOX=off.
#if defined(__clang__)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define AURA_LOCK_ORDER_HARD_BUILD 1
#endif
#endif
#ifndef AURA_LOCK_ORDER_HARD_BUILD
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || defined(AURA_TEST_BUILD)
#define AURA_LOCK_ORDER_HARD_BUILD 1
#else
#define AURA_LOCK_ORDER_HARD_BUILD 0
#endif
#endif
#include <utility>

namespace aura::compiler::lock_order {
inline constexpr bool kLockOrderHardDefaultBuild = AURA_LOCK_ORDER_HARD_BUILD != 0;

// Levels: lower index = must be acquired earlier. Append-only after
// DepGraph so #2316 numeric ranks remain stable.
enum class Level : std::uint8_t {
    Mailbox = 0,    // multi_fiber_mailbox mu_ (delivery gate, #2312)
    Mutate = 1,     // mutate_mtx_ exclusive (CompilerService)
    HotUpdate = 2,  // HotUpdateRegistry mutex (reemit / drain)
    Workspace = 3,  // workspace_mtx_ (MutationBoundaryGuard)
    EnvFrames = 4,  // env_frames_mtx_
    CompactEnv = 5, // compact_env_frames_lock_
    DepGraph = 6,   // dep_graph_mtx_
    // Issue #2354: scheduler / worker / closures / module (append-only).
    Orphan = 7,         // Scheduler::orphan_mutex_
    WaitMap = 8,        // Scheduler::wait_map_mutex_
    Joiner = 9,         // Scheduler::joiner_map_mutex_
    OwnedFibers = 10,   // Scheduler::owned_fibers_mutex_
    FiberRegistry = 11, // WorkerThread::fiber_registry_mutex_
    Closures = 12, // Evaluator::closures shard locks (closures_shards_[i] — one logical lock node;
                   // multi-shard holds take ascending index order, #3867)
    Module = 13,   // Evaluator::module_mtx_
    // Issue #5449: Scheduler::park_deadlines_mutex_ (timed-park min-heap).
    // Append-only: leaf lock, taken alone; no lower level is acquired under it.
    ParkDeadline = 14,
    // Issue #5727: Scheduler::socket_wait_mutex_ (fd readiness waiters).
    // Leaf lock, taken alone; no other audited lock is acquired under it.
    SocketWait = 15,
    kCount = ::aura::scale::kBits16,
};

// Process-wide observability (mirrored into CompilerMetrics by Agents).
inline std::atomic<std::uint64_t> g_lock_inversion_detected_total{0};
inline std::atomic<std::uint64_t> g_mutate_mtx_contended_total{0};
inline std::atomic<std::uint64_t> g_lock_order_acquire_total{0};
inline std::atomic<std::uint64_t> g_lock_order_release_total{0};
// Issue #2316: canary-only enforcement counter (also bumped on soft audit).
inline std::atomic<std::uint64_t> g_lock_order_violation_total{0}; // #2316 / #2354
// Legacy canary flag (kept for tests that poke it). Prefer mode atomics.
inline std::atomic<int> g_lock_order_canary_enabled{0}; // #2316
// Issue #2354: 0=uninit, 1=off, 2=soft (AUDIT), 3=hard (CANARY).
// Issue #2557: 1 when production defaults applied soft audit (mode=2 via
// apply_production_lock_order_default). Agents read this for dashboards.
// Forward-declared here so production_defaults_expected() (#3554) can
// reference it (the #3554 ship left the declaration after the function —
// use-before-declaration compile error caught by #3555 ship).
inline std::atomic<int> g_lock_order_production_soft_default{0};
// Issue #3554: production_defaults_expected() — emits true when the
// host environment signals Restricted / Strict production face. Source:
// AURA_PRODUCTION_DEFAULTS=1 env OR g_lock_order_production_soft_default
// non-zero (set by apply_production_lock_order_default). Default false
// (preserves dev path). Used by Evaluator::Evaluator() ctor to
// self-upgrade lock_order mode + hold-budget reject when the host
// intended production but skipped apply_production_security_defaults() /
// apply_production_lock_order_default(). Zero-extra when false (single
// atomic load + cached env getenv).
// Issue #5148: the operator asked for soft audit (no abort). Same
// predicate as apply_production_lock_order_default's AUDIT=soft|1|on
// branch. The Evaluator ctor must not promote this request to hard.
[[nodiscard]] inline bool explicit_soft_audit_requested() noexcept {
    const char* a = ::aura::config::raw(::aura::config::Key::AURA_LOCK_ORDER_AUDIT);
    if (a == nullptr || a[0] == '\0')
        return false;
    const bool force_off =
        (a[0] == '0') || (a[0] == 'f' || a[0] == 'F') || (a[0] == 'n' || a[0] == 'N') ||
        ((a[0] == 'o' || a[0] == 'O') && a[1] != '\0' && (a[1] == 'f' || a[1] == 'F'));
    if (force_off)
        return false;
    return (a[0] == '1') || (a[0] == 's' || a[0] == 'S') || (a[0] == 't' || a[0] == 'T') ||
           (a[0] == 'y' || a[0] == 'Y') ||
           ((a[0] == 'o' || a[0] == 'O') && a[1] != '\0' && (a[1] == 'n' || a[1] == 'N'));
}

[[nodiscard]] inline bool production_defaults_expected() noexcept {
    if (g_lock_order_production_soft_default.load(std::memory_order_acquire) != 0)
        return true;
    static const int cached = []() -> int {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_PRODUCTION_DEFAULTS);
        if (!e || e[0] == '\0')
            return 0;
        return (e[0] == '1') ? 1 : 0;
    }();
    return cached != 0;
}

inline std::atomic<int> g_lock_order_mode{0};

[[nodiscard]] inline const char* level_name(Level L) noexcept {
    switch (L) {
        case Level::Mailbox:
            return "Mailbox";
        case Level::Mutate:
            return "Mutate";
        case Level::HotUpdate:
            return "HotUpdate";
        case Level::Workspace:
            return "Workspace";
        case Level::EnvFrames:
            return "EnvFrames";
        case Level::CompactEnv:
            return "CompactEnv";
        case Level::DepGraph:
            return "DepGraph";
        case Level::Orphan:
            return "Orphan";
        case Level::WaitMap:
            return "WaitMap";
        case Level::Joiner:
            return "Joiner";
        case Level::OwnedFibers:
            return "OwnedFibers";
        case Level::FiberRegistry:
            return "FiberRegistry";
        case Level::Closures:
            return "Closures";
        case Level::Module:
            return "Module";
        case Level::ParkDeadline:
            return "ParkDeadline";
        case Level::SocketWait:
            return "SocketWait";
        default:
            return "Unknown";
    }
}

// Resolve mode once (process-lifetime) unless already set by production
// defaults / force_audit_mode_for_test / env. When off, on_acquire is a
// single branch after depth update. Tests may force via force_audit_mode_for_test.
[[nodiscard]] inline int lock_order_mode() noexcept {
    int m = g_lock_order_mode.load(std::memory_order_acquire);
    if (m != 0)
        return m;
    // Hard canary wins over soft audit.
    const char* c = ::aura::config::raw(::aura::config::Key::AURA_LOCK_ORDER_CANARY);
    if (c != nullptr && c[0] == '1') {
        g_lock_order_mode.store(3, std::memory_order_release);
        g_lock_order_canary_enabled.store(1, std::memory_order_release);
        return 3;
    }
    // Issue #2354 / #2557: AURA_LOCK_ORDER_AUDIT soft / force-off.
    const char* a = ::aura::config::raw(::aura::config::Key::AURA_LOCK_ORDER_AUDIT);
    if (a != nullptr && a[0] != '\0') {
        // soft enable
        if (a[0] == '1' || a[0] == 's' || a[0] == 'S' || a[0] == 't' || a[0] == 'T' ||
            a[0] == 'y' || a[0] == 'Y' || a[0] == 'o' || a[0] == 'O') {
            // Disambiguate "off" from "on": first char 'o' alone is ambiguous.
            // Explicit: 1 / soft / true / yes / on → soft; 0 / off / false → off.
            const bool force_off = (a[0] == '0') || (a[0] == 'f' || a[0] == 'F') ||
                                   (a[0] == 'n' || a[0] == 'N') ||
                                   ((a[0] == 'o' || a[0] == 'O') && a[1] != '\0' &&
                                    (a[1] == 'f' || a[1] == 'F')); // "off"
            if (force_off) {
                g_lock_order_mode.store(1, std::memory_order_release);
                return 1;
            }
            // "on" / soft / true / yes / 1
            if (a[0] == '1' || a[0] == 's' || a[0] == 'S' || a[0] == 't' || a[0] == 'T' ||
                a[0] == 'y' || a[0] == 'Y' ||
                ((a[0] == 'o' || a[0] == 'O') && a[1] != '\0' && (a[1] == 'n' || a[1] == 'N'))) {
                g_lock_order_mode.store(2, std::memory_order_release);
                return 2;
            }
        }
        if (a[0] == '0' || a[0] == 'f' || a[0] == 'F' || a[0] == 'n' || a[0] == 'N') {
            g_lock_order_mode.store(1, std::memory_order_release);
            return 1;
        }
    }
    // Legacy: if tests pre-set canary flag to 1, treat as hard.
    if (g_lock_order_canary_enabled.load(std::memory_order_acquire) == 1) {
        g_lock_order_mode.store(3, std::memory_order_release);
        return 3;
    }
    // Issue #6140: test/sanitizer builds default to Hard (fail-closed).
    if constexpr (kLockOrderHardDefaultBuild) {
        g_lock_order_mode.store(3, std::memory_order_release);
        g_lock_order_canary_enabled.store(1, std::memory_order_release);
        return 3;
    }
    // Lazy default without production defaults: OFF (zero atomics).
    // Production binaries call apply_production_lock_order_default first.
    g_lock_order_mode.store(1, std::memory_order_release);
    return 1;
}

[[nodiscard]] inline bool lock_order_audit_enabled() noexcept {
    return lock_order_mode() >= 2;
}

[[nodiscard]] inline bool lock_order_canary_enabled() noexcept {
    return lock_order_mode() == 3;
}

// Issue #2557: true when soft audit is the production default (mode=2 via
// apply_production_lock_order_default, not only env AUDIT=1).
[[nodiscard]] inline bool lock_order_production_soft_active() noexcept {
    return g_lock_order_production_soft_default.load(std::memory_order_acquire) != 0 &&
           lock_order_mode() == 2;
}

// Test helpers: force soft (2) or hard (3) or off (1). Do not call while
// locks held. Resets lazy-init so next mode() call is stable.
inline void force_audit_mode_for_test(int mode) noexcept {
    if (mode < 1)
        mode = 1;
    if (mode > 3)
        mode = 3;
    g_lock_order_mode.store(mode, std::memory_order_release);
    g_lock_order_canary_enabled.store(mode == 3 ? 1 : 0, std::memory_order_release);
    // Test force is not the production soft default flag.
    if (mode != 2)
        g_lock_order_production_soft_default.store(0, std::memory_order_release);
}

// Issue #2557 / #3119: wire production lock-order audit.
// Called from apply_production_security_defaults.
//   sandbox_off=true  (AURA_SANDBOX=off): force OFF unless env overrides
//   sandbox_off=false (Restricted/Strict): Hard (#3119) unless env overrides
// Env precedence: CANARY=1 → hard; AUDIT=0/off → off; AUDIT=1|soft → soft.
inline void apply_production_lock_order_default(bool sandbox_off) noexcept {
    // 1) Hard canary always wins.
    const char* c = ::aura::config::raw(::aura::config::Key::AURA_LOCK_ORDER_CANARY);
    if (c != nullptr && c[0] == '1') {
        g_lock_order_mode.store(3, std::memory_order_release);
        g_lock_order_canary_enabled.store(1, std::memory_order_release);
        g_lock_order_production_soft_default.store(0, std::memory_order_release);
        return;
    }
    // 2) Explicit AUDIT env.
    const char* a = ::aura::config::raw(::aura::config::Key::AURA_LOCK_ORDER_AUDIT);
    if (a != nullptr && a[0] != '\0') {
        const bool force_off =
            (a[0] == '0') || (a[0] == 'f' || a[0] == 'F') || (a[0] == 'n' || a[0] == 'N') ||
            ((a[0] == 'o' || a[0] == 'O') && a[1] != '\0' && (a[1] == 'f' || a[1] == 'F'));
        if (force_off) {
            g_lock_order_mode.store(1, std::memory_order_release);
            g_lock_order_canary_enabled.store(0, std::memory_order_release);
            g_lock_order_production_soft_default.store(0, std::memory_order_release);
            return;
        }
        // The local name is the #3119 AC3 cite (explicit Soft env).
        const bool want_soft = explicit_soft_audit_requested();
        if (want_soft) {
            g_lock_order_mode.store(2, std::memory_order_release);
            g_lock_order_canary_enabled.store(0, std::memory_order_release);
            // Env-forced soft: still mark production soft when under prod profile.
            g_lock_order_production_soft_default.store(sandbox_off ? 0 : 1,
                                                       std::memory_order_release);
            return;
        }
    }
    // 3) Profile default.
    if (sandbox_off) {
        if constexpr (kLockOrderHardDefaultBuild) {
            // Issue #6140: sanitizer/test builds stay Hard even under
            // AURA_SANDBOX=off; only an explicit AUDIT=0/soft opts out.
            g_lock_order_mode.store(3, std::memory_order_release);
            g_lock_order_canary_enabled.store(1, std::memory_order_release);
            g_lock_order_production_soft_default.store(0, std::memory_order_release);
            return;
        }
        // Unit Soft path: OFF (zero atomics) unless tests force later.
        g_lock_order_mode.store(1, std::memory_order_release);
        g_lock_order_canary_enabled.store(0, std::memory_order_release);
        g_lock_order_production_soft_default.store(0, std::memory_order_release);
    } else {
        // Issue #3119: production Restricted/Strict → Hard (abort on
        // inversion). Soft remains via AURA_LOCK_ORDER_AUDIT=soft.
        g_lock_order_mode.store(3, std::memory_order_release);
        g_lock_order_canary_enabled.store(1, std::memory_order_release);
        g_lock_order_production_soft_default.store(0, std::memory_order_release);
    }
}

// Per-thread re-entry depth for each level.
// Issue #4567: a JIT self-call acquires Workspace once per frame.
// uint8_t wrapped at 256, is_held() went false, and the next lock()
// deadlocked on the non-recursive shared_mutex ((g 1000 0) hang).
inline thread_local std::uint32_t g_depth[static_cast<std::uint8_t>(Level::kCount)] = {};

[[nodiscard]] inline bool is_held(Level L) noexcept {
    return g_depth[static_cast<std::uint8_t>(L)] > 0;
}

// Issue #5950: the depth table is thread-local, but a worker switches
// fibers on one OS thread. A fiber that yields while holding a rank used
// to leave that depth on the worker, so the next fiber saw a phantom
// SocketWait/WaitMap hold. Fiber resume/yield save and restore this table
// per fiber, making the ranks follow the logical execution context.
constexpr std::size_t kDepthSlotCount = static_cast<std::size_t>(Level::kCount);
inline void save_depth(std::uint32_t* out) noexcept {
    for (const std::uint32_t depth : g_depth)
        *out++ = depth;
}
inline void restore_depth(const std::uint32_t* in) noexcept {
    for (std::uint32_t& depth : g_depth)
        depth = *in++;
}
inline void clear_depth() noexcept {
    for (std::uint32_t& depth : g_depth)
        depth = 0;
}

[[nodiscard]] inline bool any_higher_held(Level L) noexcept {
    const auto li = static_cast<std::uint8_t>(L);
    for (std::uint8_t h = static_cast<std::uint8_t>(li + 1);
         h < static_cast<std::uint8_t>(Level::kCount); ++h) {
        if (g_depth[h] > 0)
            return true;
    }
    return false;
}

inline void dump_held_ranks(FILE* out) noexcept {
    std::fprintf(out, "  held ranks:");
    bool any = false;
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(Level::kCount); ++i) {
        if (g_depth[i] > 0) {
            std::fprintf(out, " %s(depth=%u)", level_name(static_cast<Level>(i)),
                         static_cast<unsigned>(g_depth[i]));
            any = true;
        }
    }
    if (!any)
        std::fprintf(out, " (none)");
    std::fprintf(out, "\n");
}

// Returns true if acquire is legal; false if inversion (still records
// depth so release pairing works — soft mode continues after metric).
// Hard canary (mode==3): abort with file:line + rank dump.
//
// Mode OFF (#2354 / #2557 unit Soft): skips atomics / inversion
// diagnostics, BUT always updates TLS g_depth. Depth is correctness, not
// mere observability — OrderedUniqueLock::acquire_if_needed / nested
// MutationBoundary paths rely on is_held() to skip re-locking the same
// non-recursive mutex. Skipping depth when audit is off caused
// "Resource deadlock avoided" (EDEADLK) under default CI (#2354 regression).
//
// Mode soft (explicit AURA_LOCK_ORDER_AUDIT=soft): atomics + inversion
// metrics, no abort.
// Mode hard (#3119 production default + CANARY): soft + abort.
inline bool on_acquire(Level L, const char* file = __builtin_FILE(),
                       int line = __builtin_LINE()) noexcept {
    // Depth always (nest / acquire_if_needed correctness).
    const bool inv = any_higher_held(L);
    ++g_depth[static_cast<std::uint8_t>(L)];
    if (!lock_order_audit_enabled())
        return true; // zero atomics when OFF
    g_lock_order_acquire_total.fetch_add(1, std::memory_order_relaxed);
    if (inv) {
        g_lock_inversion_detected_total.fetch_add(1, std::memory_order_relaxed);
        g_lock_order_violation_total.fetch_add(1, std::memory_order_relaxed);
        if (lock_order_canary_enabled()) {
            std::fprintf(stderr,
                         "LOCK_ORDER_CANARY: inversion at %s:%d "
                         "(acquiring level=%u %s while higher held)\n",
                         file, line, static_cast<unsigned>(L), level_name(L));
            dump_held_ranks(stderr);
            std::abort();
        }
    }
    return !inv;
}

inline void on_release(Level L) noexcept {
    // Depth always (pair with on_acquire).
    auto& d = g_depth[static_cast<std::uint8_t>(L)];
    if (d > 0)
        --d;
    if (!lock_order_audit_enabled())
        return; // AC1: zero atomics when OFF
    g_lock_order_release_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #2354: RAII scope that pairs on_acquire/on_release around an
// existing lock_guard. Place *before* the lock_guard so rank is checked
// prior to blocking on the mutex.
class AuditScope {
public:
    explicit AuditScope(Level L, const char* file = __builtin_FILE(),
                        int line = __builtin_LINE()) noexcept
        : level_(L)
        , active_(true) {
        on_acquire(L, file, line);
    }
    ~AuditScope() {
        if (active_)
            on_release(level_);
    }
    AuditScope(const AuditScope&) = delete;
    AuditScope& operator=(const AuditScope&) = delete;
    AuditScope(AuditScope&& o) noexcept
        : level_(o.level_)
        , active_(o.active_) {
        o.active_ = false;
    }
    AuditScope& operator=(AuditScope&& o) noexcept {
        if (this != &o) {
            if (active_)
                on_release(level_);
            level_ = o.level_;
            active_ = o.active_;
            o.active_ = false;
        }
        return *this;
    }

private:
    Level level_;
    bool active_ = false;
};

// Issue #2354: combined audit + std::mutex lock (scheduler / worker sites).
class AuditedMutexLock {
public:
    AuditedMutexLock(std::mutex& m, Level L, const char* file = __builtin_FILE(),
                     int line = __builtin_LINE()) noexcept
        : level_(L)
        , active_(true) {
        on_acquire(L, file, line);
        lock_ = std::unique_lock<std::mutex>(m);
    }
    ~AuditedMutexLock() { release(); }
    AuditedMutexLock(const AuditedMutexLock&) = delete;
    AuditedMutexLock& operator=(const AuditedMutexLock&) = delete;
    AuditedMutexLock& operator=(AuditedMutexLock&&) = delete;
    AuditedMutexLock(AuditedMutexLock&& o) noexcept
        : lock_(std::move(o.lock_))
        , level_(o.level_)
        , active_(o.active_) {
        o.active_ = false;
    }
    void release() noexcept {
        if (!active_)
            return;
        if (lock_.owns_lock())
            lock_.unlock();
        on_release(level_);
        active_ = false;
    }

private:
    std::unique_lock<std::mutex> lock_;
    Level level_ = Level::Orphan;
    bool active_ = false;
};

// ── RAII ordered unique lock ──────────────────────────────────
template <typename Mutex> class OrderedUniqueLock {
public:
    OrderedUniqueLock() = default;

    // Blocking unique acquire with order check.
    // If Level::Mutate and try_lock fails, bumps contended then locks.
    explicit OrderedUniqueLock(Mutex& m, Level L) noexcept
        : level_(L) {
        on_acquire(L);
        if (L == Level::Mutate) {
            bool acquired = false;
            try {
                acquired = m.try_lock();
            } catch (const std::system_error&) {
                // Issue #6046: a fiber on the same OS thread already owns the
                // non-recursive mutation mutex. Treat it as re-entrant rather
                // than terminating with EDEADLK; keep depth balanced.
                on_release(L);
                return;
            }
            if (!acquired) {
                g_mutate_mtx_contended_total.fetch_add(1, std::memory_order_relaxed);
                try {
                    m.lock();
                } catch (const std::system_error&) {
                    on_release(L);
                    return;
                }
            }
            lock_ = std::unique_lock<Mutex>(m, std::adopt_lock);
        } else {
            lock_ = std::unique_lock<Mutex>(m);
        }
        active_ = true;
    }

    // Adopt already-locked mutex (caller must have locked correctly).
    OrderedUniqueLock(Mutex& m, Level L, std::adopt_lock_t) noexcept
        : level_(L) {
        on_acquire(L);
        lock_ = std::unique_lock<Mutex>(m, std::adopt_lock);
        active_ = true;
    }

    // Skip if already held at this level (nested outer owns lock).
    // Returns a default-constructed (inactive) lock when skipped.
    static OrderedUniqueLock acquire_if_needed(Mutex& m, Level L) noexcept {
        if (is_held(L))
            return OrderedUniqueLock{}; // inactive
        return OrderedUniqueLock{m, L};
    }

    OrderedUniqueLock(OrderedUniqueLock&& other) noexcept
        : lock_(std::move(other.lock_))
        , level_(other.level_)
        , active_(other.active_) {
        other.active_ = false;
    }
    OrderedUniqueLock& operator=(OrderedUniqueLock&& other) noexcept {
        if (this != &other) {
            release();
            lock_ = std::move(other.lock_);
            level_ = other.level_;
            active_ = other.active_;
            other.active_ = false;
        }
        return *this;
    }
    OrderedUniqueLock(const OrderedUniqueLock&) = delete;
    OrderedUniqueLock& operator=(const OrderedUniqueLock&) = delete;

    ~OrderedUniqueLock() { release(); }

    [[nodiscard]] bool owns_lock() const noexcept { return active_ && lock_.owns_lock(); }
    [[nodiscard]] explicit operator bool() const noexcept { return owns_lock(); }

    void release() noexcept {
        if (!active_)
            return;
        if (lock_.owns_lock())
            lock_.unlock();
        on_release(level_);
        active_ = false;
    }

private:
    std::unique_lock<Mutex> lock_;
    Level level_ = Level::Mutate;
    bool active_ = false;
};

// ── RAII ordered shared lock ──────────────────────────────────
template <typename Mutex> class OrderedSharedLock {
public:
    OrderedSharedLock() = default;

    explicit OrderedSharedLock(Mutex& m, Level L) noexcept
        : level_(L) {
        on_acquire(L);
        lock_ = std::shared_lock<Mutex>(m);
        active_ = true;
    }

    static OrderedSharedLock acquire_if_needed(Mutex& m, Level L) noexcept {
        if (is_held(L))
            return OrderedSharedLock{};
        return OrderedSharedLock{m, L};
    }

    OrderedSharedLock(OrderedSharedLock&& other) noexcept
        : lock_(std::move(other.lock_))
        , level_(other.level_)
        , active_(other.active_) {
        other.active_ = false;
    }
    OrderedSharedLock& operator=(OrderedSharedLock&& other) noexcept {
        if (this != &other) {
            release();
            lock_ = std::move(other.lock_);
            level_ = other.level_;
            active_ = other.active_;
            other.active_ = false;
        }
        return *this;
    }
    OrderedSharedLock(const OrderedSharedLock&) = delete;
    OrderedSharedLock& operator=(const OrderedSharedLock&) = delete;

    ~OrderedSharedLock() { release(); }

    [[nodiscard]] bool owns_lock() const noexcept { return active_ && lock_.owns_lock(); }

    void release() noexcept {
        if (!active_)
            return;
        if (lock_.owns_lock())
            lock_.unlock();
        on_release(level_);
        active_ = false;
    }

private:
    std::shared_lock<Mutex> lock_;
    Level level_ = Level::Mutate;
    bool active_ = false;
};

// Test helpers: reset TLS (do not call while locks held).
inline void reset_tls_for_test() noexcept {
    for (auto& d : g_depth)
        d = 0;
}

} // namespace aura::compiler::lock_order

#endif // AURA_COMPILER_LOCK_ORDER_AUDIT_H
