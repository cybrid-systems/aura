// macro_expansion.cpp — Issue #265: hygienic macro clone + expansion
// aura.compiler.macro_expansion module implementation.
module;
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstdlib>                    // Issue #2101: getenv / strtol for runtime depth/pass caps
#include "core/capability_model.hh"   // Issue #2023: MacroSelfEvo gate
#include "core/fiber_context.hh"      // Issue #4716: fiber-local execution context
#include "core/sandbox.hh"            // Issue #2023: is_sandbox_active
#include "core/security_event.hh"     // Issue #3543: MacroHygiene SE kind
#include "core/security_event_wal.hh" // Issue #3543: emit_security_event_durable
#include "core/workspace_epoch.hh"    // Issue #3543: current_mutation_epoch
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "observability_metrics.h" // Issue #2021: CompilerMetrics snapshot
#include "typed_mutation_audit.h" // Issue #3278: production_defaults_active() gate for cross-pool schema homology
#include "core/ownership.hh"            // Issue #4936: NoCopy
#include "compiler/hygiene_builtins.hh" // Issue #4936 B4: constexpr reserved names
#include "core/runtime_config.hh"
module aura.compiler.macro_expansion;
import std;
import aura.core.ast;
import aura.compiler.evaluator_pure;
extern "C" std::size_t aura_evaluator_mutation_boundary_depth();
extern "C" void aura_evaluator_bump_macro_expand_checkpoint_save();
extern "C" __attribute__((weak)) int aura_evaluator_try_restore_macro_expand_checkpoint(void) {
    return 0;
}
// Issue #3062: lightweight expand checkpoint — reuse panic-checkpoint save/commit.
extern "C" __attribute__((weak)) int aura_evaluator_try_save_macro_expand_checkpoint(void) {
    return 0;
}
extern "C" __attribute__((weak)) void aura_evaluator_commit_macro_expand_checkpoint(void) {}
// Issue #4101: panic restore set-codes :workspace into a new flat.
// 1 when `flat` is the live workspace or current tree (truncate belt
// owns that rollback). Weak 0 when no Evaluator is linked.
extern "C" __attribute__((weak)) int
aura_evaluator_expand_flat_is_workspace(const void* flat) noexcept {
    (void)flat;
    return 0;
}
extern "C" std::uint64_t aura_fiber_current_id();
extern "C" int aura_macro_provenance_repin_on_steal(void* ev_ptr, std::uint64_t cloned_marker,
                                                    int was_violation);
// Issue #2810: resolve active Evaluator* for dual-write (fiber mutation TU).
extern "C" void* aura_evaluator_resolve_current_for_macro(void) noexcept;
// Issue #3341: stamp Evaluator::last_mutate_error_ with the stable
// steal-abort-mid-expand Agent reason (same mutate-hygiene reject surface).
extern "C" void aura_evaluator_note_steal_abort_mid_expand(void) noexcept;
// Issue #3378: forward-declared Evaluator (full type lives in
// aura::compiler::Evaluator) so the tenant_for_macro_self_evo_check
// helper can read capability_tenant_id() on the live Evaluator. The
// same bridge that steal-side provenance already uses
// (aura_macro_provenance_repin_on_steal at #2810). Build infra: the
// capability_tenant_id() call site at line 68 previously used the
// forward-declared type directly, which gcc 26 rejects at compile
// time even when the cast itself is well-formed. Route through a
// C bridge (defined in evaluator_fiber_mutation.cpp where the full
// Evaluator type is in scope) so this TU stays TypeChecker-free /
// Evaluator-free in its import set.
extern "C" std::uint16_t aura_evaluator_capability_tenant_id_for_macro(void* ev) noexcept;
namespace aura::compiler {
class Evaluator;
} // namespace aura::compiler
namespace aura::compiler::macro_exp {
// Issue #3378: resolve the tenant id for the live Evaluator the same
// way steal-side provenance (#2810) already does, then pass that
// principal to check_macro_self_evo. The previous wiring used
// g_capability_registry().default_tenant — process-global — so:
//   1. Evaluator A grants MacroSelfEvo on tenant 5; default_tenant
//      stays 0/1. clone / macro_expand_all on A consulted the wrong
//      tenant and denied even though A was granted.
//   2. default_tenant holds a live grant; Evaluator B on tenant 6
//      with no grant passed TopLevelMacroCapGuard / macro_expand_all
//      because the check never looked at B's principal.
// Steal-side provenance already resolved the current Evaluator
// (aura_evaluator_resolve_current_for_macro + aura_macro_provenance_repin_on_steal
// at #2810). Expand capability check did not take that bridge. Fix:
// resolve current Evaluator, read capability_tenant_id(), fall back to
// default_tenant when no Evaluator (tests / CLI). No new query keys.
// Deny reason strings stay `MacroSelfEvo capability not granted` /
// `MacroSelfEvo provenance fence` / `MacroSelfEvo policy missing`.
// Issue #3609: no longer TU-local — Evaluator::post_mutation_macro_reexpand
// consumes the same principal (the last default_tenant choke; #3132
// residual), so the definition is exported via macro_expansion.ixx.
[[nodiscard]] std::uint16_t tenant_for_macro_self_evo_check() noexcept {
    if (void* ev = aura_evaluator_resolve_current_for_macro()) {
        // Tenant 0 is a real principal (default tenant grants live there).
        // Only fall back to process default_tenant when no Evaluator is wired.
        return aura_evaluator_capability_tenant_id_for_macro(ev);
    }
    using aura::core::capability::g_capability_registry;
    return g_capability_registry().default_tenant.load();
}
// Issue #3062 / #3029: lightweight expand checkpoint so a production
// pass/depth limit can refuse a half-expanded tree even when the
// caller did not wrap expand in MutationBoundary. Defined here (before
// clone_macro_body_at_depth's local ExpandCheckpointGuard) — a local
// class can only see names already declared at its definition point.
// Returns 1 only when *this* call installed a checkpoint we must later
// restore or commit. Soft/Off never calls this (zero-cost). Existing
// NameMapCheckpoint + steal-abort paths are unchanged.
[[nodiscard]] static int install_macro_expand_checkpoint() noexcept {
    if (aura_evaluator_mutation_boundary_depth() > 0)
        return 0;
    // Issue #4077: depth is already 0 inside exit_mutation_boundary
    // before phase 3 commits the Guard snapshot. try_save returns 0
    // when a checkpoint is already live, so this expand does not
    // overwrite or adopt it.
    return aura_evaluator_try_save_macro_expand_checkpoint();
}
// Issue #4292: per-frame ownership for expand_inner_macros. The entry
// frame installs when production and no checkpoint is active. Nested
// frames push their own record but install_macro_expand_checkpoint
// returns 0 (live snapshot or MutationBoundary) — no re-claim, and
// not s_hygiene_depth. A frame restores or commits only the snapshot
// it saved. Issue #4077: a false owned bit leaves a Guard snapshot
// for the Guard dtor.
namespace {
    struct InnerExpandCkptFrame;
    // Issue #4716: the checkpoint stack head is EXECUTION CONTEXT — the
    // expand that installed the checkpoint can yield (its body evaluates)
    // and resume on another worker, and a sibling fiber's expand must not
    // see (or restore) this walk's snapshot. It lives in the running
    // fiber's context; the frames themselves stay on the walk's stack.
    InnerExpandCkptFrame*& g_inner_expand_ckpt() noexcept;
    struct InnerExpandCkptFrame {
        bool owned = false;
        bool consumed = false;
        InnerExpandCkptFrame* prev = nullptr;
        explicit InnerExpandCkptFrame(bool production) noexcept {
            prev = g_inner_expand_ckpt();
            g_inner_expand_ckpt() = this;
            if (production)
                owned = install_macro_expand_checkpoint() != 0;
        }
        void restore_if_owned() noexcept {
            if (!owned || consumed)
                return;
            consumed = true;
            (void)aura_evaluator_try_restore_macro_expand_checkpoint();
        }
        ~InnerExpandCkptFrame() {
            if (owned && !consumed)
                aura_evaluator_commit_macro_expand_checkpoint();
            g_inner_expand_ckpt() = prev;
        }
        InnerExpandCkptFrame(const InnerExpandCkptFrame&) = delete;
        InnerExpandCkptFrame& operator=(const InnerExpandCkptFrame&) = delete;
        InnerExpandCkptFrame(InnerExpandCkptFrame&&) = delete;
        InnerExpandCkptFrame& operator=(InnerExpandCkptFrame&&) = delete;
    };
    InnerExpandCkptFrame*& g_inner_expand_ckpt() noexcept {
        return reinterpret_cast<InnerExpandCkptFrame*&>(
            aura::core::fiber_ctx::active().macro_inner_ckpt);
    }
} // namespace
// Issue #4077: restore is legal only when this frame's save returned
// owned. Nested and Guard-owned frames report false.
[[nodiscard]] static bool expand_inner_checkpoint_owned() noexcept {
    return g_inner_expand_ckpt() != nullptr && g_inner_expand_ckpt()->owned &&
           !g_inner_expand_ckpt()->consumed;
}
static void restore_owned_inner_expand_checkpoint() noexcept {
    if (g_inner_expand_ckpt() != nullptr)
        g_inner_expand_ckpt()->restore_if_owned();
}
// Issue #3470: inner expand deny codes that must roll back qq-unwrap
// set_child. When a checkpoint is already active, expand_inner_macros
// only try_restore + belt-restore the parent slot. Issue #4292 installs
// one checkpoint at entry when none is active. Soft/Off does not save.
[[nodiscard]] bool inner_expand_production_limit_deny() noexcept {
    // Issue #4034: codes 1/2/3/6/7 consult per-fiber last_limit_reason
    // first (same face as #3787 deny_all for 8/9/10). Process-global is
    // dashboard / last-writer-wins only — a peer fiber's ceiling must not
    // poison this expand. Soft/Off callers still gate with
    // production_surface && so this load is not on the quiet path.
    // Issue #3888: sticky global 4/5 with a follow-on fiber ceiling is
    // covered here when the fiber holds the ceiling stamp — no second
    // reason set / no global-first fallback for 1/2/3/6/7.
    const auto fid = static_cast<std::uint32_t>(aura_fiber_current_id());
    const auto fr = get_fiber_hygiene_metrics(fid).last_limit_reason;
    return fr == kHygieneLimitReasonDepthLimit || fr == kHygieneLimitReasonPassLimit ||
           fr == kHygieneLimitReasonStealAbort || fr == kHygieneLimitReasonCapabilityDeny ||
           fr == kHygieneLimitReasonGensymCeiling;
}
// Issue #3684 / #3787 / #4034: the macro_expand_all_body pass-loop consult.
// Depth/pass/steal/cap/gensym (#4034) and ConcurrentClone 8/9/10 (#3787)
// both prefer this fiber's FiberHygieneStats.last_limit_reason; process
// global is dashboard / last-writer-wins only. Single-thread pass context
// still stamps both surfaces via note_hygiene_last_limit_reason, so own
// refuse remains.
[[nodiscard]] bool inner_expand_production_limit_deny_all() noexcept;
namespace detail {
    // Quiet by default: expected MacroSelfEvo denials under Restricted
    // production sandbox spam simple REPL `(+ 1 2)`. Counters still
    // advance; set AURA_VERBOSE=1 for operator diagnostics.
    [[nodiscard]] inline bool macro_self_evo_verbose() noexcept {
        static const bool on = [] {
            const char* e = ::aura::config::raw(::aura::config::Key::AURA_VERBOSE);
            return e != nullptr && e[0] != '\0' && e[0] != '0';
        }();
        return on;
    }
    // Issue #965 / #4936 B4: reserved names live in hygiene_builtins.hh.
    // Full registry-driven sync is still Phase 2 (needs Evaluator at expand time).
} // namespace detail
// Issue #365: MAX_HYGIENE_DEPTH — upper bound on recursive
// clone_macro_body nesting. Exported from macro_expansion.ixx.
// Prevents stack overflow on pathological inputs
// (self-referential macro bodies, deeply nested quasiquote
// chains). Tuned to be much larger than any realistic macro
// body so well-formed programs never hit it; only
// pathological or adversarial inputs trigger the
// graceful-degradation path.
// Issue #2806: recursion depth is an explicit parameter on
// clone_macro_body_at_depth (not TLS / not process-global). TLS
// previously broke under concurrent top-level clones on different
// OS threads only if it were file-static; fiber multiplexing on one
// OS thread can still corrupt a TLS depth counter across yields.
// Depth-as-parameter is correct for both threads and fibers.
// Residual TLS mirror kept only for non-clone diagnostics that still
// observe "last known depth on this OS thread" (not authority).
// Issue #4716: every hygiene mirror below is EXECUTION CONTEXT, not a
// per-thread cache: a fiber that yields mid-walk and resumes on another
// worker must keep ITS expand's depth / limits (and a sibling fiber on the
// same worker must not observe them). They live in the running fiber's
// context; plain threads read their per-thread fallback context, so
// non-fiber behavior is unchanged.
int& s_hygiene_depth() noexcept {
    return aura::core::fiber_ctx::active().macro_depth;
}
// Issue #2023: MacroSelfEvo policy depth for this expand (set by
// macro_expand_all / top-level clone). Always ≤ MAX_HYGIENE_DEPTH.
// Default = hard limit so unconstrained paths keep historical behaviour.
int& s_effective_max_depth() noexcept {
    auto& ctx = aura::core::fiber_ctx::active();
    if (ctx.macro_effective_max_depth == 0)
        ctx.macro_effective_max_depth = MAX_HYGIENE_DEPTH; // default = hard limit
    return ctx.macro_effective_max_depth;
}
// Issue #2023: when false, rest-param hygiene gensym is skipped.
bool& s_allow_rest_hygiene() noexcept {
    return aura::core::fiber_ctx::active().macro_allow_rest_hygiene;
}
// Issue #2243: per-tenant / per-call mirrors of the 3 MacroSelfEvo policy
// knobs (force_hygienic, max_gensym_map_size, max_violations_per_fiber).
// Read inside clone_macro_body fallback paths + name_map insert guards;
// written from TopLevelMacroCapGuard ctor, restored in dtor so recursion
// stays consistent.
bool& s_force_hygienic() noexcept {
    return aura::core::fiber_ctx::active().macro_force_hygienic;
}
std::uint32_t& s_max_gensym_map_size() noexcept {
    return aura::core::fiber_ctx::active().macro_max_gensym_map;
}
std::uint32_t& s_max_violations_per_fiber() noexcept {
    return aura::core::fiber_ctx::active().macro_max_violations;
}
// Issue #4716 observability / AC probe: the hygiene depth + MacroSelfEvo
// policy the RUNNING context sees. Slots: 0 depth, 1 effective max depth,
// 2 allow-rest, 3 force-hygienic, 4 max gensym map, 5 max violations.
// Tests attach two contexts and prove a switch isolates both directions.
extern "C" std::int64_t aura_macro_hygiene_ctx_probe(int slot) noexcept {
    switch (slot) {
        case 0:
            return s_hygiene_depth();
        case 1:
            return s_effective_max_depth();
        case 2:
            return s_allow_rest_hygiene() ? 1 : 0;
        case 3:
            return s_force_hygienic() ? 1 : 0;
        case 4:
            return static_cast<std::int64_t>(s_max_gensym_map_size());
        case 5:
            return static_cast<std::int64_t>(s_max_violations_per_fiber());
        default:
            return -1;
    }
}
extern "C" void aura_macro_hygiene_ctx_probe_set(int slot, std::int64_t v) noexcept {
    switch (slot) {
        case 0:
            s_hygiene_depth() = static_cast<int>(v);
            break;
        case 1:
            s_effective_max_depth() = static_cast<int>(v);
            break;
        case 2:
            s_allow_rest_hygiene() = (v != 0);
            break;
        case 3:
            s_force_hygienic() = (v != 0);
            break;
        case 4:
            s_max_gensym_map_size() = static_cast<std::uint32_t>(v);
            break;
        case 5:
            s_max_violations_per_fiber() = static_cast<std::uint32_t>(v);
            break;
        default:
            break;
    }
}
// Issue #2804: process-wide test override for gensym-map ceiling. When
// non-zero, rename_binding_pre / rename_binding use this instead of the
// TLS s_max_gensym_map_size (TopLevelMacroCapGuard overwrites TLS from
// capability each expand). Production always leaves override at 0.
static std::atomic<std::uint32_t> g_test_max_gensym_map_size_override{0};
// Effective gensym-map-size cap (TLS policy or test override).
// Issue #3685: session policy for a clone walk — captured at top-level
// entry from check_macro_self_evo and threaded through the nested
// at_depth recursion (same explicit-parameter pattern as hygiene_depth,
// #2806). TLS mirrors (s_allow_rest_hygiene / s_max_gensym_map_size /
// s_force_hygienic) stay diagnostics-only: a fiber yield mid-walk must
// not let another fiber's top-level clone overwrite this walk's policy.
struct CloneSessionPolicy {
    bool allow_rest_hygiene = true;
    std::uint32_t max_gensym_map_size = 0;
    bool force_hygienic = false;
    // Issue #3981: depth==0 owns this flag; nested steal sets it so the
    // parent restore fires even when the process steal counter is a weak
    // 0-stub after the nested return. Not TLS.
    bool* nested_steal_abort = nullptr;
    // Issue #4309: id >= owned_floor && id < target.size() is this walk's
    // allocation. Sentinel (-1) snapshots target.size() at depth-0 entry,
    // after the session overwrite below. Rest-spine callers pass the size
    // from before the spine add_* so the fresh list/pair stays owned and
    // substituted caller args do not. Nested frames copy this field; not TLS.
    std::size_t owned_floor = static_cast<std::size_t>(-1);
    // Issue #6258 / #5195: runtime-shipped lib/std hygienic macro.
    bool stdlib_macro = false;
};
// Issue #3685: session-aware ceiling — process-wide test override wins,
// else the walk's captured session cap (not TLS).
static std::uint32_t effective_max_gensym_map_size(const CloneSessionPolicy& session) noexcept {
    const auto o = g_test_max_gensym_map_size_override.load(std::memory_order_relaxed);
    if (o > 0)
        return o;
    return session.max_gensym_map_size;
}
// Issue #2101: process-wide runtime caps (atomics for concurrent set+expand).
// Depth default = hard ceiling (no extra clamp). Pass default = 0 (no clamp).
// Env (read once on first access): AURA_MACRO_HYGIENE_DEPTH_CAP, AURA_MACRO_HYGIENE_PASS_CAP.
static std::atomic<int> g_runtime_hygiene_depth_cap{MAX_HYGIENE_DEPTH};
static std::atomic<int> g_runtime_hygiene_pass_cap{0};
static std::atomic<bool> g_runtime_caps_env_loaded{false};
static void ensure_runtime_caps_env_loaded() noexcept {
    bool expected = false;
    if (!g_runtime_caps_env_loaded.compare_exchange_strong(expected, true,
                                                           std::memory_order_acq_rel))
        return;
    if (const char* env = ::aura::config::raw(::aura::config::Key::AURA_MACRO_HYGIENE_DEPTH_CAP)) {
        char* end = nullptr;
        long v = std::strtol(env, &end, 10);
        if (end != env && v >= 1 && v <= MAX_HYGIENE_DEPTH)
            g_runtime_hygiene_depth_cap.store(static_cast<int>(v), std::memory_order_relaxed);
    }
    if (const char* env = ::aura::config::raw(::aura::config::Key::AURA_MACRO_HYGIENE_PASS_CAP)) {
        char* end = nullptr;
        long v = std::strtol(env, &end, 10);
        if (end != env && v >= 0 && v <= 1'000'000)
            g_runtime_hygiene_pass_cap.store(static_cast<int>(v), std::memory_order_relaxed);
    }
}
int hard_hygiene_depth_limit() noexcept {
    return MAX_HYGIENE_DEPTH;
}
int runtime_hygiene_depth_cap() noexcept {
    ensure_runtime_caps_env_loaded();
    return g_runtime_hygiene_depth_cap.load(std::memory_order_acquire);
}
int runtime_hygiene_pass_cap() noexcept {
    ensure_runtime_caps_env_loaded();
    return g_runtime_hygiene_pass_cap.load(std::memory_order_acquire);
}
bool set_hygiene_depth_cap(int n) noexcept {
    ensure_runtime_caps_env_loaded();
    // AC1: reject above hard ceiling and n < 1 (no silent raise/zero).
    if (n < 1 || n > MAX_HYGIENE_DEPTH)
        return false;
    g_runtime_hygiene_depth_cap.store(n, std::memory_order_release);
    return true;
}
bool set_hygiene_pass_cap(int n) noexcept {
    ensure_runtime_caps_env_loaded();
    if (n < 0)
        return false;
    g_runtime_hygiene_pass_cap.store(n, std::memory_order_release);
    return true;
}
extern std::atomic<std::uint8_t> g_macro_hygiene_last_limit_reason;
// Issue #3304 CI build fix: hook defined here (module purview sees the
// exported atomic) backing the declaration in core/capability_model.hh,
// which is included by non-module header TUs that cannot see the module
// export. Stamps the kHygieneLimitReasonCapabilityDeny (7) sentinel into
// the unified hygiene last-limit-reason atomic.
// Issue #3304 CI build fix: extern "C" bridge backing the declaration in
// core/capability_model.hh (non-module header TUs cannot see the module
// export of g_macro_hygiene_last_limit_reason). Stamps the
// kHygieneLimitReasonCapabilityDeny (7) sentinel into the unified hygiene
// last-limit-reason atomic.
extern "C" void aura_macro_hygiene_capability_deny_sentinel(void) noexcept {
    g_macro_hygiene_last_limit_reason.store(7, std::memory_order_relaxed);
}
void reset_hygiene_runtime_caps_for_test() noexcept {
    g_runtime_hygiene_depth_cap.store(MAX_HYGIENE_DEPTH, std::memory_order_release);
    g_runtime_hygiene_pass_cap.store(0, std::memory_order_release);
    // Keep env_loaded=true so tests control caps without env re-apply.
    g_runtime_caps_env_loaded.store(true, std::memory_order_release);
    g_macro_hygiene_last_limit_reason.store(0, std::memory_order_relaxed);
}
static void stamp_fiber_last_limit_reason(std::uint32_t fiber_id, std::uint8_t code) noexcept;
// Issue #4150: fiber-preferring effective read for the Agent string/query
// face (defined beside the map below).
[[nodiscard]] static std::uint8_t hygiene_last_limit_reason_effective() noexcept;
[[nodiscard]] static const char* hygiene_limit_reason_string_for(std::uint8_t code) noexcept {
    switch (code) {
        case 1:
            return "hygiene-gensym-ceiling";
        case 2:
            return "hygiene-depth-limit";
        case 3:
            return "hygiene-pass-limit";
        case 4:
            return "hygiene-macro-introduced";
        case 5:
            return "hygiene-rest-unmarked";
        // Issue #3303: nested-steal-abort stable agent-facing reason.
        // Mid-walk fiber steal during a clone walk (any depth). The
        // steal-abort path rolls back target FlatAST additions via
        // expand_ckpt.try_restore() and commits no name_map writes
        // (nm_ckpt was never captured at nested depth — top-level
        // owns name_map consistency for the whole subtree).
        case 6:
            return "steal-abort";
        // Issue #3304: capability-deny sentinel — paired with
        // kCapabilityDenyReason* family in capability_model.hh.
        // Agent tooling keys on this to switch into capability-replay
        // mode (which uses capability_deny_last_reason_string()).
        case 7:
            return "capability-deny";
        // Issue #3321: 16-slot ConcurrentCloneGuard rejects (append-only).
        case 8:
            return "same-flat-clone-reject";
        case 9:
            return "name-map-shared";
        // Issue #3544: production concurrent top-level clone refuse.
        case 10:
            return "concurrent-top-level-clone";
        default:
            return "";
    }
}
// Issue #3543: typed SE on hygiene fail so Agent dashboards distinguish
// hygiene-macro-introduced / hygiene-gensym-ceiling / hygiene-depth-limit /
// hygiene-rest-unmarked (and the other last_limit_reason strings). Reuses
// SecurityEventKind::MacroHygiene + hygiene_limit_reason_string_for (no
// second reason model). Soft/Off: one is_sandbox_active load, no emit.
static void emit_hygiene_limit_se(std::uint8_t code, std::uint32_t fiber_id) noexcept {
    if (!aura::core::sandbox::is_sandbox_active())
        return;
    const char* reason = hygiene_limit_reason_string_for(code);
    if (reason == nullptr || reason[0] == '\0')
        return;
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    const auto mid = aura::compiler::typed_audit::join_audit_and_se_mid(0);
    const auto epoch = aura::core::current_mutation_epoch();
    // Issue #3735: production refuse mid==0 is the join key (the
    // mid-fallback-refused SE). Do not synthesize epoch or 1 — those
    // diverge from query:security-audit mutation-id=0.
    emit_security_event_durable(SecurityEventKind::MacroHygiene, tenant_for_macro_self_evo_check(),
                                mid, epoch,
                                /*effect_bits=*/0, "macro-hygiene", reason,
                                /*denied=*/true, static_cast<std::int64_t>(fiber_id));
    g_hygiene_violation_se_emit_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #4293: production cross-flat expand zeros non-homologous
// provenance table indices. MacroIntroduced stays. One observe-only
// MacroHygiene row per walk (denied=false) so Agent replay sees
// cross-flat-provenance-zeroed. Not a last_limit stamp and not a
// new counter — the expand itself still succeeds.
static void note_cross_flat_provenance_zeroed() noexcept {
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    const auto mid = aura::compiler::typed_audit::join_audit_and_se_mid(0);
    const auto epoch = aura::core::current_mutation_epoch();
    emit_security_event_durable(SecurityEventKind::MacroHygiene, tenant_for_macro_self_evo_check(),
                                mid, epoch,
                                /*effect_bits=*/0, "macro-hygiene", "cross-flat-provenance-zeroed",
                                /*denied=*/false, /*fiber_id=*/0);
}
void note_hygiene_last_limit_reason_for_fiber(std::uint32_t fiber_id, std::uint8_t code) noexcept {
    // Issue #3215 / #3341: extra store only on reject/detection (callers
    // already returned on the quiet !is_macro_introduced / rest-already-stamped
    // path). Global atomic stays for aggregate dashboards (last-writer-wins);
    // per-fiber FiberHygieneStats.last_limit_reason is the Agent-correlation
    // surface under concurrent expand / mutate.
    // Expand ceiling reasons (pass / depth / gensym) must not clobber a
    // mutate default-deny. Agents key on hygiene-macro-introduced (4)
    // and hygiene-rest-unmarked (5); a later half-expand pass-limit is
    // a follow-on of the same deny, not a new reason.
    if (code == kHygieneLimitReasonPassLimit || code == kHygieneLimitReasonDepthLimit ||
        code == kHygieneLimitReasonGensymCeiling) {
        const auto cur = g_macro_hygiene_last_limit_reason.load(std::memory_order_relaxed);
        if (cur == kHygieneLimitReasonMacroIntroduced || cur == kHygieneLimitReasonRestUnmarked) {
            // Issue #3888: keep Agent-facing 4/5, but still stamp fiber + SE
            // so a follow-on ceiling in the same expand is observable.
            stamp_fiber_last_limit_reason(fiber_id, code);
            emit_hygiene_limit_se(code, fiber_id);
            return;
        }
    }
    g_macro_hygiene_last_limit_reason.store(code, std::memory_order_relaxed);
    stamp_fiber_last_limit_reason(fiber_id, code);
    emit_hygiene_limit_se(code, fiber_id);
}
void note_hygiene_last_limit_reason(std::uint8_t code) noexcept {
    note_hygiene_last_limit_reason_for_fiber(static_cast<std::uint32_t>(aura_fiber_current_id()),
                                             code);
}
const char* hygiene_last_limit_reason_string() noexcept {
    // Issue #4150: the Agent string face prefers this fiber's
    // FiberHygieneStats.last_limit_reason — the same #4034/#4078
    // expand-deny authority as aura_hygiene_expand_deny_blocks_eval —
    // instead of the process-global last-writer-wins atomic that a peer
    // fiber's deny can overwrite before dashboards sample the string.
    // The process atomic stays the dashboard aggregate and the fallback
    // when the fiber slot is 0 (e.g. the #4149 mutate capability-deny
    // stamps only the process sentinel). Same string face — no rename;
    // Soft/Off unchanged (plain reads only).
    return hygiene_limit_reason_string_for(hygiene_last_limit_reason_effective());
}
// Combine hard ceiling + process runtime + optional capability depth.
// capability_depth<=0 means "no capability clamp" (Off / unconstrained).
static int combine_depth_limit(int capability_depth) noexcept {
    ensure_runtime_caps_env_loaded();
    int lim = MAX_HYGIENE_DEPTH;
    const int rt = g_runtime_hygiene_depth_cap.load(std::memory_order_acquire);
    if (rt > 0 && rt < lim)
        lim = rt;
    if (capability_depth > 0 && capability_depth < lim)
        lim = capability_depth;
    if (lim < 1)
        lim = 1;
    return lim;
}
int effective_hygiene_depth_limit() noexcept {
    ensure_runtime_caps_env_loaded();
    using aura::core::capability::check_macro_self_evo;
    const auto tenant = tenant_for_macro_self_evo_check();
    const bool sandbox_active = aura::core::sandbox::is_sandbox_active();
    // Issue #4447: read-only limit probe. Deny still counts; no audit row.
    const auto chk = check_macro_self_evo(tenant, sandbox_active, /*wildcard_ok=*/false,
                                          /*call_fiber_id=*/0, /*caller_mid=*/0,
                                          /*record=*/false);
    int cap_depth = 0;
    if (chk.allowed && chk.effective.max_depth > 0)
        cap_depth = static_cast<int>(chk.effective.max_depth);
    // Issue #3028: TLS s_effective_max_depth is diagnostics only — not
    // authority for rename/ceiling. Live limit is hard + runtime + capability.
    return combine_depth_limit(cap_depth);
}
int effective_hygiene_pass_cap() noexcept {
    ensure_runtime_caps_env_loaded();
    using aura::core::capability::check_macro_self_evo;
    const auto tenant = tenant_for_macro_self_evo_check();
    const bool sandbox_active = aura::core::sandbox::is_sandbox_active();
    // Issue #4447: read-only limit probe. Deny still counts; no audit row.
    const auto chk = check_macro_self_evo(tenant, sandbox_active, /*wildcard_ok=*/false,
                                          /*call_fiber_id=*/0, /*caller_mid=*/0,
                                          /*record=*/false);
    int lim = 0; // 0 = no extra clamp
    const int rt = g_runtime_hygiene_pass_cap.load(std::memory_order_acquire);
    if (rt > 0)
        lim = rt;
    if (chk.allowed && chk.effective.max_expansion_passes > 0) {
        const int cap = static_cast<int>(chk.effective.max_expansion_passes);
        if (lim <= 0 || cap < lim)
            lim = cap;
    }
    return lim;
}
// Issue #2023: MacroSelfEvo gate counters (also mirrored in capability metrics).
std::atomic<std::uint64_t> g_macro_self_evo_denied_total{0};
std::atomic<std::uint64_t> g_macro_self_evo_allowed_total{0};
std::atomic<std::uint64_t> g_macro_self_evo_pass_clamp_total{0};
std::atomic<std::uint64_t> g_macro_self_evo_depth_clamp_total{0};
// Issue #2243: surfaces for the 3 new MacroSelfEvo enforcement modes
// (force_hygienic deny, gensym-map-size exceeded). Both bumped from the
// enforcement sites in clone_macro_body.
std::atomic<std::uint64_t> g_macro_self_evo_force_hygienic_denied_total{0};
std::atomic<std::uint64_t> g_macro_self_evo_gensym_map_size_exceeded_total{0};
// Issue #2804: clone-walk rename_binding ceiling denials (distinct from
// pre-scan rename_binding_pre bumps of gensym_map_size_exceeded_total).
std::atomic<std::uint64_t> g_clone_walk_gensym_ceiling_exceeded_total{0};
// Issue #3029: last Agent-visible limit reason (not a new hot-path metric).
// 0=none 1=hygiene-gensym-ceiling 2=hygiene-depth-limit 3=hygiene-pass-limit
// Issue #3215: 4=hygiene-macro-introduced 5=hygiene-rest-unmarked
std::atomic<std::uint8_t> g_macro_hygiene_last_limit_reason{0};
// Issue #2811: rename_binding_pre ceiling denials that correctly leave
// hyg_ctr unadvanced (pre-#2811: hyg_ctr++ ran before the size check →
// serial drift + missing name_map entry). Counts prevented-drift events.
std::atomic<std::uint64_t> g_gensym_serial_drift_total{0};
// Issue #2805: dotted-rest force-repair fallback refused to map a
// hygiene_builtins name into name_map (would silently rename builtins).
std::atomic<std::uint64_t> g_dotted_rest_builtin_rename_prevented_total{0};
// Forward decl — body runs under MacroSelfEvo TLS depth policy set by expand entry.
static aura::ast::NodeId macro_expand_all_body(aura::ast::FlatAST& flat,
                                               aura::ast::StringPool& pool, aura::ast::NodeId root,
                                               int max_passes, bool stdlib_module = false);
// Issue #1245 Phase 1: concurrent hygiene / dirty observability.
std::atomic<std::uint64_t> g_macro_clone_concurrent_fiber_total{0};
std::atomic<std::uint64_t> g_macro_clone_hygiene_dirty_total{0};
// Issue #2806: top-level clone_macro_body entered while another top-level
// clone is already in-flight (g_macro_clone_in_flight was already > 0).
// Counts concurrent top-level depth=0 entries (threads/fibers).
std::atomic<std::uint64_t> g_clone_macro_body_concurrent_top_level_total{0};
// Issue #2807: pre_scan treated unquote-splicing as template scope (would
// gensym caller-scope bindings). Bumped when the boundary is recognized
// and recursion stops (parity with unquote).
std::atomic<std::uint64_t> g_unquote_splicing_hygiene_mismatch_total{0};
// Issue #2021: how many top-level clone_macro_body calls are live
// across threads, and the high-water mark (peak concurrent).
std::atomic<std::uint64_t> g_macro_clone_in_flight{0};
std::atomic<std::uint64_t> g_macro_clone_concurrent_peak{0};
// Issue #3028: same-FlatAST concurrent top-level clone reject + steal abort.
// 0=none 1=capability 2=same-flat 3=steal-abort 4=shared-name-map (#3094).
std::atomic<std::uint64_t> g_macro_clone_same_flat_reject_total{0};
std::atomic<std::uint64_t> g_macro_clone_steal_abort_total{0};
// Issue #3303: nested-depth steal-check observation (metric only).
// Bumped on each nested clone walk (depth>0) that reaches the
// steal-check site at new_id != NULL_NODE, regardless of whether a
// steal was detected. Top-level depth does not bump this —
// g_macro_clone_steal_abort_total covers the top-level detection path.
std::atomic<std::uint64_t> g_macro_clone_nested_steal_check_total{0};
// Issue #3094: shared name_map pointer concurrent top-level clone reject.
// Bumped when two top-level clones try to claim the same name_map under
// production (Restricted/Strict or force_hygienic). Soft/Off zero-cost
// (claim is gated on is_sandbox_active()). name_map clone uses the same
// lock-free hashed-slot pattern as g_same_flat_slots (#3028) — different
// side table keyed by the name_map pointer (lower-bit hash to a slot).
std::atomic<std::uint64_t> g_macro_clone_name_map_shared_reject_total{0};
std::atomic<std::uint8_t> g_macro_clone_last_reject_reason{0};
namespace {
    // Lock-free hashed slot: same FlatAST address → reject second top-level
    // writer. Different flats that collide are allowed (cross-flat OK).
    // Issue #3321: same-flat reject still uses this 16-slot CAS; Agent
    // reason is kHygieneLimitReasonSameFlatReject (stable string), not
    // counter-only. Do not enlarge the table.
    constexpr int kSameFlatSlots = 16;
    std::atomic<std::uintptr_t> g_same_flat_slots[kSameFlatSlots]{};
    [[nodiscard]] int same_flat_slot(const aura::ast::FlatAST* t) noexcept {
        return static_cast<int>((reinterpret_cast<std::uintptr_t>(t) >> 4) &
                                static_cast<std::uintptr_t>(kSameFlatSlots - 1));
    }
    // Issue #3981: 16-slot table stays append-only (#3321). Hash collision
    // with a *different* address used to allow without storing self, so two
    // clones of Y both proceeded while X pinned hash(Y). Linear probe +1..+15
    // still fits the table: empty → CAS self; same address → reject; other
    // address → next slot; table full of others → reject. Existing reasons
    // (same-flat-clone-reject / name-map-shared) — no new code.
    [[nodiscard]] bool claim_addr_slot(std::atomic<std::uintptr_t>* slots, int n, int start,
                                       std::uintptr_t addr) noexcept {
        for (int i = 0; i < n; ++i) {
            auto& slot = slots[(start + i) & (n - 1)];
            std::uintptr_t expected = 0;
            if (slot.compare_exchange_strong(expected, addr, std::memory_order_acq_rel,
                                             std::memory_order_acquire))
                return true;
            if (expected == addr)
                return false;
        }
        return false;
    }
    void release_addr_slot(std::atomic<std::uintptr_t>* slots, int n,
                           std::uintptr_t addr) noexcept {
        for (int i = 0; i < n; ++i) {
            std::uintptr_t expected = addr;
            if (slots[i].compare_exchange_strong(expected, 0, std::memory_order_release,
                                                 std::memory_order_relaxed))
                return;
        }
    }
    [[nodiscard]] bool claim_same_flat_clone(const aura::ast::FlatAST* t) noexcept {
        if (!t)
            return true;
        const auto addr = reinterpret_cast<std::uintptr_t>(t);
        return claim_addr_slot(g_same_flat_slots, kSameFlatSlots, same_flat_slot(t), addr);
    }
    // Issue #3094: parallel lock-free hashed-slot for name_map pointer.
    // Different side table keyed by name_map address (lower-bit hash).
    // Two top-level clones sharing the same name_map pointer under
    // production reject (stable reason 4 = hygiene-name-map-shared).
    // Empty slot (==0) = unclaimed. Issue #3981: colliding different
    // maps probe; they no longer skip the exclusive-writer belt.
    constexpr int kNameMapSlots = 16;
    std::atomic<std::uintptr_t> g_name_map_slots[kNameMapSlots]{};
    [[nodiscard]] int name_map_slot(const void* m) noexcept {
        return static_cast<int>((reinterpret_cast<std::uintptr_t>(m) >> 4) &
                                static_cast<std::uintptr_t>(kNameMapSlots - 1));
    }
    [[nodiscard]] bool claim_name_map_clone(const void* m) noexcept {
        if (!m)
            return true;
        const auto addr = reinterpret_cast<std::uintptr_t>(m);
        return claim_addr_slot(g_name_map_slots, kNameMapSlots, name_map_slot(m), addr);
    }
    void release_name_map_clone(const void* m) noexcept {
        if (!m)
            return;
        release_addr_slot(g_name_map_slots, kNameMapSlots, reinterpret_cast<std::uintptr_t>(m));
    }
    void release_same_flat_clone(const aura::ast::FlatAST* t) noexcept {
        if (!t)
            return;
        release_addr_slot(g_same_flat_slots, kSameFlatSlots, reinterpret_cast<std::uintptr_t>(t));
    }
    // Issue #3981: light-link hosts use the weak steal-total stub (always 0).
    // Nested steal inject is a per-walk delta the depth==0 sticky observes.
    std::atomic<std::uint64_t> g_clone_walk_steal_inject{0};
    std::atomic<int> g_arm_nested_steal_inject{0};
} // namespace
extern "C" __attribute__((weak)) std::uint64_t
aura_fiber_static_cross_fiber_mutation_safe_steal_total(void) {
    return 0;
}
// Issue #1247–#1248 Phase 1: macro-origin provenance + hygiene tracer.
std::atomic<std::uint64_t> g_macro_origin_provenance_errors{0};
std::atomic<std::uint64_t> g_hygiene_tracer_expansions{0};
std::atomic<std::uint64_t> g_hygiene_tracer_depth_max{0};
// Issue #2097: per-fiber hygiene metrics for Agent query under concurrent
// self-evo / fiber-steal. Mutex-guarded; populated only on expand entry/exit
// + violation path bumps (same hot path that already bumps the global atomics).
// Zero-cost-when-not-requested: hash lookups amortized, queries that don't
// pass a fiber_id see nothing. #2018 rest-param gensym-map-size is left at
// 0 here (placeholder for forward compat; future rest-param tracker can
// bump it on pre-scan entry).
namespace {
    inline std::mutex g_fiber_hygiene_mu{};
    // Issue #3544: process-global try_lock for production top-level clone.
    // Soft/Off never touches this (zero contention). Not a mutex registry —
    // one lock, held by ConcurrentCloneGuard for the duration of depth==0.
    inline std::mutex g_top_level_clone_mu{};
} // namespace
inline std::unordered_map<std::uint32_t, FiberHygieneStats> g_fiber_hygiene_map{};
inline std::atomic<std::uint64_t> g_fiber_hygiene_query_total{0};
inline std::atomic<std::uint64_t> g_fiber_hygiene_violation_per_fiber_total{0};
// Issue #3575: LRU seq + eviction total (append END of the #2097 family).
inline std::atomic<std::uint64_t> g_fiber_hygiene_touch_seq{0};
std::atomic<std::uint64_t> g_fiber_hygiene_stats_evicted_total{0};
// Caller holds g_fiber_hygiene_mu. Prefer idle (clone_in_flight==0);
// if every slot is in-flight, still evict LRU so size stays ≤ cap.
static void evict_one_fiber_hygiene_slot() noexcept {
    auto victim = g_fiber_hygiene_map.end();
    std::uint64_t best = ~std::uint64_t{0};
    for (auto it = g_fiber_hygiene_map.begin(); it != g_fiber_hygiene_map.end(); ++it) {
        if (it->second.clone_in_flight != 0)
            continue;
        if (it->second.last_touch_seq <= best) {
            best = it->second.last_touch_seq;
            victim = it;
        }
    }
    if (victim == g_fiber_hygiene_map.end()) {
        best = ~std::uint64_t{0};
        for (auto it = g_fiber_hygiene_map.begin(); it != g_fiber_hygiene_map.end(); ++it) {
            if (it->second.last_touch_seq <= best) {
                best = it->second.last_touch_seq;
                victim = it;
            }
        }
    }
    if (victim == g_fiber_hygiene_map.end())
        return;
    g_fiber_hygiene_map.erase(victim);
    g_fiber_hygiene_stats_evicted_total.fetch_add(1, std::memory_order_relaxed);
}
static FiberHygieneStats& ensure_fiber_hygiene_slot(std::uint32_t fiber_id) noexcept {
    const auto seq = g_fiber_hygiene_touch_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    if (auto it = g_fiber_hygiene_map.find(fiber_id); it != g_fiber_hygiene_map.end()) {
        it->second.last_touch_seq = seq;
        return it->second;
    }
    while (g_fiber_hygiene_map.size() >= kFiberHygieneStatsMapCap)
        evict_one_fiber_hygiene_slot();
    auto& slot = g_fiber_hygiene_map[fiber_id];
    slot.last_touch_seq = seq;
    return slot;
}
// Issue #2241: per-fiber hygiene violation budget. When non-zero, an
// Agent / supervisor can deny further expand on fibers that have
// accumulated more than `budget` violations — Agent-throttlable
// surface (refine #2097 FiberHygieneStats). Default 0 = unlimited
// (relaxed-by-default, matches #2228 / #2235 / #2238 pattern). Set
// via AURA_MACRO_SELF_EVO_FIBER_VIOLATION_BUDGET env or
// aura_macro_self_evo_set_fiber_violation_budget(n). Zero-cost early
// out: a single atomic load + branch in clone_macro_body entry.
inline std::atomic<std::uint64_t> g_macro_self_evo_fiber_violation_budget{0};
inline std::atomic<std::uint64_t> g_macro_self_evo_fiber_violation_deny_total{0};
inline void bump_fiber_hygiene_on_enter(std::uint32_t fiber_id, int depth) noexcept {
    std::scoped_lock lock(g_fiber_hygiene_mu);
    auto& slot = ensure_fiber_hygiene_slot(fiber_id);
    slot.depth = depth;
    slot.clone_in_flight = 1;
}
// Issue #3341: per-fiber last_limit_reason (same codes as the process
// atomic). Called from note_hygiene_last_limit_reason* on reject only —
// no new TLS, no quiet-path walk.
static void stamp_fiber_last_limit_reason(std::uint32_t fiber_id, std::uint8_t code) noexcept {
    std::scoped_lock lock(g_fiber_hygiene_mu);
    ensure_fiber_hygiene_slot(fiber_id).last_limit_reason = code;
}
// Issue #4150: fiber-preferring effective read for the Agent string/query
// face. Per-fiber FiberHygieneStats.last_limit_reason is the expand-deny
// authority (#4034/#4078); the process global is the dashboard aggregate
// (last-writer-wins) and the fallback when this fiber's slot is 0 (the
// #4149 mutate capability-deny deliberately stamps only the process
// sentinel). Quiet map read — no query-counter bump (mirrors the #4078
// blocks_eval consult; get_fiber_hygiene_metrics would bump it).
[[nodiscard]] static std::uint8_t hygiene_last_limit_reason_effective() noexcept {
    const auto fid = static_cast<std::uint32_t>(aura_fiber_current_id());
    {
        std::scoped_lock lock(g_fiber_hygiene_mu);
        if (auto it = g_fiber_hygiene_map.find(fid); it != g_fiber_hygiene_map.end()) {
            if (const auto fr = it->second.last_limit_reason; fr != 0)
                return fr;
        }
    }
    return g_macro_hygiene_last_limit_reason.load(std::memory_order_relaxed);
}
inline void bump_fiber_hygiene_on_violation(std::uint32_t fiber_id) noexcept {
    std::scoped_lock lock(g_fiber_hygiene_mu);
    ensure_fiber_hygiene_slot(fiber_id).violations += 1;
    g_fiber_hygiene_violation_per_fiber_total.fetch_add(1, std::memory_order_relaxed);
}
inline void bump_fiber_hygiene_on_exit(std::uint32_t fiber_id,
                                       std::size_t name_map_size_snapshot = 0u) noexcept {
    // Issue #2097: on exit we don't remove the entry — keep last snapshot
    // for agent diagnostic. depth zeroed so re-entry bumps cleanly.
    // Issue #2241: caller passes name_map->size() (or 0 if no name_map)
    // so gensym_map_size reflects the live hygiene rename occupancy of
    // this expand, not a placeholder zero. Bumped under the same lock
    // as depth/violations so the snapshot is consistent.
    std::scoped_lock lock(g_fiber_hygiene_mu);
    auto& slot = ensure_fiber_hygiene_slot(fiber_id);
    slot.depth = 0;
    slot.gensym_map_size = name_map_size_snapshot;
    slot.clone_in_flight = 0;
}
// Issue #3544: steal mid-clone / provenance-repin unwind. Reuses
// g_fiber_hygiene_map (no second partial-clone table). Soft callers
// still run this on steal abort — map write is already fail-path.
inline void unwind_fiber_hygiene_on_steal(std::uint32_t fiber_id) noexcept {
    if (fiber_id == 0)
        return;
    std::scoped_lock lock(g_fiber_hygiene_mu);
    auto it = g_fiber_hygiene_map.find(fiber_id);
    if (it == g_fiber_hygiene_map.end())
        return;
    it->second.depth = 0;
    it->second.gensym_map_size = 0;
    it->second.clone_in_flight = 0;
}
FiberHygieneStats get_fiber_hygiene_metrics(std::uint32_t fiber_id) noexcept {
    g_fiber_hygiene_query_total.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock(g_fiber_hygiene_mu);
    auto it = g_fiber_hygiene_map.find(fiber_id);
    return it == g_fiber_hygiene_map.end() ? FiberHygieneStats{} : it->second;
}
// Issue #3787: strong def — see forward decl above (#3684 comment).
[[nodiscard]] bool inner_expand_production_limit_deny_all() noexcept {
    if (inner_expand_production_limit_deny())
        return true;
    const auto fid = static_cast<std::uint32_t>(aura_fiber_current_id());
    const auto fr = get_fiber_hygiene_metrics(fid).last_limit_reason;
    return fr == kHygieneLimitReasonSameFlatReject || fr == kHygieneLimitReasonNameMapShared ||
           fr == kHygieneLimitReasonConcurrentTopLevel;
}
std::size_t fiber_hygiene_stats_map_size() noexcept {
    std::scoped_lock lock(g_fiber_hygiene_mu);
    return g_fiber_hygiene_map.size();
}
// Issue #4034-residual: retire THIS fiber's pre-walk deny stamps at
// top-level walk entry. #4034 made the per-fiber last_limit_reason the
// deny authority for 1/2/3/6/7, but only a SUCCESSFUL top-level exit
// retires the slot — a walk that denied kept its own stamp armed, so the
// next walk on the same fiber aborted at the first consult before any
// fresh ceiling could stamp (hygiene reason ACs #3062 / #3651 / #3608
// saw restore pass with global=0). Peer fibers are unaffected (per-fiber
// slots); 4/5 stay Agent-facing sticky (#3888).
inline void retire_own_fiber_pre_walk_deny() noexcept {
    const auto fid = static_cast<std::uint32_t>(aura_fiber_current_id());
    std::scoped_lock lock(g_fiber_hygiene_mu);
    if (auto it = g_fiber_hygiene_map.find(fid); it != g_fiber_hygiene_map.end()) {
        const auto fr = it->second.last_limit_reason;
        if (fr == kHygieneLimitReasonDepthLimit || fr == kHygieneLimitReasonPassLimit ||
            fr == kHygieneLimitReasonStealAbort || fr == kHygieneLimitReasonCapabilityDeny ||
            fr == kHygieneLimitReasonGensymCeiling || fr == kHygieneLimitReasonSameFlatReject ||
            fr == kHygieneLimitReasonNameMapShared || fr == kHygieneLimitReasonConcurrentTopLevel)
            it->second.last_limit_reason = 0;
    }
}
// Issue #1652: clone_macro_body expand observability counters (paired with
// #1611 MacroIntroduced hygiene gate). Bumped at the success path +
// early-return hygiene-violation paths inside clone_macro_body. Exposed via
// the C-linkage accessor + composed into existing (query:pattern-hygiene-stats)
// primitive surface (no new primitive per #1632 “原语最小化” directive).
std::atomic<std::uint64_t> g_macro_expansion_total{0};
std::atomic<std::uint64_t> g_macro_introduced_nodes_created_total{0};
std::atomic<std::uint64_t> g_hygiene_violation_in_macro_expand_total{0};
// Issue #2018 / #2169: rest-param gensyms applied in clone_macro_body
// pre-scan / rename path (`__rest_<name>_<serial>`). Folded into
// macro-hygiene-stats / reflect:hygiene-stats.
std::atomic<std::uint64_t> g_macro_rest_param_hygiene_total{0};
// Issue #2169: incomplete rest hygiene (rename skipped while policy on).
std::atomic<std::uint64_t> g_macro_rest_param_hygiene_incomplete_total{0};
// Process-wide serial for concurrent fiber uniqueness of rest gensyms.
std::atomic<std::uint64_t> g_macro_rest_gensym_serial{0};
// Issue #4419: ordinary binding gensyms. hyg_ctr restarts at 0 on every
// clone, so two clones on one StringPool re-intern __name_0 and a later
// let captures the earlier reference. This serial does not reset. Call
// only after the ceiling deny returns (#2811 — no fetch_add on deny).
// Not a query key. Rest gensyms stay on g_macro_rest_gensym_serial.
static std::atomic<std::uint64_t> g_macro_binding_gensym_serial{0};
static std::uint64_t bind_gensym_serial() noexcept {
    return g_macro_binding_gensym_serial.fetch_add(1, std::memory_order_relaxed);
}
// Issue #2019: post-expand MacroIntroduced generation restamp calls.
std::atomic<std::uint64_t> g_macro_restamp_after_flat_total{0};
// Issue #2096: per-cloned-subtree restamp counter (subtree-local coherence
// at expand exit + critical mutate entry). Bumped when NodeId-rooted
// restamp_macro_introduced_subtree actually repinned ≥1 node.
std::atomic<std::uint64_t> g_macro_expand_mutate_restamp_total{0};
// Issue #2098: per-cloned-subtree schema-cache + dirty/provenance
// stamp counter for the MacroIntroduced clone path. Bumped once per
// MacroIntroduced node that received apply_macro_dirty_bits(cur, kMacroExpansion)
// + set_provenance() stamp in the iterative walk inside clone_macro_body.
// Covers rest-param + nested qq + schema_cache copy paths, giving
// Agents / observability dashboards visibility into the stamping rate
// (previously silent). Surfaces via (query:macro-schema-cache-dirty-stamp-stats).
std::atomic<std::uint64_t> g_macro_schema_cache_dirty_stamped_total{0};
// Issue #2239: per-rest-param + nested-qq breakdown for the schema_cache
// stamping path. Bumped once per rest-param binding that the qq-aware
// pre_scan discovered while walking through a (quasiquote ...) template
// body (Call to 'quasiquote' = recursive scan; Call to 'unquote' = stop).
// Tracks the "rest-param nested in qq" path separately from the existing
// rest_param_hygiene_total counter so Agents can see the nested-qq
// coverage as its own observability dimension. Surfaces via
// (query:macro-schema-cache-dirty-stamp-stats) under
// `rest-param-nested-qq-hits-total`.
std::atomic<std::uint64_t> g_macro_rest_param_nested_qq_hits_total{0};
// Issue #2239: per-rest-list node stamp counter for the freshly
// allocated `(list remaining...)` Call in expand_inner_macros +
// macro_expand_all_body rest-param paths. Bumped once per spine node
// (the freshly allocated Call + `list`/`cons` head, or pair cells)
// that stamp_rest_param_hygiene applied kMacroExpansion dirty bit +
// set_provenance + copied schema_cache from the source rest binding.
// Issue #3468: remaining argument NodeIds are not spine.
// Mirrors the g_macro_schema_cache_dirty_stamped_total pattern
// (file-level atomic + C-linkage reader). Surfaces via
// (query:macro-schema-cache-dirty-stamp-stats) under
// `schema-cache-rest-stamped-total`.
std::atomic<std::uint64_t> g_macro_schema_cache_rest_stamped_total{0};
// Issue #2808: stamp_rest_param_hygiene also sets SyntaxMarker::MacroIntroduced
// so is_macro_introduced() gates (replace-subtree / rebind) see rest lists.
// set_total = nodes newly marked MacroIntroduced; skipped_total = already
// MacroIntroduced (or out-of-range skip before stamp).
std::atomic<std::uint64_t> g_stamp_rest_param_marker_set_total{0};
std::atomic<std::uint64_t> g_stamp_rest_param_marker_skipped_total{0};
// Issue #2809: expand_inner_macros qq-unwrap restamp migration metrics.
// targeted = parent+unwrapped subgraph restamp (default hot path);
// full = residual restamp_all_node_generations fallback (threshold /
// migration tracking; should stay ~0 in production after #2809).
std::atomic<std::uint64_t> g_macro_expand_targeted_restamp_total{0};
std::atomic<std::uint64_t> g_macro_expand_full_restamp_total{0};
// Issue #2810: clone_macro_body MacroIntroduced repin dual-wrote into
// per-CompilerMetrics (Evaluator wired). Complements the always-on
// file-level g_repin_fallback_total so multi-tenant dashboards
// can see per-Evaluator clone rate.
std::atomic<std::uint64_t> g_clone_macro_provenance_per_evaluator_total{0};
// Issue #3543: typed MacroHygiene SE emits from note_hygiene_last_limit_reason
// (fail-path only). Append END per #2906.
std::atomic<std::uint64_t> g_hygiene_violation_se_emit_total{0};
// Issue #3544: production concurrent top-level clone refuse (try_lock miss).
std::atomic<std::uint64_t> g_clone_macro_body_concurrent_refused_total{0};
// Issue #2176: selective unstamp for MacroIntroduced subtrees (Agent
// experimental rollback path). Bumped per successful unstamp via the
// C-linkage helper aura_unstamp_macro_introduced_with_counter below.
// Mirrors the g_macro_restamp_after_flat_total pattern (file-level
// atomic bumped by the helper, NOT by the FlatAST method itself — the
// method only updates the per-instance FlatAST member, which the
// snapshot function syncs into CompilerMetrics).
std::atomic<std::uint64_t> g_unstamp_macro_introduced_total{0};
// Issue #2237: agent-driven rollback counter (always bumps on every
// mutate:rollback-macro-introduced call regardless of strict-mode).
// Distinct from g_unstamp_macro_introduced_total which counts the
// nodes actually unstampped; this counts the rollback ops invoked.
// AC2 / AC3: query:macro-hygiene-stats exposes both via dedicated keys.
std::atomic<std::uint64_t> g_rollback_macro_introduced_total{0};
// Issue #2237: strict-audited rollback counter. Bumps only when
// `g_macro_expand_sandbox_strict` is set AND the rollback actually
// unstampped >=1 node. AC4: paired with SecurityEventKind::
// MacroHygieneRollbackOnStrict emit (via append_security_event into
// g_security_event_ring() and SecurityEventWAL if enabled).
std::atomic<std::uint64_t> g_rollback_strict_audited_total{0};
// Issue #2235: process-wide strict-mode flag for cross-FlatAST clone
// hygiene gate. When 0 (default = relaxed mode), the cross-flat
// post-restamp validate is counter-only (no abort, no second-pass
// restamp) — production-safe, just bumps the
// g_hygiene_violation_in_macro_expand_total counter on drift. When 1
// (sandbox-strict / MacroSelfEvo force-hygienic), violations > 0
// trigger a forced second-pass restamp on the target + audit-worthy
// stderr warning. Settable via aura_macro_set_expand_sandbox_strict(1)
// or runtime hook — opt-in for tests + sandbox-strict runtimes, not
// the production default. Mirrors the existing g_* file-atomic pattern
// (file-local atomic + C-linkage reader / setter).
std::atomic<std::uint64_t> g_macro_expand_sandbox_strict{0};
// Issue #1652: C-linkage accessors so the (query:pattern-hygiene-stats)
// primitive can read these file-level atomics from another TU without the
// Evaluator module import (paired pattern with #1648 reflect.hh +
// #1651 macro_expansion.cpp).
// C-linkage readers: atomics live in this namespace (not ::global),
// so use unqualified names — ::g_* fails under modules (#1652/#1757).
extern "C" {
inline std::uint64_t aura_macro_expansion_total_v_read() noexcept {
    return g_macro_expansion_total.load(std::memory_order_relaxed);
}
inline std::uint64_t aura_macro_introduced_nodes_created_total_v_read() noexcept {
    return g_macro_introduced_nodes_created_total.load(std::memory_order_relaxed);
}
inline std::uint64_t aura_hygiene_violation_in_macro_expand_total_v_read() noexcept {
    return g_hygiene_violation_in_macro_expand_total.load(std::memory_order_relaxed);
}
// Non-inline: other TUs (query:macro-hygiene-stats) read this counter.
std::uint64_t aura_macro_rest_param_hygiene_total_v_read() noexcept {
    return g_macro_rest_param_hygiene_total.load(std::memory_order_relaxed);
}
std::uint64_t aura_macro_rest_param_hygiene_incomplete_total_v_read() noexcept {
    return g_macro_rest_param_hygiene_incomplete_total.load(std::memory_order_relaxed);
}
std::uint64_t aura_macro_rest_gensym_serial_v_read() noexcept {
    return g_macro_rest_gensym_serial.load(std::memory_order_relaxed);
}
std::uint64_t aura_macro_restamp_after_flat_total_v_read() noexcept {
    return g_macro_restamp_after_flat_total.load(std::memory_order_relaxed);
}
// Issue #2096: per-cloned-subtree MacroIntroduced restamp counter
// (subtree-local coherence at expand exit + critical mutate entry).
std::uint64_t aura_macro_expand_mutate_restamp_total_v_read() noexcept {
    return g_macro_expand_mutate_restamp_total.load(std::memory_order_relaxed);
}
// Issue #2176: C-linkage helper for the mutate:rollback-macro-introduced
// primitive. Calls FlatAST::unstamp_macro_introduced (the per-instance
// method, which updates the FlatAST member for snapshot) AND bumps the
// file-level g_unstamp_macro_introduced_total (which the C-linkage
// accessor reads for cross-TU query stats). Same pattern as
// restamp_after_expand() for the restamp counter — method updates
// FlatAST member, helper bumps file-level atomic.
extern "C" std::uint64_t aura_unstamp_macro_introduced_with_counter(void* flat_ptr,
                                                                    std::uint32_t root,
                                                                    int keep_provenance) noexcept {
    auto* flat = static_cast<aura::ast::FlatAST*>(flat_ptr);
    if (!flat)
        return 0;
    const auto n =
        flat->unstamp_macro_introduced(static_cast<aura::ast::NodeId>(root), keep_provenance != 0);
    if (n > 0)
        g_unstamp_macro_introduced_total.fetch_add(n, std::memory_order_relaxed);
    return n;
}
// Issue #2176: selective unstamp for MacroIntroduced subtrees (Agent
// experimental rollback path). Bumped per successful unstamp.
std::uint64_t aura_unstamp_macro_introduced_total_v_read() noexcept {
    return g_unstamp_macro_introduced_total.load(std::memory_order_relaxed);
}
// Issue #2237: agent-driven rollback counter reader (AC2 / AC3).
// Always-bump counter — separate from per-node unstampped total so
// ops vs nodes are observable independently. Used by
// query:macro-hygiene-stats under the `rollback-macro-introduced-total`
// key. No-op rollback calls (root=NULL_NODE, out-of-bounds, no
// MacroIntroduced descendants) still bump the counter because the
// op was invoked; the per-node count stays at 0.
extern "C" std::uint64_t aura_rollback_macro_introduced_total_v_read() noexcept {
    return g_rollback_macro_introduced_total.load(std::memory_order_relaxed);
}
// Issue #2237: strict-audited rollback counter reader (AC4). Only
// bumps when `g_macro_expand_sandbox_strict` is set AND at least one
// node was unstampped. Used by query:macro-hygiene-stats under
// `rollback-strict-audited-total`. Should normally be 0 unless the
// sandbox is in strict mode (which is opt-in via
// aura_macro_set_expand_sandbox_strict(1)).
extern "C" std::uint64_t aura_rollback_strict_audited_total_v_read() noexcept {
    return g_rollback_strict_audited_total.load(std::memory_order_relaxed);
}
// Issue #2237: bumpers for the new counters (called from
// mutate:rollback-macro-introduced in evaluator_primitives_mutate.cpp).
// `aura_rollback_macro_introduced_total_bump` always bumps (per-op
// counter); `aura_rollback_strict_audited_total_bump` only bumps
// from the strict-mode branch (after SecurityEvent emit succeeded).
extern "C" void aura_rollback_macro_introduced_total_bump() noexcept {
    g_rollback_macro_introduced_total.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void aura_rollback_strict_audited_total_bump() noexcept {
    g_rollback_strict_audited_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #2235: C-linkage reader / setter for the cross-FlatAST
// hygiene-gate strict-mode flag (g_macro_expand_sandbox_strict).
// Must be extern "C" so mutate/query TUs can call them without
// module import of macro_expansion internals.
extern "C" std::uint64_t aura_macro_expand_sandbox_strict_v_read() noexcept {
    return g_macro_expand_sandbox_strict.load(std::memory_order_relaxed);
}
extern "C" void aura_macro_set_expand_sandbox_strict(int strict_mode) noexcept {
    g_macro_expand_sandbox_strict.store(strict_mode != 0 ? 1 : 0, std::memory_order_relaxed);
}
// Issue #2098: per-cloned-subtree schema-cache + dirty/provenance
// stamp counter C-linkage reader (clone_macro_body walk visibility).
std::uint64_t aura_macro_schema_cache_dirty_stamped_total_v_read() noexcept {
    return g_macro_schema_cache_dirty_stamped_total.load(std::memory_order_relaxed);
}
// Issue #2239: nested-qq rest-param hits reader (the per-rest-binding
// hit counter discovered by the qq-aware pre_scan while walking
// (quasiquote ...) template bodies). Pairs with
// g_macro_rest_param_nested_qq_hits_total atomic.
std::uint64_t aura_macro_rest_param_nested_qq_hits_total_v_read() noexcept {
    return g_macro_rest_param_nested_qq_hits_total.load(std::memory_order_relaxed);
}
// Issue #2239: per-rest-list node stamp reader. Bumped by
// stamp_rest_param_hygiene (the focused rest-list helper) for every
// node in the freshly allocated `(list remaining...)` spine that
// received kMacroExpansion dirty bit + set_provenance + schema_cache
// copy. Pairs with g_macro_schema_cache_rest_stamped_total atomic.
std::uint64_t aura_macro_schema_cache_rest_stamped_total_v_read() noexcept {
    return g_macro_schema_cache_rest_stamped_total.load(std::memory_order_relaxed);
}
// Issue #2808: rest-list MacroIntroduced marker stamp metrics.
extern "C" std::uint64_t aura_stamp_rest_param_marker_set_total_v_read(void) noexcept {
    return g_stamp_rest_param_marker_set_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_stamp_rest_param_marker_skipped_total_v_read(void) noexcept {
    return g_stamp_rest_param_marker_skipped_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_stamp_rest_param_marker_totals_for_test(void) noexcept {
    g_stamp_rest_param_marker_set_total.store(0, std::memory_order_relaxed);
    g_stamp_rest_param_marker_skipped_total.store(0, std::memory_order_relaxed);
}
// Issue #2809: qq-unwrap targeted vs full restamp metrics.
extern "C" std::uint64_t aura_macro_expand_targeted_restamp_total_v_read(void) noexcept {
    return g_macro_expand_targeted_restamp_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_macro_expand_full_restamp_total_v_read(void) noexcept {
    return g_macro_expand_full_restamp_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_macro_expand_qq_restamp_totals_for_test(void) noexcept {
    g_macro_expand_targeted_restamp_total.store(0, std::memory_order_relaxed);
    g_macro_expand_full_restamp_total.store(0, std::memory_order_relaxed);
}
// Issue #2810: per-Evaluator clone provenance dual-write metric.
extern "C" std::uint64_t aura_clone_macro_provenance_per_evaluator_total_v_read(void) noexcept {
    return g_clone_macro_provenance_per_evaluator_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_clone_macro_provenance_per_evaluator_total_for_test(void) noexcept {
    g_clone_macro_provenance_per_evaluator_total.store(0, std::memory_order_relaxed);
}
std::uint64_t aura_macro_clone_concurrent_peak_v_read() noexcept {
    return g_macro_clone_concurrent_peak.load(std::memory_order_relaxed);
}
std::uint64_t aura_macro_clone_in_flight_v_read() noexcept {
    return g_macro_clone_in_flight.load(std::memory_order_relaxed);
}
std::uint64_t aura_hygiene_tracer_depth_max_v_read() noexcept {
    return g_hygiene_tracer_depth_max.load(std::memory_order_relaxed);
}
// Issue #2097: per-fiber hygiene query counter (Agent-throttlable).
std::uint64_t aura_fiber_hygiene_query_total_v_read() noexcept {
    return g_fiber_hygiene_query_total.load(std::memory_order_relaxed);
}
std::uint64_t aura_fiber_hygiene_violation_per_fiber_total_v_read() noexcept {
    return g_fiber_hygiene_violation_per_fiber_total.load(std::memory_order_relaxed);
}
// Issue #3575: bounded-map occupancy + eviction total (C ABI for tests
// that stay bridge-light). Size is locked; evicted is lock-free.
extern "C" std::uint64_t aura_fiber_hygiene_stats_evicted_total_v_read(void) noexcept {
    return g_fiber_hygiene_stats_evicted_total.load(std::memory_order_relaxed);
}
extern "C" std::size_t aura_fiber_hygiene_stats_map_size_v_read(void) noexcept {
    return fiber_hygiene_stats_map_size();
}
extern "C" void aura_test_reset_fiber_hygiene_stats_evicted_total_for_test(void) noexcept {
    g_fiber_hygiene_stats_evicted_total.store(0, std::memory_order_relaxed);
}
// Issue #2241: per-fiber violation budget gate (refine #2097).
// Default 0 = unlimited (production stays permissive until Agent /
// supervisor explicitly enables throttling). Setter / getter are
// simple file-scope atomic wrappers. The check helper reads the
// per-fiber map under the existing `g_fiber_hygiene_mu` lock and
// compares against the budget — bumps `g_macro_self_evo_fiber_violation_deny_total`
// on deny. Test-only reset for hermetic test isolation.
extern "C" void aura_macro_self_evo_set_fiber_violation_budget(std::uint64_t budget) noexcept {
    g_macro_self_evo_fiber_violation_budget.store(budget, std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_macro_self_evo_get_fiber_violation_budget(void) noexcept {
    return g_macro_self_evo_fiber_violation_budget.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_macro_self_evo_fiber_violation_deny_total_v_read(void) noexcept {
    return g_macro_self_evo_fiber_violation_deny_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_macro_self_evo_fiber_violation_deny_total_for_test(void) noexcept {
    g_macro_self_evo_fiber_violation_deny_total.store(0, std::memory_order_relaxed);
}
// Issue #2243: per-policy self-evo enforcement v_read (refine #2241).
// Counter bump sites live in clone_macro_body (force_hygienic deny
// fallback) and rename_binding_pre (gensym-map-size exceeded gate).
extern "C" std::uint64_t aura_macro_self_evo_force_hygienic_denied_total_v_read(void) noexcept {
    return g_macro_self_evo_force_hygienic_denied_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_macro_self_evo_gensym_map_size_exceeded_total_v_read(void) noexcept {
    return g_macro_self_evo_gensym_map_size_exceeded_total.load(std::memory_order_relaxed);
}
// Issue #2804: clone-walk gensym ceiling denials + test hook for map-size cap.
extern "C" std::uint64_t aura_clone_walk_gensym_ceiling_exceeded_total_v_read(void) noexcept {
    return g_clone_walk_gensym_ceiling_exceeded_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_set_max_gensym_map_size_for_test(std::uint32_t n) noexcept {
    // Process-wide override (not TLS): TopLevelMacroCapGuard rewrites TLS.
    g_test_max_gensym_map_size_override.store(n, std::memory_order_relaxed);
}
extern "C" void aura_test_reset_clone_walk_gensym_ceiling_exceeded_total_for_test(void) noexcept {
    g_clone_walk_gensym_ceiling_exceeded_total.store(0, std::memory_order_relaxed);
}
// Issue #2811: gensym serial-drift prevented (ceiling deny without hyg_ctr++).
extern "C" std::uint64_t aura_gensym_serial_drift_total_v_read(void) noexcept {
    return g_gensym_serial_drift_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_gensym_serial_drift_total_for_test(void) noexcept {
    g_gensym_serial_drift_total.store(0, std::memory_order_relaxed);
}
// Issue #2805: dotted-rest builtin rename prevented metric.
extern "C" std::uint64_t aura_dotted_rest_builtin_rename_prevented_total_v_read(void) noexcept {
    return g_dotted_rest_builtin_rename_prevented_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_dotted_rest_builtin_rename_prevented_total_for_test(void) noexcept {
    g_dotted_rest_builtin_rename_prevented_total.store(0, std::memory_order_relaxed);
}
// Issue #2806: concurrent top-level clone observability.
extern "C" std::uint64_t aura_clone_macro_body_concurrent_top_level_total_v_read(void) noexcept {
    return g_clone_macro_body_concurrent_top_level_total.load(std::memory_order_relaxed);
}
extern "C" void
aura_test_reset_clone_macro_body_concurrent_top_level_total_for_test(void) noexcept {
    g_clone_macro_body_concurrent_top_level_total.store(0, std::memory_order_relaxed);
}
// Issue #3028: same-FlatAST reject + steal abort + last reason.
extern "C" std::uint64_t aura_macro_clone_same_flat_reject_total_v_read(void) noexcept {
    return g_macro_clone_same_flat_reject_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_macro_clone_steal_abort_total_v_read(void) noexcept {
    return g_macro_clone_steal_abort_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_macro_clone_last_reject_reason_v_read(void) noexcept {
    return g_macro_clone_last_reject_reason.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_macro_clone_same_flat_reject_for_test(void) noexcept {
    g_macro_clone_same_flat_reject_total.store(0, std::memory_order_relaxed);
    g_macro_clone_steal_abort_total.store(0, std::memory_order_relaxed);
    // Issue #3303: nested-steal-check observation counter (test reset
    // alongside the top-level steal-abort counter).
    g_macro_clone_nested_steal_check_total.store(0, std::memory_order_relaxed);
    g_macro_clone_last_reject_reason.store(0, std::memory_order_relaxed);
    g_clone_walk_steal_inject.store(0, std::memory_order_relaxed);
    g_arm_nested_steal_inject.store(0, std::memory_order_relaxed);
}
// Issue #3981: test pin of a name_map into the 16-slot table without a
// live clone (third map occupying hash(Y) while Y clones probe).
extern "C" int aura_test_name_map_slot(const void* m) noexcept {
    return name_map_slot(m);
}
extern "C" int aura_test_claim_name_map_clone(const void* m) noexcept {
    return claim_name_map_clone(m) ? 1 : 0;
}
extern "C" void aura_test_release_name_map_clone(const void* m) noexcept {
    release_name_map_clone(m);
}
// Issue #4101: pin a FlatAST in the same-flat table so a later top-level
// clone (eval_flat inner clone included) refuses with same-flat-clone-reject.
extern "C" int aura_test_claim_same_flat_clone(const void* flat) noexcept {
    return claim_same_flat_clone(static_cast<const aura::ast::FlatAST*>(flat)) ? 1 : 0;
}
extern "C" void aura_test_release_same_flat_clone(const void* flat) noexcept {
    release_same_flat_clone(static_cast<const aura::ast::FlatAST*>(flat));
}
// Issue #4511: deterministic inner-splice refuse seam (test-only).
// The AC needs the workspace flat claimed between the reexpand's OUTER clone
// and the nested depth-0 clone that expands the macro body. A helper thread
// racing that window misses it on a loaded 4-vCPU runner (the outer clone can
// start and finish between two polls), which failed the AC on scheduling
// rather than on a splice. Armed once, the claim lands at inner-walk entry —
// the exact window the thread approximates. Production never arms it.
static std::atomic<const aura::ast::FlatAST*> g_test_inner_claim_flat{nullptr};
static std::atomic<int> g_test_inner_claim_taken{0};
extern "C" void aura_test_arm_inner_claim(const void* flat) noexcept {
    g_test_inner_claim_taken.store(0, std::memory_order_release);
    g_test_inner_claim_flat.store(static_cast<const aura::ast::FlatAST*>(flat),
                                  std::memory_order_release);
}
extern "C" void aura_test_disarm_inner_claim(void) noexcept {
    g_test_inner_claim_flat.store(nullptr, std::memory_order_release);
}
extern "C" int aura_test_inner_claim_taken(void) noexcept {
    return g_test_inner_claim_taken.load(std::memory_order_acquire);
}
extern "C" void aura_test_arm_nested_clone_steal_inject(void) noexcept {
    g_arm_nested_steal_inject.store(1, std::memory_order_relaxed);
}
// Issue #3029: Agent-stable hygiene limit reason (ceiling / depth / pass).
extern "C" std::uint64_t aura_macro_hygiene_last_limit_reason_v_read(void) noexcept {
    // Issue #4150: the Agent query face (last-hygiene-limit-reason key,
    // schema-3029 — name unchanged) samples the same fiber-preferring
    // effective reason as the string API: this fiber's slot first (the
    // #4034/#4078 authority), process atomic as dashboard aggregate /
    // slot-0 fallback (#4149 boundary).
    return hygiene_last_limit_reason_effective();
}
// Issue #3543: typed SE emit counter (query:macro-hygiene-stats additive).
extern "C" std::uint64_t aura_hygiene_violation_se_emit_total_v_read(void) noexcept {
    return g_hygiene_violation_se_emit_total.load(std::memory_order_relaxed);
}
// Issue #3544: production concurrent top-level clone refuse + steal unwind.
extern "C" std::uint64_t aura_clone_macro_body_concurrent_refused_total_v_read(void) noexcept {
    return g_clone_macro_body_concurrent_refused_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_clone_macro_body_concurrent_refused_total_for_test(void) noexcept {
    g_clone_macro_body_concurrent_refused_total.store(0, std::memory_order_relaxed);
}
extern "C" void aura_unwind_fiber_hygiene_on_steal(std::uint32_t fiber_id) noexcept {
    unwind_fiber_hygiene_on_steal(fiber_id);
}
extern "C" void aura_note_macro_hygiene_last_limit_reason(std::uint8_t code) noexcept {
    note_hygiene_last_limit_reason(code);
}
extern "C" const char* aura_macro_hygiene_last_limit_reason_string(void) noexcept {
    return hygiene_last_limit_reason_string();
}
// Issue #4078: production callers must not typecheck or eval after
// macro_expand_all when this fiber's reason is pass/depth/gensym/steal/cap.
// Fiber last_limit_reason is the authority (#4034) — not TLS s_hygiene_depth,
// and not the process-global string (last-writer-wins). Soft/Off is one
// sandbox load and returns 0 so the historical half-expand is still eval'd.
// Quiet map read: get_fiber_hygiene_metrics bumps the query counter.
// Issue #4511: reasons 8/9/10 block on the production face too, matching
// inner_expand_production_limit_deny_all — a reexpand that refused on
// same-flat / name-map-shared / concurrent-top-level leaves the same
// eval-refuse face as the #3979 codes. The slot is only cleared after
// this consult (retire_own_fiber_pre_walk_deny at the next top-level
// walk entry); this predicate never clears it.
extern "C" int aura_hygiene_expand_deny_blocks_eval(void) noexcept {
    if (!aura::core::sandbox::is_sandbox_active())
        return 0;
    const auto fid = static_cast<std::uint32_t>(aura_fiber_current_id());
    std::uint8_t fr = 0;
    {
        std::scoped_lock lock(g_fiber_hygiene_mu);
        if (auto it = g_fiber_hygiene_map.find(fid); it != g_fiber_hygiene_map.end())
            fr = it->second.last_limit_reason;
    }
    return fr == kHygieneLimitReasonDepthLimit || fr == kHygieneLimitReasonPassLimit ||
                   fr == kHygieneLimitReasonStealAbort || fr == kHygieneLimitReasonCapabilityDeny ||
                   fr == kHygieneLimitReasonGensymCeiling ||
                   fr == kHygieneLimitReasonSameFlatReject ||
                   fr == kHygieneLimitReasonNameMapShared ||
                   fr == kHygieneLimitReasonConcurrentTopLevel
               ? 1
               : 0;
}
// Issue #4150: static impl — a same-TU call to a static function binds
// directly and cannot be interposed. The extern "C" wrappers below are
// weak-stubbed in libaura_jit_light_test_objects.so: light-link test
// executables bind the no-op stub over the strong definition, and a
// wrapper that tail-calls the legacy symbol by name would be interposed
// to that same stub (observed: reset silently did nothing).
static void reset_macro_hygiene_last_limit_reason_impl() noexcept {
    g_macro_hygiene_last_limit_reason.store(0, std::memory_order_relaxed);
    // Issue #3787: also clear per-fiber sticky 8/9/10 so host tests that
    // share fiber_id 0 do not keep deny_all armed after reset.
    std::scoped_lock lock(g_fiber_hygiene_mu);
    for (auto& [_, slot] : g_fiber_hygiene_map)
        slot.last_limit_reason = 0;
}
extern "C" void aura_test_reset_macro_hygiene_last_limit_reason_for_test(void) noexcept {
    reset_macro_hygiene_last_limit_reason_impl();
}
// Issue #4150: strong-bindable full-reset alias for light-link test
// executables — fresh symbol the stub does not shadow, same impl body.
extern "C" void aura_test_reset_macro_hygiene_last_limit_reason_full(void) noexcept {
    reset_macro_hygiene_last_limit_reason_impl();
}
// Issue #2807: unquote-splicing boundary recognition metric.
extern "C" std::uint64_t aura_unquote_splicing_hygiene_mismatch_total_v_read(void) noexcept {
    return g_unquote_splicing_hygiene_mismatch_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_unquote_splicing_hygiene_mismatch_total_for_test(void) noexcept {
    g_unquote_splicing_hygiene_mismatch_total.store(0, std::memory_order_relaxed);
}
// Issue #2241: check whether a fiber is allowed to expand given its
// current accumulated violation count and the configured per-fiber
// budget. Returns 1 if deny (budget > 0 AND violations > budget),
// 0 if permit. Zero-cost fast path: budget == 0 or fiber_id == 0 →
// permit without lock acquire. Slow path: shared lock the map,
// compare, optionally bump the deny counter (lock-free atomic).
extern "C" int aura_macro_self_evo_check_fiber_hygiene_budget(std::uint32_t fiber_id) noexcept {
    const std::uint64_t budget =
        g_macro_self_evo_fiber_violation_budget.load(std::memory_order_relaxed);
    // Zero-cost early out: budget 0 = unlimited (relaxed-by-default).
    // fiber_id 0 = no recorded fiber (defensive; bumpers skip fid=0).
    if (budget == 0 || fiber_id == 0)
        return 0;
    std::scoped_lock lock(g_fiber_hygiene_mu);
    auto it = g_fiber_hygiene_map.find(fiber_id);
    if (it == g_fiber_hygiene_map.end())
        return 0; // no recorded expand events → permit
    if (it->second.violations > budget) {
        g_macro_self_evo_fiber_violation_deny_total.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    return 0;
}
// Issue #2241: filtered map scan for `query:macro-fiber-hygiene` Agent
// filter surface. Returns the count of fibers in the per-fiber map
// whose accumulated `violations` >= `min_violations` AND `depth` >=
// `min_depth` (zero threshold = no filter on that dimension). Used
// by the primitive to populate the `filtered-entries` key so Agents
// can ask "how many fibers in my workspace are noisy?" without
// iterating the map themselves. C-linkage wrapper required because
// `g_fiber_hygiene_mu` lives in an anonymous namespace and is not
// visible across TUs (the primitive in evaluator_primitives_obs_eval.cpp
// can read atomics via inline `extern` symbols but cannot lock this
// mutex directly). Single lock acquire covers the full scan; the
// resulting count is a snapshot under that lock (subsequent mutations
// may already be in flight — best-effort observability, same contract
// as the existing query counters).
extern "C" std::uint64_t
aura_macro_self_evo_count_fibers_meeting_filter(std::uint64_t min_violations,
                                                int min_depth) noexcept {
    std::scoped_lock lock(g_fiber_hygiene_mu);
    std::uint64_t count = 0;
    for (const auto& [fid, stats] : g_fiber_hygiene_map) {
        (void)fid;
        if (stats.violations >= min_violations && stats.depth >= min_depth)
            ++count;
    }
    return count;
}
std::uint64_t aura_macro_clone_concurrent_fiber_total_v_read() noexcept {
    return g_macro_clone_concurrent_fiber_total.load(std::memory_order_relaxed);
}
// Issue #2021: mirror live macro-hygiene atomics into CompilerMetrics
// so query / Guard / Agent dashboards see peak depth + concurrent peak.
// `metrics_ptr` is CompilerMetrics* (void* avoids module import here).
void aura_macro_hygiene_snapshot_metrics(void* metrics_ptr) noexcept {
    if (!metrics_ptr)
        return;
    auto* m = static_cast<CompilerMetrics*>(metrics_ptr);
    m->hygiene_tracer_depth_max.store(g_hygiene_tracer_depth_max.load(std::memory_order_relaxed),
                                      std::memory_order_relaxed);
    m->hygiene_tracer_expansions.store(g_hygiene_tracer_expansions.load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
    m->macro_origin_provenance_errors.store(
        g_macro_origin_provenance_errors.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    // #1245 flag was a constant 1; now mirror the live fiber-stamp total.
    m->macro_clone_concurrent_hygiene.store(
        g_macro_clone_concurrent_fiber_total.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    m->macro_clone_concurrent_peak.store(
        g_macro_clone_concurrent_peak.load(std::memory_order_relaxed), std::memory_order_relaxed);
    m->macro_clone_in_flight.store(g_macro_clone_in_flight.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
    m->macro_rest_param_hygiene_total.store(
        g_macro_rest_param_hygiene_total.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    m->macro_restamp_after_flat_total.store(
        g_macro_restamp_after_flat_total.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    // Issue #2235: mirror cross-FlatAST hygiene violation counter so
    // (query:macro-provenance-stats) and (engine:metrics) views see
    // the production always-validate rate. The file-level atomic
    // remains the canonical source; this is just the snapshot copy.
    m->macro_hygiene_violation_in_macro_expand_total.store(
        g_hygiene_violation_in_macro_expand_total.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    // Issue #2096: mirror per-cloned-subtree restamp too (used by
    // (query:macro-mutate-restamp-stats) and (engine:metrics) views).
    m->macro_expand_mutate_restamp_total.store(
        g_macro_expand_mutate_restamp_total.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    // Issue #2098: mirror per-cloned-subtree schema-cache + dirty/provenance
    // stamp counter too (used by (query:macro-schema-cache-dirty-stamp-stats)
    // and (engine:metrics) views for rest-param + nested qq visibility).
    m->macro_schema_cache_dirty_stamped_total.store(
        g_macro_schema_cache_dirty_stamped_total.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    // Issue #2097: mirror per-fiber hygiene query counters into CompilerMetrics
    // for (engine:metrics) views + (query:macro-fiber-hygiene) primitive.
    m->fiber_hygiene_query_total.store(g_fiber_hygiene_query_total.load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
    m->fiber_hygiene_violation_per_fiber_total.store(
        g_fiber_hygiene_violation_per_fiber_total.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
}
} // extern "C"
// Forward decl — definition later in this TU (after restamp helpers).
static void ensure_cross_flat_expand_consistency(aura::ast::FlatAST& target,
                                                 aura::ast::StringPool& target_pool,
                                                 aura::ast::FlatAST& source,
                                                 aura::ast::StringPool& source_pool,
                                                 aura::ast::NodeId new_root = aura::ast::NULL_NODE,
                                                 std::size_t owned_floor = 0);
// Issue #2235: C-linkage test helper that invokes
// `ensure_cross_flat_expand_consistency` directly. The function is
// `static` (file-local in this TU) so it's not exposed via module
// import. Returns the post-call violation count (== 0 in healthy
// cross-flat clone; the first-pass restamp auto-clears the bit on
// every MacroIntroduced node), or UINT64_MAX on a bad arg. Used by
// tests/compiler/test_macro_cross_flat_hygiene.cpp AC1-AC4.
extern "C" std::uint64_t
aura_test_cross_flat_expand_consistency(void* target_flat, void* target_pool, void* source_flat,
                                        void* source_pool, std::uint32_t new_root) noexcept {
    auto* target_f = static_cast<aura::ast::FlatAST*>(target_flat);
    auto* target_p = static_cast<aura::ast::StringPool*>(target_pool);
    auto* source_f = static_cast<aura::ast::FlatAST*>(source_flat);
    auto* source_p = static_cast<aura::ast::StringPool*>(source_pool);
    if (!target_f || !target_p || !source_f || !source_p)
        return std::numeric_limits<std::uint64_t>::max();
    ensure_cross_flat_expand_consistency(*target_f, *target_p, *source_f, *source_p,
                                         static_cast<aura::ast::NodeId>(new_root));
    return static_cast<std::uint64_t>(target_f->validate_macro_hygiene_invariants());
}
// Issue #2235: C-linkage test helper that bumps the cross-FlatAST
// hygiene violation counter (so the wire-up + query-surface +
// CompilerMetrics mirror can be tested without forcing an actual
// production-side drift scenario — the file-level atomic IS the
// canonical source, the bump here just exercises the snapshot + query
// path that reads it). Bumps g_hygiene_violation_in_macro_expand_total
// by `n`. Returns the post-bump value.
extern "C" std::uint64_t
aura_test_bump_hygiene_violation_in_macro_expand(std::uint64_t n) noexcept {
    return g_hygiene_violation_in_macro_expand_total.fetch_add(n, std::memory_order_relaxed) + n;
}
extern "C" void aura_test_set_macro_expand_sandbox_strict(int v) noexcept {
    aura_macro_set_expand_sandbox_strict(v);
}
extern "C" std::uint64_t aura_test_macro_expand_sandbox_strict_v_read() noexcept {
    return aura_macro_expand_sandbox_strict_v_read();
}
// Issue #2019: restamp MacroIntroduced gens after a successful expand
// pass so FlatAST consumers (mutate / query / JIT) never see stale gen.
// Issue #2096: when `new_root` is provided, also run the NodeId-rooted
// restamp_macro_introduced_subtree on the cloned/expanded subtree so
// the immediately-introduced MacroIntroduced closure gets a per-subtree
// generation+parent+dirty repair without the AST-wide scan cost.
// `new_root` defaults NULL_NODE for backward compat with callers that
// don't track the just-cloned root.
static void restamp_after_expand(aura::ast::FlatAST& flat,
                                 aura::ast::NodeId new_root = aura::ast::NULL_NODE) {
    const auto n = flat.restamp_macro_introduced_generations();
    if (n > 0)
        g_macro_restamp_after_flat_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2096: per-cloned-subtree restamp (subtree-local coherence).
    if (new_root != aura::ast::NULL_NODE) {
        const auto m = flat.restamp_macro_introduced_subtree(new_root);
        if (m > 0)
            g_macro_expand_mutate_restamp_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #3523 / #2809: residual live slots lag generation_ after the
    // expand bump. is_valid is observe-only (#3388); make_ref_layout
    // lazy-aligns when this flag is on (same as qq-unwrap).
    flat.enable_restamp_lazy_align();
}
// Issue #2809: targeted restamp after expand_inner_macros qq-cons unwrap.
//
// Contract — which slots need restamp after
//   flat->set_child(parent_id, child_idx, unwrapped)
// (StructuralMutationGuard bumps generation_):
//   1. parent_id — child edge rewritten; single-slot restamp only
//      (walking parent subtree would re-introduce O(N) cost).
//   2. unwrapped Call + descendants — newly allocated / wired spine;
//      restamp_subtree_generation + MacroIntroduced dirty/parent repair.
// Non-affected live nodes keep prior node_gen_; lazy-align is enabled so
// is_valid/make_ref auto-repairs them on access (#2122) without an eager
// O(N) full restamp per unwrap. Full restamp remains available as a
// migration fallback (bumps g_macro_expand_full_restamp_total) when a
// caller forces it — production default is targeted only.
//
// Complexity: O(|unwrapped|) per unwrap vs O(N) full restamp → O(N×M)
// under multi-pass expand with M unwraps.
static void restamp_after_qq_unwrap(aura::ast::FlatAST& flat, aura::ast::NodeId parent_id,
                                    std::uint32_t /*child_idx*/, aura::ast::NodeId unwrapped) {
    using namespace aura::ast;
    if (parent_id != NULL_NODE)
        flat.restamp_node_generation(parent_id);
    if (unwrapped != NULL_NODE) {
        flat.restamp_subtree_generation(unwrapped);
        // MacroIntroduced dirty/parent repair on the unwrapped Call
        // (unwrap_cons_chain_to_call marks the macro head MacroIntroduced).
        (void)flat.restamp_macro_introduced_subtree(unwrapped);
    }
    // Residual live slots: lazy gen-align on is_valid / make_ref.
    flat.enable_restamp_lazy_align();
    g_macro_expand_targeted_restamp_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #2171: when a clone_macro_body invocation crosses FlatAST +
// StringPool boundaries (target.flat != source.flat OR target.pool !=
// source.pool), force a restamp on the target + bump the
// g_macro_restamp_after_flat_total counter so subsequent mutate /
// query / JIT consumers see consistent marker / provenance /
// kMacroExpansion bits even when the source pool's generation counter
// differs from the target's. Single-flat clones are a no-op (no perf
// regression on the hot in-flat path used by `macro_expand_all` and
// the closure-materialization path).
//
// Issue #2235: production-grade cross-FlatAST clone_macro_body
// hygiene gate (replaces the `#ifndef NDEBUG` + abort path added by
// #2171). In production builds (was silent corruption risk for Agents
// that materialize macros into a different workspace FlatAST), always
// runs validate_macro_hygiene_invariants() post-restamp. On > 0
// violations:
//   - bump g_hygiene_violation_in_macro_expand_total by `violations`
//     (so Agents / observability dashboards / query:macro-provenance-stats
//     see the production always-validate rate).
//   - log a stderr warning (CI / runtime visible, no abort — the
//     restamp + counter is the recovery contract).
//   - if `g_macro_expand_sandbox_strict` is set (sandbox-strict mode):
//     force a second-pass restamp on the target (full AST restamp +
//     subtree restamp) so any residual MacroIntroduced drift is
//     guaranteed re-stamped. Relaxed mode leaves the first-pass
//     restamp + counter bump as the only signal — production does
//     NOT abort (no crash; the restamp + counter + sandbox-strict
//     forced-restamp is the complete recovery contract).
// The two restamp passes (first-call + strict-mode second-call) both
// bump g_macro_restamp_after_flat_total, giving Agents a clean
// per-cross-flat-clone signal via query:macro-provenance-stats
// `cross-flat-restamp-after-total`.
//
// Single-flat clones remain an early-return (AC4 zero-perf-regression
// contract preserved — the hot in-flat path used by macro_expand_all
// is unaffected).
static void
ensure_cross_flat_expand_consistency(aura::ast::FlatAST& target, aura::ast::StringPool& target_pool,
                                     aura::ast::FlatAST& source, aura::ast::StringPool& source_pool,
                                     aura::ast::NodeId new_root, std::size_t owned_floor) {
    const bool cross_flat = (&target != &source) || (&target_pool != &source_pool);
    if (!cross_flat)
        return;                             // AC4: single-flat path stays zero-overhead.
    restamp_after_expand(target, new_root); // #2171 first-pass restamp.
    // Issue #3278: cross-FlatAST schema_cache / StringPool homology under
    // concurrent steal × densify. clone_macro_body_at_depth copies the
    // source node's schema_cache (a type-id index into the SOURCE type
    // registry) into the target by raw integer. Under concurrent fiber
    // steal mid-clone + densify/compact of either side, that integer can
    // become non-homologous with the TARGET type environment / StringPool
    // interning of gensym names — a stale id can short-circuit the type
    // checker's schema_cache hit path (type_checker_impl.cpp
    // cached_schema == tid.index) into a wrong-type cache hit. Cross-flat
    // clones under production / force-hygienic re-stamp against the
    // target — clear copied schema ids (0 = re-infer in the target env,
    // always safe). The homology check is fail-closed: any OOB id
    // (≥ kSchemaIdMax, #2859 bound) surviving on the cloned subtree is
    // drift → bump the existing g_hygiene_violation_in_macro_expand_total
    // (Agent-visible via query:macro-provenance-stats
    // cross-flat-violation-total) + audit; strict mode force-clears.
    // Soft/Off: gate short-circuits before any walk (zero-cost).
    //
    // Issue #3340 residual: provenance is a per-FlatAST MarkerProvenanceTable
    // index (raw uint32). clone_macro_body stamps origin via source.provenance
    // else weak-link body_id. Cross-flat leftover is orphan/wrong in the
    // TARGET table (densify/steal can recycle slots). Same production /
    // force-hygienic gate, same walk: if provenance != 0 then
    // set_provenance(cur, 0). Prefer zero (force re-stamp / no provenance)
    // over inventing a table transplant. Soft/Off: no walk, copy preserved.
    //
    // Issue #3980: the walk is keyed on cross_flat (flat OR pool), not
    // pool inequality alone. Two FlatASTs sharing one StringPool
    // (workspace COW / module import / eval_flat + definition flat on
    // canonical_pool) still copy source schema_cache / provenance
    // integers that are not target-table keys. Marker + kMacroExpansion
    // stay; only the non-homologous integers clear. Single-flat stays
    // the early-return above. No new metric, no new query key.
    // Issue #4249: align homology walk with other clone production
    // surfaces (ExpandCheckpointGuard / name_map claim / top-level
    // serialize) that key on is_sandbox_active(). Restricted/Strict
    // via set_effect_sandbox_mode alone (no production_defaults bundle)
    // still clears copied schema_cache / provenance integers; Soft/Off
    // keeps one sandbox load and skips the walk.
    const bool schema_homology_prod =
        aura::core::sandbox::is_sandbox_active() ||
        aura::compiler::typed_audit::production_defaults_active() ||
        g_macro_expand_sandbox_strict.load(std::memory_order_relaxed) != 0;
    if (cross_flat && schema_homology_prod && new_root != aura::ast::NULL_NODE) {
        constexpr std::uint32_t kSchemaIdMax = 1u << 24; // #2859 bound
        std::size_t drift = 0;
        std::size_t prov_zeroed = 0;
        // Issue #4309: owned iff this frame allocated it.
        // id >= owned_floor && id < target.size(). Subst hits and
        // dotted-rest remaining args fail; fresh spine passes.
        auto owned = [&](aura::ast::NodeId id) noexcept {
            return static_cast<std::size_t>(id) >= owned_floor && id < target.size();
        };
        std::vector<aura::ast::NodeId> stack;
        if (owned(new_root))
            stack.push_back(new_root);
        while (!stack.empty()) {
            auto cur = stack.back();
            stack.pop_back();
            if (!owned(cur))
                continue;
            const auto sid = target.schema_cache(cur);
            if (sid != 0) {
                if (sid >= kSchemaIdMax)
                    ++drift;                     // non-homologous / OOB → fail-closed signal
                target.set_schema_cache(cur, 0); // re-stamp against target env
            }
            // Issue #3340 / #4293: zero leftover provenance table indices.
            // 0 = none. Non-homologous ints are not live authority.
            if (target.provenance(cur) != 0) {
                target.set_provenance(cur, 0);
                ++prov_zeroed;
            }
            const auto cv = target.get(cur);
            for (auto child : cv.children) {
                if (owned(child))
                    stack.push_back(child);
            }
        }
        if (drift > 0) {
            g_hygiene_violation_in_macro_expand_total.fetch_add(drift, std::memory_order_relaxed);
            std::fprintf(stderr,
                         "[#3278 cross-flat schema homology] drift=%zu "
                         "target.size()=%zu new_root=%u (OOB schema id re-stamped fail-closed)\n",
                         drift, target.size(), static_cast<unsigned>(new_root));
        }
        if (prov_zeroed > 0)
            note_cross_flat_provenance_zeroed();
    }
    // Issue #2235: production always-on validate (was #ifndef NDEBUG).
    // Normal-case: restamp auto-clears kMacroExpansion bit on every
    // MacroIntroduced node, so post-restamp violations == 0. Bumps
    // the violation counter only when drift IS present (corruption /
    // partial-restamp case — a real bug signal).
    const auto violations = target.validate_macro_hygiene_invariants();
    if (violations == 0)
        return;
    g_hygiene_violation_in_macro_expand_total.fetch_add(violations, std::memory_order_relaxed);
    std::fprintf(stderr,
                 "[#2235 cross-flat hygiene] post-restamp violations=%zu "
                 "target.size()=%zu new_root=%u sandbox_strict=%u\n",
                 violations, target.size(), static_cast<unsigned>(new_root),
                 static_cast<unsigned>(g_macro_expand_sandbox_strict.load()));
    // AC2: strict mode fails closed via forced second-pass restamp +
    // audit-worthy stderr warning. Relaxed mode is counter-only
    // (no abort, no second-pass).
    if (g_macro_expand_sandbox_strict.load() != 0) {
        const auto n = target.restamp_macro_introduced_generations();
        if (n > 0)
            g_macro_restamp_after_flat_total.fetch_add(1, std::memory_order_relaxed);
        if (new_root != aura::ast::NULL_NODE) {
            const auto m = target.restamp_macro_introduced_subtree(new_root);
            if (m > 0)
                g_macro_expand_mutate_restamp_total.fetch_add(1, std::memory_order_relaxed);
        }
        std::fprintf(stderr,
                     "[#2235 strict-mode forced restamp] target.size()=%zu "
                     "new_root=%u (Audit: cross-flat hygiene violation forced restamp)\n",
                     target.size(), static_cast<unsigned>(new_root));
    }
}
// Issue #3606: sentinel depth for the caller-scope verbatim zone —
// the subtree descended through an unquote / unquote-splicing boundary
// at qq_depth ≤ 1. Negative so it never collides with a real
// quasiquote nesting depth (≥ 0).
constexpr int kUnquoteCallerScopeDepth = -1;
// Issue #2806: internal recursive entry with explicit depth (not TLS).
// Public clone_macro_body(...) is a depth=0 wrapper.
// Issue #5243: one rollback guard for the clone walk and the pass loop
// (#3157 / #3062 / #3608 / #4078). The pass loop arms caller edges; the
// clone walk leaves them inert, so the try_restore order is unchanged.
struct PassLoopCallerRollback {
    aura::ast::FlatAST* flat = nullptr;
    std::size_t size0 = 0;
    bool armed = false;
    decltype(std::declval<aura::ast::FlatAST&>().snapshot_children()) children;
    aura::ast::FlatAST::MarkerProvenanceSnapshot markers;
    std::vector<std::uint8_t> macro_dirty_prefix;
    void arm(aura::ast::FlatAST& tree) {
        if (armed)
            return;
        children = tree.snapshot_children();
        markers = tree.snapshot_marker_provenance();
        flat = &tree;
        size0 = tree.size();
        tree.snapshot_macro_dirty_prefix(size0, macro_dirty_prefix);
        armed = true;
    }
    // Truncate before restore so free_orphan does not push ids the
    // column resize drops.
    void rollback() noexcept {
        if (!armed || flat == nullptr)
            return;
        auto* tree = flat;
        const auto keep = size0;
        auto snap = std::move(children);
        auto marks = std::move(markers);
        auto dirty = std::move(macro_dirty_prefix);
        armed = false;
        flat = nullptr;
        try {
            if (tree->size() > keep)
                tree->truncate_to(keep);
            tree->restore_children(std::move(snap));
            tree->restore_marker_provenance(std::move(marks));
            // Issue #4309: prefix only. Success path does not roll back.
            tree->restore_macro_dirty_prefix(dirty);
        } catch (...) {
            // [SILENCE-PRIM-#615] child restore failed; still drop the refused tail.
            if (tree->size() > keep)
                tree->truncate_to(keep);
        }
    }
};
struct ExpandCheckpointGuard {
    bool owned = false;
    bool consumed = false;
    aura::ast::FlatAST* local_target = nullptr;
    std::size_t local_size0 = 0;
    PassLoopCallerRollback caller;
    ExpandCheckpointGuard() = default;
    ExpandCheckpointGuard(const ExpandCheckpointGuard&) = delete;
    ExpandCheckpointGuard& operator=(const ExpandCheckpointGuard&) = delete;
    ExpandCheckpointGuard(ExpandCheckpointGuard&&) = delete;
    ExpandCheckpointGuard& operator=(ExpandCheckpointGuard&&) = delete;
    void ensure_installed() noexcept {
        if (owned || consumed)
            return;
        owned = install_macro_expand_checkpoint() != 0;
    }
    void install_local_snapshot(aura::ast::FlatAST& tree) noexcept {
        if (local_target != nullptr)
            return;
        local_target = &tree;
        local_size0 = tree.size();
    }
    void arm_caller_edges(aura::ast::FlatAST& tree) { caller.arm(tree); }
    void try_restore() noexcept {
        consumed = true;
        if (owned)
            (void)aura_evaluator_try_restore_macro_expand_checkpoint();
        else if (local_target != nullptr)
            local_target->truncate_to(local_size0);
        caller.rollback();
    }
    ~ExpandCheckpointGuard() {
        if (owned && !consumed)
            aura_evaluator_commit_macro_expand_checkpoint();
    }
};
static aura::ast::NodeId clone_macro_body_at_depth(
    aura::ast::FlatAST& target, aura::ast::StringPool& target_pool, aura::ast::FlatAST& source,
    aura::ast::StringPool& source_pool, aura::ast::NodeId body_id,
    const std::unordered_map<std::string, aura::ast::NodeId, aura::core::TransparentStringHash,
                             std::equal_to<>>* subst,
    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                       std::equal_to<>>* name_map,
    aura::ast::SyntaxMarker cloned_marker, int hygiene_depth, int session_depth_limit,
    bool in_quote, int qq_depth, CloneSessionPolicy session);
// Issue #5243: named walk context for the clone recursion. The invariant
// target/source refs, substitution maps, marker, and frame floor ride the
// context; per-frame hygiene state stays explicit in each method signature.
struct CloneWalkCtx {
    aura::ast::FlatAST& target;
    aura::ast::StringPool& target_pool;
    aura::ast::FlatAST& source;
    aura::ast::StringPool& source_pool;
    const std::unordered_map<std::string, aura::ast::NodeId, aura::core::TransparentStringHash,
                             std::equal_to<>>* subst;
    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                       std::equal_to<>>* name_map;
    aura::ast::SyntaxMarker cloned_marker;
    std::size_t owned_floor;
    // Re-intern SymIds: resolve in source_pool, intern in target_pool.
    aura::ast::SymId transplant(aura::ast::SymId sid) const {
        using namespace aura::ast;
        return (sid == INVALID_SYM) ? sid
                                    : target_pool.intern(std::string(source_pool.resolve(sid)));
    }
    // Resolve a name through name_map (hygiene: renamed binding).
    std::string resolve_name(aura::ast::SymId sid) const {
        using namespace aura::ast;
        if (sid == INVALID_SYM)
            return "";
        auto name = std::string(source_pool.resolve(sid));
        if (name_map) {
            auto it = name_map->find(name);
            if (it != name_map->end())
                return it->second;
        }
        return name;
    }
    // Rename a binding position for hygiene: gensym if macro-introduced.
    aura::ast::SymId rename_binding_pre(aura::ast::SymId sid, const CloneSessionPolicy& session,
                                        ExpandCheckpointGuard& expand_ckpt,
                                        std::uint64_t& hyg_ctr) {
        using namespace aura::ast;
        if (sid == INVALID_SYM || !name_map)
            return transplant(sid);
        auto name = std::string(source_pool.resolve(sid));
        // Ordinary template bindings: keep free macro-param names substitutable
        // (subst wins). Builtins keep their name.
        if ((subst && subst->count(name)) || detail::hygiene_builtins_contains(name))
            return transplant(sid);
        auto it = name_map->find(name);
        if (it != name_map->end())
            return target_pool.intern(it->second);
        // Issue #2811: ceiling before a gensym serial (#2243 / #2804).
        const auto gensym_cap = effective_max_gensym_map_size(session);
        if (gensym_cap > 0 && name_map && name_map->size() >= gensym_cap) {
            note_hygiene_last_limit_reason(kHygieneLimitReasonGensymCeiling);
            g_macro_self_evo_gensym_map_size_exceeded_total.fetch_add(1, std::memory_order_relaxed);
            g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
            g_hygiene_violation_in_macro_expand_total.fetch_add(1, std::memory_order_relaxed);
            // Serial-safe deny: hyg_ctr untouched → no drift vs name_map.size().
            g_gensym_serial_drift_total.fetch_add(1, std::memory_order_relaxed);
            bump_fiber_hygiene_on_violation(aura_fiber_current_id());
            // Issue #3183: roll back partial target nodes.
            expand_ckpt.try_restore();
            return aura::ast::NULL_NODE;
        }
        // Only consume a serial after the ceiling check passes.
        // Issue #4419: process serial, then the per-call hyg_ctr suffix.
        auto fresh = std::string("__") + name + "_" + std::to_string(bind_gensym_serial()) + "_" +
                     std::to_string(hyg_ctr++);
        (*name_map)[name] = fresh;
        return target_pool.intern(fresh);
    }
    aura::ast::SymId rename_rest_binding_pre(aura::ast::SymId sid,
                                             const CloneSessionPolicy& session,
                                             ExpandCheckpointGuard& expand_ckpt) {
        using namespace aura::ast;
        // No name_map → caller opted into untracked clone (not a violation).
        if (sid == INVALID_SYM || !name_map)
            return transplant(sid);
        // Issue #2023: MacroSelfEvo policy may disable rest hygiene (opt-out).
        if (!session.allow_rest_hygiene)
            return transplant(sid);
        auto name = std::string(source_pool.resolve(sid));
        if (detail::hygiene_builtins_contains(name))
            return transplant(sid);
        // Issue #3183: rest path shares the same gensym_cap ceiling as
        // rename_binding_pre / rename_binding (#2804 / #2811). Without
        // this check, rest gensyms (g_macro_rest_gensym_serial + name_map
        // insert) can inflate name_map past the MacroSelfEvo ceiling that
        // rename_binding_pre enforces — drift + spurious deny when later
        // bindings hit the cap. Deny BEFORE advancing the serial, with
        // same rollback surface as ceiling mid-walk deny in rename_binding_pre.
        const auto gensym_cap_rest = effective_max_gensym_map_size(session);
        if (gensym_cap_rest > 0 && name_map->size() >= gensym_cap_rest) {
            note_hygiene_last_limit_reason(kHygieneLimitReasonGensymCeiling);
            g_macro_self_evo_gensym_map_size_exceeded_total.fetch_add(1, std::memory_order_relaxed);
            g_clone_walk_gensym_ceiling_exceeded_total.fetch_add(1, std::memory_order_relaxed);
            g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
            g_hygiene_violation_in_macro_expand_total.fetch_add(1, std::memory_order_relaxed);
            g_gensym_serial_drift_total.fetch_add(1, std::memory_order_relaxed);
            bump_fiber_hygiene_on_violation(aura_fiber_current_id());
            expand_ckpt.try_restore();
            return aura::ast::NULL_NODE;
        }
        auto it = name_map->find(name);
        if (it != name_map->end()) {
            // Already mapped — ensure rest-shaped gensym; repair if not.
            if (it->second.rfind("__rest_", 0) != 0) {
                const auto serial =
                    g_macro_rest_gensym_serial.fetch_add(1, std::memory_order_relaxed);
                auto fresh = std::string("__rest_") + name + "_" + std::to_string(serial);
                it->second = fresh;
                g_macro_rest_param_hygiene_total.fetch_add(1, std::memory_order_relaxed);
                g_macro_rest_param_hygiene_incomplete_total.fetch_add(1, std::memory_order_relaxed);
                // Issue #3215: rest spine should have been stamped — Agent reason.
                note_hygiene_last_limit_reason(kHygieneLimitReasonRestUnmarked);
                return target_pool.intern(fresh);
            }
            return target_pool.intern(it->second);
        }
        // Process-wide serial — concurrent fiber expand cannot collide.
        const auto serial = g_macro_rest_gensym_serial.fetch_add(1, std::memory_order_relaxed);
        auto fresh = std::string("__rest_") + name + "_" + std::to_string(serial);
        (*name_map)[name] = fresh;
        g_macro_rest_param_hygiene_total.fetch_add(1, std::memory_order_relaxed);
        return target_pool.intern(fresh);
    }
    void pre_scan(aura::ast::NodeId nid, int qq_depth, const CloneSessionPolicy& session,
                  ExpandCheckpointGuard& expand_ckpt, std::uint64_t& hyg_ctr) {
        using namespace aura::ast;
        if (nid == NULL_NODE || nid >= source.size())
            return;
        // Issue #3754: already in the unquote caller-scope zone —
        // do not gensym bindings (clone walk transplants refs).
        if (qq_depth == kUnquoteCallerScopeDepth)
            return;
        auto nv = source.get(nid);
        // Quasiquote / unquote / unquote-splicing boundary detection.
        // Encoded as Call nodes with Variable heads (no dedicated
        // NodeTag). Quasiquote → recurse into first arg with deeper
        // qq_depth; unquote / unquote-splicing → stop recursion
        // (caller scope, no gensym). Issue #2807: `,@x` must match
        // unquote, not fall through to generic child walk.
        if (nv.tag == NodeTag::Call && !nv.children.empty()) {
            auto callee_n = source.get(nv.child(0));
            if (callee_n.tag == NodeTag::Variable) {
                auto cname = std::string(source_pool.resolve(callee_n.sym_id));
                if (cname == "quasiquote" && nv.children.size() >= 2) {
                    // Entering qq body: bump depth + recurse ONLY
                    // into the qq template (first arg).
                    pre_scan(nv.child(1), qq_depth + 1, session, expand_ckpt, hyg_ctr);
                    return;
                }
                if (cname == "unquote") {
                    // Issue #2807/#3606: unquote at depth ≤ 1 is
                    // caller scope — stop, no gensym (bindings inside
                    // unquote live in the caller's scope). At depth
                    // > 1 the unquote body is still OUTER-TEMPLATE
                    // scope: recurse with depth - 1 so nested-qq
                    // bindings gensym and refs resolve via name_map
                    // (#2239 residual — qq_depth never decremented).
                    if (qq_depth > 1 && nv.children.size() >= 2)
                        pre_scan(nv.child(1), qq_depth - 1, session, expand_ckpt, hyg_ctr);
                    return;
                }
                // Issue #2807: unquote-splicing (`,@x`) is caller
                // scope at depth ≤ 1 — same stop as unquote (the
                // mismatch counter keeps firing there). Issue #3606:
                // at depth > 1 the splice body is still
                // outer-template — recurse with depth - 1, no counter
                // (not a mismatch).
                if (cname == "unquote-splicing") {
                    if (qq_depth <= 1) {
                        g_unquote_splicing_hygiene_mismatch_total.fetch_add(
                            1, std::memory_order_relaxed);
                    } else if (nv.children.size() >= 2) {
                        pre_scan(nv.child(1), qq_depth - 1, session, expand_ckpt, hyg_ctr);
                    }
                    return;
                }
                // Issue #3754: Call-head "quote" is a data boundary,
                // same stop as NodeTag::Quote (#3154). Parser quote
                // is NodeTag::Quote; generated `(quote …)` is a Call
                // and used to leak quoted bindings into name_map.
                if (cname == "quote")
                    return;
            }
        }
        // Issue #3154: NodeTag::Quote is a data boundary, not code.
        // pre_scan must NOT descend into Quote children — bindings
        // under (quote (let ((x 1)) x)) are data, not template
        // scope, and must NOT be gensym'd. Same caller-scope stop
        // as unquote / unquote-splicing. Without this early-return,
        // quoted forms containing Let / Lambda / Define / MacroDef
        // get their bindings rename_binding_pre'd, producing
        // unexpected __x_N inside the quoted data structure
        // (depth inconsistency vs the qq Call-head paths handled
        // above). Quote is a first-class NodeTag — distinct from
        // the Call-named "quote" form. qq / unquote / unquote-
        // splicing behaviour from #2807 unchanged. Soft / Off
        // contract preserved — no new metrics middle-layer.
        if (nv.tag == NodeTag::Quote)
            return;
        // If this node is a binding position, gensym its name
        // (into the name_map) but don't generate any target node.
        if (nv.tag == NodeTag::Let || nv.tag == NodeTag::LetRec || nv.tag == NodeTag::Define) {
            rename_binding_pre(nv.sym_id, session, expand_ckpt, hyg_ctr);
        } else if (nv.tag == NodeTag::Lambda) {
            const bool dotted = nv.int_value != 0;
            const auto nparams = nv.params.size();
            for (std::size_t i = 0; i < nparams; ++i) {
                if (dotted && i + 1 == nparams)
                    rename_rest_binding_pre(nv.params[i], session, expand_ckpt);
                else
                    rename_binding_pre(nv.params[i], session, expand_ckpt, hyg_ctr);
            }
            // Issue #2239: track rest-param bindings discovered
            // inside nested qq templates as their own observability
            // dimension (separate from the flat rest-param counter).
            if (dotted && qq_depth > 0)
                g_macro_rest_param_nested_qq_hits_total.fetch_add(1, std::memory_order_relaxed);
        } else if (nv.tag == NodeTag::MacroDef) {
            // Nested macro defs inside a template: rest bit is bit 0 of
            // int_value (same encoding as add_macrodef).
            const bool dotted = (nv.int_value & 1) != 0;
            const auto nparams = nv.params.size();
            for (std::size_t i = 0; i < nparams; ++i) {
                if (dotted && i + 1 == nparams)
                    rename_rest_binding_pre(nv.params[i], session, expand_ckpt);
                else
                    rename_binding_pre(nv.params[i], session, expand_ckpt, hyg_ctr);
            }
            if (dotted && qq_depth > 0)
                g_macro_rest_param_nested_qq_hits_total.fetch_add(1, std::memory_order_relaxed);
        }
        std::vector<aura::ast::NodeId> scan_children(nv.children.begin(), nv.children.end());
        for (auto c : scan_children)
            pre_scan(c, qq_depth, session, expand_ckpt, hyg_ctr);
    }
    aura::ast::SymId rename_binding(aura::ast::SymId sid, const CloneSessionPolicy& session,
                                    ExpandCheckpointGuard& expand_ckpt, std::uint64_t& hyg_ctr) {
        using namespace aura::ast;
        if (sid == INVALID_SYM || !name_map)
            return transplant(sid);
        auto name = std::string(source_pool.resolve(sid));
        // Prefer pre-scan / rest renames first so template-introduced
        // rest bindings (name_map) win over a same-named macro param.
        auto it = name_map->find(name);
        if (it != name_map->end())
            return target_pool.intern(it->second);
        // Macro params, builtins keep their name (free uses → Variable subst)
        if ((subst && subst->count(name)) || detail::hygiene_builtins_contains(name))
            return transplant(sid);
        // Issue #2804: gensym-map-size ceiling — parity with rename_binding_pre.
        // Clone walk can still allocate names pre-scan missed or refused;
        // without this check max_gensym_map_size is only half-enforced.
        const auto gensym_cap = effective_max_gensym_map_size(session);
        if (gensym_cap > 0 && name_map->size() >= gensym_cap) {
            note_hygiene_last_limit_reason(kHygieneLimitReasonGensymCeiling);
            g_macro_self_evo_gensym_map_size_exceeded_total.fetch_add(1, std::memory_order_relaxed);
            g_clone_walk_gensym_ceiling_exceeded_total.fetch_add(1, std::memory_order_relaxed);
            g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
            g_hygiene_violation_in_macro_expand_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #3183: mid-walk ceiling deny in rename_binding — roll
            // back target FlatAST partial additions via expand_ckpt.try_restore()
            // (same pattern as rename_binding_pre / steal / pass-limit —
            // L1749 / L2253 / L2768 / L2789). nm_ckpt RAII on this frame
            // rolls back name_map on return. hyg_ctr untouched above so
            // serial stays safe vs name_map.size() (#2811).
            expand_ckpt.try_restore();
            return aura::ast::NULL_NODE;
        }
        // Issue #4419: same process serial as rename_binding_pre, after the
        // ceiling return so a deny does not fetch_add (#2811).
        auto fresh = std::string("__") + name + "_" + std::to_string(bind_gensym_serial()) + "_" +
                     std::to_string(hyg_ctr++);
        (*name_map)[name] = fresh;
        return target_pool.intern(fresh);
    }
    aura::ast::NodeId clone_variable(const aura::ast::NodeView& v, bool local_in_quote,
                                     bool local_in_unquote) {
        using namespace aura::ast;
        // Hygienic: check name_map for renamed bindings.
        // Issue #3181: under quote, transplant verbatim (no name_map
        // lookup — pre_scan stopped at the quote boundary).
        // Issue #2807: under unquote / unquote-splicing, transplant
        // verbatim (caller scope — pre_scan stopped at the unquote
        // boundary, but the outer qq Let binding's __x_N still
        // resolves via resolve_name, breaking verbatim contract).
        if (local_in_quote) {
            return target.add_variable(transplant(v.sym_id));
        } else if (local_in_unquote && name_map) {
            return target.add_variable(transplant(v.sym_id));
        } else if (name_map) {
            auto name = resolve_name(v.sym_id);
            return target.add_variable(target_pool.intern(name));
        } else {
            return target.add_variable(transplant(v.sym_id));
        }
    }
    aura::ast::NodeId clone_call(const std::vector<aura::ast::NodeId>& child_ids) {
        std::vector<aura::ast::NodeId> args(child_ids.begin() + 1, child_ids.end());
        if (child_ids.empty())
            return aura::ast::NULL_NODE;
        return target.add_call(child_ids[0], args);
    }
    aura::ast::NodeId clone_lambda(const aura::ast::NodeView& v,
                                   const std::vector<aura::ast::NodeId>& child_ids,
                                   std::vector<aura::ast::SymId>& param_syms,
                                   const CloneSessionPolicy& session, bool local_in_quote,
                                   bool local_in_unquote) {
        using namespace aura::ast;
        // Issue #2018 / #2169: preserve dotted rest flag (int_value != 0).
        // Fallback: if dotted rest param did not get a __rest_ gensym
        // while hygiene is on, force-repair + incomplete counter.
        // Issue #2805: never map hygiene_builtins names (let, list, …)
        // into name_map — pre-scan already skips them; overwriting would
        // rename free Variable uses of those builtins in the body.
        // Issue #3181: skip rest-param fallback repair under quote —
        // quote data has no __rest_<serial> mapping (pre_scan stopped at
        // the quote boundary). param_syms.back() is verbatim.
        if (!child_ids.empty()) {
            const bool dotted = v.int_value != 0;
            if (dotted && !param_syms.empty() && name_map && session.allow_rest_hygiene &&
                !local_in_quote && !local_in_unquote) {
                auto rest_name = std::string(target_pool.resolve(param_syms.back()));
                if (rest_name.rfind("__rest_", 0) != 0) {
                    const std::string src_nm =
                        !v.params.empty() ? std::string(source_pool.resolve(v.params.back()))
                                          : rest_name;
                    // Issue #2805: builtins stay unmapped (parity with
                    // rename_rest_binding_pre / rename_binding_pre).
                    if (detail::hygiene_builtins_contains(src_nm) ||
                        detail::hygiene_builtins_contains(rest_name)) {
                        g_dotted_rest_builtin_rename_prevented_total.fetch_add(
                            1, std::memory_order_relaxed);
                        // Keep param_syms.back() as the transplanted
                        // original name — do not force __rest_fb_ gensym.
                    } else {
                        const auto serial =
                            g_macro_rest_gensym_serial.fetch_add(1, std::memory_order_relaxed);
                        auto fresh =
                            std::string("__rest_fb_") + rest_name + "_" + std::to_string(serial);
                        param_syms.back() = target_pool.intern(fresh);
                        if (!v.params.empty())
                            (*name_map)[src_nm] = fresh;
                        g_macro_rest_param_hygiene_total.fetch_add(1, std::memory_order_relaxed);
                        g_macro_rest_param_hygiene_incomplete_total.fetch_add(
                            1, std::memory_order_relaxed);
                        g_hygiene_violation_in_macro_expand_total.fetch_add(
                            1, std::memory_order_relaxed);
                        // Issue #3215: rest spine should have been stamped — Agent reason.
                        note_hygiene_last_limit_reason(kHygieneLimitReasonRestUnmarked);
                    }
                }
            }
            return target.add_lambda(param_syms, child_ids[0], /*dotted=*/dotted);
        }
        return aura::ast::NULL_NODE;
    }
    aura::ast::SymId checked_binding_name(aura::ast::SymId sid, bool local_in_quote,
                                          bool local_in_unquote, const CloneSessionPolicy& session,
                                          ExpandCheckpointGuard& expand_ckpt,
                                          bool production_surface, std::uint64_t& hyg_ctr,
                                          bool& aborted) {
        using namespace aura::ast;
        auto s = (local_in_quote || local_in_unquote)
                     ? transplant(sid)
                     : rename_binding(sid, session, expand_ckpt, hyg_ctr);
        if (production_surface && (s == NULL_NODE || inner_expand_production_limit_deny())) {
            expand_ckpt.try_restore();
            aborted = true;
        }
        return s;
    }
    aura::ast::NodeId clone_let(const aura::ast::NodeView& v,
                                const std::vector<aura::ast::NodeId>& child_ids,
                                const CloneSessionPolicy& session,
                                ExpandCheckpointGuard& expand_ckpt, bool production_surface,
                                bool local_in_quote, bool local_in_unquote, std::uint64_t& hyg_ctr,
                                bool& aborted) {
        using namespace aura::ast;
        if (child_ids.size() < 2)
            return aura::ast::NULL_NODE;
        // Issue #3816: abort before add_let after rename deny (checkpoint may already be
        // consumed — no post-deny add_*).
        SymId s = checked_binding_name(v.sym_id, local_in_quote, local_in_unquote, session,
                                       expand_ckpt, production_surface, hyg_ctr, aborted);
        if (aborted)
            return aura::ast::NULL_NODE;
        return (v.tag == aura::ast::NodeTag::Let)
                   ? target.add_let(s, child_ids[0], child_ids[1])
                   : target.add_letrec(s, child_ids[0], child_ids[1]);
    }
    aura::ast::NodeId clone_set(const aura::ast::NodeView& v,
                                const std::vector<aura::ast::NodeId>& child_ids,
                                bool local_in_quote, bool local_in_unquote) {
        using namespace aura::ast;
        if (!child_ids.empty()) {
            // Issue #120: if the set! target is a macro param, look
            // up the arg and use ITS sym_id (resolved from target).
            // Otherwise the set! would target the macro param
            // (e.g., "a") which isn't bound in the calling env.
            // Issue #3181: under quote, skip subst lookup — quoted
            // data is not substituted, set! target is verbatim.
            // Issue #3507: template-introduced bindings (let/lambda
            // gensyms in name_map) must rename the assignment target
            // too. Param subst still wins so swap! writes the caller.
            // Unquote mirrors Variable: caller-scope, no name_map.
            SymId set_name_sid = transplant(v.sym_id);
            if (local_in_quote || (local_in_unquote && name_map)) {
                // verbatim
            } else {
                bool hit_subst = false;
                if (!local_in_quote && subst) {
                    if (v.sym_id != INVALID_SYM) {
                        auto set_name = std::string(source_pool.resolve(v.sym_id));
                        auto sit = subst->find(set_name);
                        if (sit != subst->end()) {
                            auto arg_v = target.get(sit->second);
                            if (arg_v.tag == NodeTag::Variable) {
                                set_name_sid = arg_v.sym_id;
                                hit_subst = true;
                            }
                        }
                    }
                }
                if (!hit_subst && name_map)
                    set_name_sid = target_pool.intern(resolve_name(v.sym_id));
            }
            return target.add_set(set_name_sid, child_ids[0]);
        }
        return aura::ast::NULL_NODE;
    }
    aura::ast::NodeId clone_define(const aura::ast::NodeView& v,
                                   const std::vector<aura::ast::NodeId>& child_ids,
                                   const CloneSessionPolicy& session,
                                   ExpandCheckpointGuard& expand_ckpt, bool production_surface,
                                   bool local_in_quote, bool local_in_unquote,
                                   std::uint64_t& hyg_ctr, bool& aborted) {
        using namespace aura::ast;
        if (child_ids.empty())
            return aura::ast::NULL_NODE;
        // Issue #3816: abort before add_define after rename deny.
        SymId s = checked_binding_name(v.sym_id, local_in_quote, local_in_unquote, session,
                                       expand_ckpt, production_surface, hyg_ctr, aborted);
        if (aborted)
            return aura::ast::NULL_NODE;
        return target.add_define(s, child_ids[0]);
    }
    aura::ast::NodeId clone_macrodef(const aura::ast::NodeView& v,
                                     const std::vector<aura::ast::NodeId>& child_ids,
                                     const std::vector<aura::ast::SymId>& param_syms,
                                     bool production_surface, ExpandCheckpointGuard& expand_ckpt,
                                     bool& aborted) {
        using namespace aura::ast;
        // Issue #4101: copy a nested define. new_id NULL makes the
        // production parent abort the whole clone with no limit
        // reason, so a later inner deny never has a MacroDef tail
        // for the caller to truncate. The macro name stays the
        // source spelling (pre_scan gensyms params only); params
        // already went through rename_binding.
        if (!child_ids.empty()) {
            const bool dotted = (v.int_value & 1) != 0;
            const bool hygienic_bit = (v.int_value & 2) != 0;
            const bool preserved = (v.int_value & 4) != 0;
            if (production_surface && inner_expand_production_limit_deny()) {
                expand_ckpt.try_restore();
                aborted = true;
                return aura::ast::NULL_NODE;
            }
            return target.add_macrodef(transplant(v.sym_id), param_syms, child_ids[0], dotted,
                                       hygienic_bit, preserved);
        }
        return aura::ast::NULL_NODE;
    }
    bool clone_children(aura::ast::NodeId body_id, int hygiene_depth, int depth_limit,
                        bool local_in_quote, int qq_depth, const std::string& qq_head_name,
                        aura::ast::NodeId qq_arg_id, const CloneSessionPolicy& session,
                        ExpandCheckpointGuard& expand_ckpt, bool production_surface,
                        std::vector<aura::ast::NodeId>& child_ids) {
        using namespace aura::ast;
        // Issue #483: snapshot child NodeIds before recursion — recursive
        // clone / set_child on either flat can replace a parent's
        // PersistentChildVector and invalidate v.children spans.
        std::vector<aura::ast::NodeId> source_children;
        {
            auto fresh = source.get(body_id);
            source_children.assign(fresh.children.begin(), fresh.children.end());
        }
        for (auto cid : source_children) {
            // Issue #365 / #2806: pass depth+1 into the recursive frame
            // (explicit parameter; siblings share the same depth).
            // Issue #3181: propagate local_in_quote to recursive children so
            // the subtree inside quote is cloned verbatim (no rename, no
            // name_map write).
            // Issue #3606: per-child qq depth (replaces the #2807 uniform
            // in_unquote bool). quasiquote template arg → depth + 1;
            // unquote / unquote-splicing arg at depth ≤ 1 → caller-scope
            // verbatim zone (kUnquoteCallerScopeDepth); at depth > 1 →
            // depth - 1 (still outer template — #2239). Head symbol and
            // verbatim-zone children inherit depth.
            int child_qq_depth = qq_depth;
            if (!qq_head_name.empty() && qq_depth >= 0 && cid == qq_arg_id) {
                if (qq_head_name == "quasiquote")
                    child_qq_depth = qq_depth + 1;
                else
                    child_qq_depth = (qq_depth <= 1) ? kUnquoteCallerScopeDepth : qq_depth - 1;
            }
            const auto cloned = clone_macro_body_at_depth(
                target, target_pool, source, source_pool, cid, subst, name_map, cloned_marker,
                hygiene_depth + 1, depth_limit, local_in_quote, child_qq_depth, session);
            child_ids.push_back(cloned);
            // Issue #3321: production fail-fast after nested steal-abort.
            // Issue #3506: same restore for nested depth / gensym / cap / pass.
            // Soft/Off: continue (historical half-write contract).
            // Issue #3888: also key on NULL_NODE (counter / fiber ceiling), not
            // only sticky global reason — same face as #3816 let/define belts.
            if (production_surface &&
                (cloned == NULL_NODE || inner_expand_production_limit_deny())) {
                expand_ckpt.try_restore();
                return false;
            }
        }
        return true;
    }
    void stamp_cloned_node(aura::ast::NodeId new_id, aura::ast::NodeId body_id,
                           const aura::ast::NodeView& v) {
        using namespace aura::ast;
        // Issue #190: use the caller's specified marker
        // (MacroIntroduced for macro expansion, User for closure
        // materialization). The recursive calls already set the
        // marker on each child node, so this is just the outer
        // wrapper node.
        // Issue #1908 / #2810 / #3260: force repin on MacroIntroduced clone.
        // Bridge contract (aura_jit_bridge.h / aura_macro_provenance_repin_on_steal):
        //   - always bumps file-level g_repin_fallback_total
        //   - was_violation=0 (clone is not a hygiene reject — #3260 Bug 1)
        //   - when ev_ptr non-null (or TLS resolves an Evaluator), dual-writes
        //     CompilerMetrics::macro_provenance_repin_on_steal_total
        // Pre-#2810 always passed nullptr → production compiler_metrics stayed 0
        // even with Evaluator wired via CompilerService::set_query_evaluator.
        // Resolve active Evaluator (yield hook / query TLS / scheduler) so
        // multi-tenant dashboards can attribute clones per-Evaluator.
        // Issue #3341: never pass nullptr on this production clone path —
        // resolve first; ev_ptr may still be null only when no Evaluator
        // is wired (true module-unaware / early boot). Bridge dual-writes
        // per-Evaluator CompilerMetrics when non-null.
        if (cloned_marker == aura::ast::SyntaxMarker::MacroIntroduced) {
            void* ev_ptr = aura_evaluator_resolve_current_for_macro();
            const int r = aura_macro_provenance_repin_on_steal(
                ev_ptr, static_cast<std::uint64_t>(cloned_marker), /*was_violation=*/0);
            // r == 2 → per-eval dual-write succeeded (bridge return contract #2810).
            if (r >= 2)
                g_clone_macro_provenance_per_evaluator_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
        }
        target.set_marker(new_id, cloned_marker);
        target.set_loc(new_id, v.line, v.col);
        // Issue #390: populate the per-node schema
        // cache. Pre-#390 the type checker had to
        // re-infer the type of every macro-cloned
        // node from scratch (the cloned body had
        // no pre-computed type). Post-#390 we copy
        // the source node's schema_cache (or
        // type_id_ as a fallback) into the cloned
        // node's schema_cache column, so the type
        // checker can use it as a cache hit signal
        // and avoid the re-inference. The
        // (compile:schema-cache-stats) Aura
        // primitive reports the hit rate.
        if (source.schema_cache(body_id) != 0) {
            target.set_schema_cache(new_id, source.schema_cache(body_id));
        } else if (source.type_id(body_id) != 0) {
            target.set_schema_cache(new_id, source.type_id(body_id));
        }
        // Issue #290: also OR kMacroExpansion into the
        // macro_dirty_ bitmask on every node in the cloned
        // subtree (root + descendants). Single hook point for
        // ALL clone_macro_body callers (eval_flat top-level,
        // expand_inner_macros for nested, evaluator_eval_flat
        // closure materialization). We condition on
        // cloned_marker == MacroIntroduced so the
        // closure-materialization call site (which passes
        // User) doesn't accidentally trip the dirty bit.
        // Iterative walk via std::vector stack — no
        // recursion, safe for pathological depth.
        //
        // Issue #1891: also stamp expansion provenance at clone
        // time (not only fiber restamp #1612) so AST→IR lowering
        // sees non-zero provenance for MacroIntroduced nodes and
        // blame / JIT hygiene can correlate back to the expansion
        // origin without waiting for steal/GC repair.
        if (cloned_marker == aura::ast::SyntaxMarker::MacroIntroduced) {
            if (aura_evaluator_mutation_boundary_depth() > 0)
                aura_evaluator_bump_macro_expand_checkpoint_save();
            // Issue #1245 Phase 1: fiber-aware hygiene provenance counter for
            // concurrent clone_macro_body (steal/GC/hot-swap contexts).
            // Full dirty-to-fiber peel follows; metric makes the path visible.
            const auto fiber_id = aura_fiber_current_id();
            if (fiber_id != 0)
                g_macro_clone_concurrent_fiber_total.fetch_add(1, std::memory_order_relaxed);
            g_macro_clone_hygiene_dirty_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #1248: hygiene tracer expansion count (MacroIntroduced stamps).
            g_hygiene_tracer_expansions.fetch_add(1, std::memory_order_relaxed);
            (void)fiber_id;
            // Prefer source body provenance; else weak-link to source body id
            // (same weak pattern as fiber restamp #1612 / #1891).
            const std::uint32_t src_prov = source.provenance(body_id);
            const std::uint32_t origin =
                src_prov != 0 ? src_prov : static_cast<std::uint32_t>(body_id == 0 ? 1 : body_id);
            // Issue #4309: a node is owned iff this frame allocated it:
            // id >= size_at_frame_entry && id < target.size().
            // Record target.size() before this frame's add_* calls.
            // Subst hits and dotted-rest remaining args fail owned().
            // Fresh clone nodes and the dotted-rest list/pair spine pass.
            auto owned = [&](aura::ast::NodeId id) noexcept {
                return static_cast<std::size_t>(id) >= owned_floor && id < target.size();
            };
            std::vector<aura::ast::NodeId> stack;
            if (owned(new_id))
                stack.push_back(new_id);
            while (!stack.empty()) {
                auto cur = stack.back();
                stack.pop_back();
                if (!owned(cur))
                    continue;
                target.apply_macro_dirty_bits(
                    cur, static_cast<std::uint8_t>(
                             aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion));
                // Issue #2098: bump per-cloned-subtree schema-cache +
                // dirty/provenance stamp counter — bumped per MacroIntroduced
                // node that received kMacroExpansion dirty bit in this walk,
                // giving observability into the stamping rate across rest-param
                // + nested qq + schema_cache copy paths (the existing iterative
                // stamp walk was previously silent in metrics).
                g_macro_schema_cache_dirty_stamped_total.fetch_add(1, std::memory_order_relaxed);
                if (target.provenance(cur) == 0)
                    target.set_provenance(cur, origin);
                auto cv = target.get(cur);
                std::vector<aura::ast::NodeId> walk_children(cv.children.begin(),
                                                             cv.children.end());
                for (auto child : walk_children) {
                    if (owned(child))
                        stack.push_back(child);
                }
            }
        }
    }
    bool detect_mid_walk_steal(int hygiene_depth, std::uint64_t steal0,
                               const CloneSessionPolicy& session,
                               ExpandCheckpointGuard& expand_ckpt) {
        using namespace aura::ast;
        // Issue #3303: steal mid-clone → fail-closed at ALL depths. Was:
        // depth==0 only — nested clone walks left a residual race window
        // where partial nodes were visible to readers not holding the
        // expand checkpoint before ExpandCheckpointGuard::try_restore() +
        // NameMapCheckpoint rollback completed. Now: every recursion level
        // detects steal delta and stamps a stable agent-facing reason;
        // nm_ckpt is null at nested depth (only constructed at depth==0),
        // so no name_map rollback at nested level — name_map consistency
        // is owned by the top-level claim (see ConcurrentCloneGuard
        // ownership documentation). The top-level depth's expand_ckpt
        // still rolls back via the C-linkage checkpoint, which protects
        // all nested additions too.
        // Issue #3303: observe nested steal-check path even when no
        // steal detected, so agents can see how often the check fires.
        // Top-level depth does not bump this counter — only nested.
        if (hygiene_depth > 0) // top-level excluded
            g_macro_clone_nested_steal_check_total.fetch_add(1, std::memory_order_relaxed);
        // hygiene_depth > 0 gate (top-level excluded) — #3303 AC6 source-cite.
        const auto steal1 = aura_fiber_static_cross_fiber_mutation_safe_steal_total() +
                            g_clone_walk_steal_inject.load(std::memory_order_relaxed);
        const bool nested_steal =
            session.nested_steal_abort != nullptr && *session.nested_steal_abort;
        if (steal1 > steal0 || nested_steal) {
            if (session.nested_steal_abort)
                *session.nested_steal_abort = true;
            g_macro_clone_steal_abort_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #3303: stamp stable agent-facing reason. Previously
            // stored kHygieneLimitReasonPassLimit (3), which was
            // semantically wrong — pass-limit and steal-abort are
            // distinct reasons. The new kHygieneLimitReasonStealAbort
            // (6) lets agent replay distinguish "hygiene ceiling
            // failed" (3) from "fiber-steal during expand walk" (6).
            g_macro_clone_last_reject_reason.store(kHygieneLimitReasonStealAbort,
                                                   std::memory_order_relaxed);
            // Issue #3303: also stamp global hygiene reason so
            // hygiene_last_limit_reason_string() returns "steal-abort"
            // for agent replay (not just the clone-reject reason).
            note_hygiene_last_limit_reason(kHygieneLimitReasonStealAbort);
            // Issue #3341: durable Agent string on the mutate-hygiene
            // reject surface (last_mutate_error_). Counter-only steal-abort
            // left replay with totals but no reason string.
            aura_evaluator_note_steal_abort_mid_expand();
            // Issue #3544: explicit fiber-hygiene unwind (gensym_map_size /
            // clone_in_flight). NameMapCheckpoint + expand_ckpt already
            // roll back map / FlatAST; this clears the per-fiber slot.
            unwind_fiber_hygiene_on_steal(aura_fiber_current_id());
            // Issue #3157: roll back target FlatAST additions (target.add_*
            // allocations done by the recursive clone walk between steal0
            // and steal1). expand_ckpt.try_restore() is safe at all depths —
            // Soft/Off path unaffected (expand_ckpt.owned == false → no-op +
            // dtor skips commit, preserving historical half-write).
            expand_ckpt.try_restore();
            return true; // nm_ckpt rolls back (depth==0 only)
        }
        return false;
    }
    void clear_sticky_hygiene_on_success(std::uint8_t reason0) {
        using namespace aura::ast;
        // Issue #3756 / #3787 / #4034: successful top-level expand clears sticky
        // production last_limit so a later pass-loop / peer expand is not
        // permanently poisoned.
        //   #4034 (a): if global reason is unchanged since walk entry (reason0),
        //     this walk did not stain — CAS clear (covers sticky 1/2/3/6/7).
        //   #3756/#3787: also clear 8/9/10 if a sibling stamped them mid-walk
        //     when reason0 was 0 / different.
        //   #3787/#4034: clear this fiber's 1/2/3/6/7/8/9/10 slot (host tests
        //     often share fiber_id 0). Keep 4/5 (#3888 Agent-facing).
        auto r = g_macro_hygiene_last_limit_reason.load(std::memory_order_relaxed);
        if (r != 0 && r == reason0) {
            g_macro_hygiene_last_limit_reason.compare_exchange_strong(
                r, 0, std::memory_order_relaxed, std::memory_order_relaxed);
        }
        r = g_macro_hygiene_last_limit_reason.load(std::memory_order_relaxed);
        if (r == kHygieneLimitReasonSameFlatReject || r == kHygieneLimitReasonNameMapShared ||
            r == kHygieneLimitReasonConcurrentTopLevel) {
            g_macro_hygiene_last_limit_reason.compare_exchange_strong(
                r, 0, std::memory_order_relaxed, std::memory_order_relaxed);
        }
        const auto fid = static_cast<std::uint32_t>(aura_fiber_current_id());
        std::scoped_lock lock(g_fiber_hygiene_mu);
        if (auto it = g_fiber_hygiene_map.find(fid); it != g_fiber_hygiene_map.end()) {
            const auto fr = it->second.last_limit_reason;
            if (fr == kHygieneLimitReasonGensymCeiling || fr == kHygieneLimitReasonDepthLimit ||
                fr == kHygieneLimitReasonPassLimit || fr == kHygieneLimitReasonStealAbort ||
                fr == kHygieneLimitReasonCapabilityDeny ||
                fr == kHygieneLimitReasonSameFlatReject || fr == kHygieneLimitReasonNameMapShared ||
                fr == kHygieneLimitReasonConcurrentTopLevel)
                it->second.last_limit_reason = 0;
        }
    }
};
static aura::ast::NodeId clone_walk(CloneWalkCtx& ctx, aura::ast::NodeId body_id, int hygiene_depth,
                                    int session_depth_limit, bool in_quote, int qq_depth,
                                    CloneSessionPolicy session) {
    auto& target = ctx.target;
    auto& target_pool = ctx.target_pool;
    auto& source = ctx.source;
    auto& source_pool = ctx.source_pool;
    auto* subst = ctx.subst;
    auto* name_map = ctx.name_map;
    auto cloned_marker = ctx.cloned_marker;
    using namespace aura::ast;
    // Issue #4034: snapshot process-global last_limit at top-level entry so
    // a successful walk can CAS-clear sticky 1/2/3/6/7 that predated this
    // expand (peer / prior ceiling poison) without clobbering a concurrent
    // rewrite stamped mid-walk. Soft/Off: plain atomic load only (no lock).
    const std::uint8_t reason0 =
        (hygiene_depth == 0) ? g_macro_hygiene_last_limit_reason.load(std::memory_order_relaxed)
                             : std::uint8_t{0};
    // Issue #4034-residual: a prior walk's own deny stamp must not abort
    // this walk before its own ceiling can stamp (see helper note).
    if (hygiene_depth == 0)
        retire_own_fiber_pre_walk_deny();
    // Issue #2806: residual TLS mirror for diagnostics only (not authority).
    s_hygiene_depth() = hygiene_depth;
    // Issue #2171: capture cross-flat status at top-level entry so the
    // success-path exit can call ensure_cross_flat_expand_consistency()
    // exactly once per top-level clone (recursive calls walk the same
    // target/source so all recursions share the cross_flat status; we
    // only need to restamp + counter-bump once for the whole subtree).
    // Issue #2806: use explicit hygiene_depth (not TLS) so concurrent
    // top-level clones never mis-detect cross_flat_top.
    const bool cross_flat_top =
        (hygiene_depth == 0) && ((&target != &source) || (&target_pool != &source_pool));
    // Issue #1652: per-call success-path observability bump (fired once per
    // clone_macro_body invocation that survives the early-return hygiene
    // checks). The per-node count (clone_macro_introduced_nodes_created) is
    // deferred to #1688 along with the clone_macro_body recursive-walk
    // refactor that threads the cumulative count through the AST walk.
    g_macro_expansion_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2021: track concurrent top-level clone occupancy (not recursive
    // re-entries on the same thread). Peak is visible via query/metrics.
    // Issue #3303 ownership contract:
    //   TOP-LEVEL OWNS name_map FOR THE WHOLE SUBTREE.
    //   NESTED NEVER RE-CLAIMS.
    //   - depth==0 (top-level): arms same-flat + name_map claim via
    //     claim_same_flat_clone / claim_name_map_clone. Production rejects
    //     shared name_map (#3094) to prevent silent UB on concurrent
    //     unordered_map mutation.
    //   - depth>0 (nested): early-returns from the constructor with
    //     armed=false; inherits the top-level's same-flat + name_map claim
    //     for subtree consistency. Nested recursion must NOT re-claim —
    //     re-claiming would either double-count (inflated in-flight peak)
    //     or falsely reject (shared name_map reject under production).
    //   - nested mid-walk steal detection (Issue #3303) is observation
    //     only: stamps a stable agent-facing reason (kHygieneLimitReason
    //     StealAbort=6) and bumps g_macro_clone_nested_steal_check_total.
    //     The actual C-linkage checkpoint rollback still happens at the
    //     top-level depth via the top-level steal check + expand_ckpt
    //     try_restore(), which protects all nested additions too.
    struct ConcurrentCloneGuard {
        bool armed = false;
        bool rejected_same_flat = false;
        bool rejected_shared_name_map = false;
        bool rejected_concurrent_top_level = false;
        bool claimed_flat = false;
        bool claimed_name_map = false;
        bool holds_top_level_lock = false;
        std::uint32_t captured_fiber_id = 0;
        const aura::ast::FlatAST* target_ptr = nullptr;
        // Issue #2241: capture name_map* by value — dtor cannot touch
        // enclosing function parameters (C++ local-class rule).
        const std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                 std::equal_to<>>* name_map_ptr = nullptr;
        ConcurrentCloneGuard(
            const std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                     std::equal_to<>>* nm,
            int depth, const aura::ast::FlatAST* tgt) noexcept
            : target_ptr(tgt)
            , name_map_ptr(nm) {
            // Issue #2806: arm occupancy only for explicit top-level depth.
            if (depth != 0)
                return;
            // Issue #3028: two top-level writers into the same FlatAST
            // reject (stable reason). Nested recursion (depth>0) inherits
            // the top-level claim. Cross-flat concurrent clones still allowed.
            if (tgt && !claim_same_flat_clone(tgt)) {
                rejected_same_flat = true;
                g_macro_clone_same_flat_reject_total.fetch_add(1, std::memory_order_relaxed);
                g_macro_clone_last_reject_reason.store(2, std::memory_order_relaxed);
                // Issue #3321: Agent-stable string (not counter-only). last_reject_reason
                // stays 2 for #3028; last_limit_reason is the distinct code 8.
                note_hygiene_last_limit_reason(kHygieneLimitReasonSameFlatReject);
                return;
            }
            claimed_flat = tgt != nullptr;
            // Issue #3094: shared name_map pointer concurrent reject.
            // Production-only (Restricted/Strict or force_hygienic). Soft/Off
            // zero-cost — claim is gated on is_sandbox_active(). Prevents
            // the silent UB window where two fibers mutate the same
            // std::unordered_map concurrently (insert/erase/lookup during
            // rename + NameMapCheckpoint rollback erasing keys another fiber
            // still relies on + gensym ceiling decision racing with another
            // fiber's map size). Issue #3981: hash collisions linear-probe
            // rather than allowing a second writer without a slot.
            if (nm && aura::core::sandbox::is_sandbox_active() && !claim_name_map_clone(nm)) {
                rejected_shared_name_map = true;
                g_macro_clone_name_map_shared_reject_total.fetch_add(1, std::memory_order_relaxed);
                g_macro_clone_last_reject_reason.store(4, std::memory_order_relaxed);
                // Issue #3321: Agent-stable string. last_reject_reason stays 4 for #3094.
                note_hygiene_last_limit_reason(kHygieneLimitReasonNameMapShared);
                // Release the FlatAST claim we already took so we don't leak.
                if (claimed_flat && target_ptr)
                    release_same_flat_clone(target_ptr);
                claimed_flat = false;
                return;
            }
            claimed_name_map = (nm != nullptr);
            // Issue #3544: production (Restricted/Strict) serializes
            // top-level clone via one process-global try_lock. Soft/Off:
            // one is_sandbox_active load, no mutex. Overlap stays
            // observation-only (#2806 concurrent_top_level_total).
            if (aura::core::sandbox::is_sandbox_active()) {
                if (!g_top_level_clone_mu.try_lock()) {
                    rejected_concurrent_top_level = true;
                    g_clone_macro_body_concurrent_refused_total.fetch_add(
                        1, std::memory_order_relaxed);
                    g_clone_macro_body_concurrent_top_level_total.fetch_add(
                        1, std::memory_order_relaxed);
                    g_macro_clone_last_reject_reason.store(10, std::memory_order_relaxed);
                    note_hygiene_last_limit_reason(kHygieneLimitReasonConcurrentTopLevel);
                    if (claimed_name_map && name_map_ptr)
                        release_name_map_clone(name_map_ptr);
                    claimed_name_map = false;
                    if (claimed_flat && target_ptr)
                        release_same_flat_clone(target_ptr);
                    claimed_flat = false;
                    return;
                }
                holds_top_level_lock = true;
            }
            armed = true;
            const auto prev = g_macro_clone_in_flight.fetch_add(1, std::memory_order_relaxed);
            // Issue #2806: another top-level clone already in flight.
            if (prev > 0)
                g_clone_macro_body_concurrent_top_level_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            const auto n = prev + 1;
            auto peak = g_macro_clone_concurrent_peak.load(std::memory_order_relaxed);
            while (n > peak && !g_macro_clone_concurrent_peak.compare_exchange_weak(
                                   peak, n, std::memory_order_relaxed)) {
            }
            // Issue #2097: capture fiber-id for per-fiber hygiene snapshot.
            // Top-level entry only (nested recursion on the same thread
            // already inherited depth from the outermost call). The per-fiber
            // map is keyed by fiber-id, so two concurrent top-level expand
            // calls on different fibers get independent snapshots (AC1).
            captured_fiber_id = aura_fiber_current_id();
            if (captured_fiber_id != 0)
                bump_fiber_hygiene_on_enter(captured_fiber_id, depth);
        }
        ~ConcurrentCloneGuard() noexcept {
            // Issue #3094: release name_map claim before FlatAST claim so
            // another fiber blocked on the same map unblocks first.
            if (claimed_name_map && name_map_ptr)
                release_name_map_clone(name_map_ptr);
            if (claimed_flat && target_ptr)
                release_same_flat_clone(target_ptr);
            if (armed) {
                g_macro_clone_in_flight.fetch_sub(1, std::memory_order_relaxed);
                // Issue #2097: zero per-fiber depth on exit (violations
                // persist for agent diagnostic; depth re-bumps on entry).
                // Issue #2241: snapshot the live name_map occupancy so
                // gensym_map_size reflects the rename footprint of this expand.
                if (captured_fiber_id != 0) {
                    const std::size_t nm_size = name_map_ptr ? name_map_ptr->size() : 0u;
                    bump_fiber_hygiene_on_exit(captured_fiber_id, nm_size);
                }
            }
            if (holds_top_level_lock)
                g_top_level_clone_mu.unlock();
        }
        ConcurrentCloneGuard(const ConcurrentCloneGuard&) = delete;
        ConcurrentCloneGuard& operator=(const ConcurrentCloneGuard&) = delete;
        ConcurrentCloneGuard(ConcurrentCloneGuard&&) = delete;
        ConcurrentCloneGuard& operator=(ConcurrentCloneGuard&&) = delete;
    } concurrent_guard{name_map, hygiene_depth, &target};
    // Issue #3756: shared name_map reject must abort like same-flat —
    // the ctor stamps reason 9 and releases claims, then returned
    // before try_lock. Ignoring the flag let the second fiber keep
    // walking the same unordered_map (UB) and skip the top-level mutex.
    if (concurrent_guard.rejected_same_flat || concurrent_guard.rejected_concurrent_top_level ||
        concurrent_guard.rejected_shared_name_map)
        return NULL_NODE;
    // Issue #2023: top-level clone entry also consults MacroSelfEvo so
    // direct clone_macro_body (without macro_expand_all) cannot bypass
    // the sandbox. Nested recursion skips the check.
    struct TopLevelMacroCapGuard {
        bool armed = false;
        bool denied_ = false;
        int session_depth_limit = MAX_HYGIENE_DEPTH;
        int prev_depth = MAX_HYGIENE_DEPTH;
        bool prev_rest = true;
        static bool& s_entry_stdlib_macro() noexcept {
            thread_local bool v = false;
            return v;
        }
        explicit TopLevelMacroCapGuard(int depth) noexcept {
            const bool stdlib_macro = s_entry_stdlib_macro();
            s_entry_stdlib_macro() = false;
            if (depth != 0)
                return;
            // Issue #6258 / #5195: a hygienic macro defined by a lib/std
            // module is shipped with the runtime — expanding it does not
            // require the user-macro MacroSelfEvo grant. Keep runtime depth
            // cap and per-fiber hygiene budget intact.
            if (stdlib_macro) {
                const std::uint32_t cur_fid = aura_fiber_current_id();
                if (aura_macro_self_evo_check_fiber_hygiene_budget(cur_fid) != 0) {
                    denied_ = true;
                    return;
                }
                armed = true;
                prev_depth = s_effective_max_depth();
                prev_rest = s_allow_rest_hygiene();
                session_depth_limit = combine_depth_limit(0);
                s_effective_max_depth() = session_depth_limit;
                s_allow_rest_hygiene() = true;
                s_force_hygienic() = false;
                s_max_gensym_map_size() = 0;
                s_max_violations_per_fiber() = 0;
                aura_macro_self_evo_set_fiber_violation_budget(0);
                session = CloneSessionPolicy{true, 0, false};
                session.stdlib_macro = true;
                return;
            }
            using aura::core::capability::check_macro_self_evo;
            const auto tenant = tenant_for_macro_self_evo_check();
            const bool sandbox_active = aura::core::sandbox::is_sandbox_active();
            const auto chk = check_macro_self_evo(tenant, sandbox_active, /*wildcard_ok=*/false);
            if (!chk.allowed) {
                g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
                // Issue #3028: member flag — not TLS sentinel -1 (fiber leak).
                denied_ = true;
                // Issue #4389: check_macro_self_evo already stored process
                // sentinel 7. That atom is not the #4078 authority (#4034 /
                // #4150). Stamp this fiber so a NULL clone is capability-deny
                // instead of make_void(). emit_hygiene_limit_se keeps
                // current_mutation_epoch(). The #4149 mutate deny does not
                // reach this arm — it stays process-only.
                note_hygiene_last_limit_reason(kHygieneLimitReasonCapabilityDeny);
                return;
            }
            // Issue #2241: per-fiber hygiene violation budget gate
            // (refine #2097 FiberHygieneStats). When the budget is
            // non-zero AND the current fiber's recorded violations
            // exceed it, deny further expand on this fiber. The
            // helper bumps g_macro_self_evo_fiber_violation_deny_total
            // on deny and reads the per-fiber map under g_fiber_hygiene_mu.
            // Default budget=0 → unlimited (zero-cost early-out path
            // inside the helper, no map lookup). Threads into the
            // existing MacroSelfEvo sentinel machinery so the outer
            // `if (top_cap_guard.denied())` check returns NULL_NODE
            // without any new state.
            const std::uint32_t cur_fid = aura_fiber_current_id();
            if (aura_macro_self_evo_check_fiber_hygiene_budget(cur_fid) != 0) {
                if (detail::macro_self_evo_verbose()) {
                    std::fprintf(stderr,
                                 "[#2241 MacroSelfEvo] clone_macro_body denied: "
                                 "fiber %u exceeded hygiene violation budget "
                                 "(no clone work performed)\n",
                                 cur_fid);
                }
                denied_ = true;
                return;
            }
            armed = true;
            prev_depth = s_effective_max_depth();
            prev_rest = s_allow_rest_hygiene();
            // Issue #2101 / #3028: capability may only tighten further under
            // the process-wide runtime depth cap. Session limit is a member
            // (explicit authority); TLS is a diagnostic mirror only.
            {
                int cap_d = 0;
                if (chk.effective.max_depth > 0)
                    cap_d = static_cast<int>(chk.effective.max_depth);
                session_depth_limit = combine_depth_limit(cap_d);
                s_effective_max_depth() = session_depth_limit;
            }
            s_allow_rest_hygiene() = chk.effective.allow_rest_hygiene;
            // Issue #2243: thread 3 new MacroSelfEvo knobs through for the
            // duration of this expand + push the per-fiber violation budget
            // into the C-linkage helper used by the per-fiber hygiene gate.
            s_force_hygienic() = chk.effective.force_hygienic;
            s_max_gensym_map_size() = chk.effective.max_gensym_map_size;
            s_max_violations_per_fiber() = chk.effective.max_violations_per_fiber;
            aura_macro_self_evo_set_fiber_violation_budget(s_max_violations_per_fiber());
            session =
                CloneSessionPolicy{chk.effective.allow_rest_hygiene,
                                   chk.effective.max_gensym_map_size, chk.effective.force_hygienic};
        }
        ~TopLevelMacroCapGuard() noexcept {
            if (!armed)
                return;
            s_effective_max_depth() = prev_depth;
            s_allow_rest_hygiene() = prev_rest;
            // Issue #2243: restore the 3 new knobs to default-off so nested
            // expand / macro_expand_all doesn't leak outer-tenant limits.
            s_force_hygienic() = false;
            s_max_gensym_map_size() = 0;
            s_max_violations_per_fiber() = 0;
            aura_macro_self_evo_set_fiber_violation_budget(0);
        }
        TopLevelMacroCapGuard(const TopLevelMacroCapGuard&) = delete;
        TopLevelMacroCapGuard& operator=(const TopLevelMacroCapGuard&) = delete;
        TopLevelMacroCapGuard(TopLevelMacroCapGuard&&) = delete;
        TopLevelMacroCapGuard& operator=(TopLevelMacroCapGuard&&) = delete;
        // Issue #3685: session policy captured at arm — the walk reads this,
        // not TLS (fiber-yield immunity; TLS mirrors stay diagnostics).
        CloneSessionPolicy session{};
        [[nodiscard]] bool denied() const noexcept { return denied_; }
    };
    TopLevelMacroCapGuard::s_entry_stdlib_macro() = session.stdlib_macro;
    TopLevelMacroCapGuard top_cap_guard{hygiene_depth};
    // Issue #3685: depth==0 armed the guard and captured the session from
    // check_macro_self_evo; nested calls keep the caller's session.
    // Issue #4309: capture the caller's floor before depth-0 replaces the
    // session with the guard's policy (that aggregate leaves the sentinel).
    const std::size_t entry_floor = session.owned_floor;
    if (hygiene_depth == 0)
        session = top_cap_guard.session;
    if (entry_floor != static_cast<std::size_t>(-1))
        session.owned_floor = entry_floor;
    else if (hygiene_depth == 0)
        session.owned_floor = target.size();
    const std::size_t owned_floor = session.owned_floor;
    // Issue #5243: the extracted stamp step reads the frame floor through ctx.
    ctx.owned_floor = owned_floor;
    // Issue #3981: depth==0 owns the nested-steal sticky. Nested frames
    // copy the pointer through CloneSessionPolicy (not TLS).
    bool steal_abort_sticky = false;
    if (hygiene_depth == 0 && session.nested_steal_abort == nullptr)
        session.nested_steal_abort = &steal_abort_sticky;
    if (top_cap_guard.denied()) {
        if (detail::macro_self_evo_verbose()) {
            std::fprintf(stderr,
                         "[#2023 MacroSelfEvo] clone_macro_body denied: capability not granted "
                         "(no clone work performed)\n");
        }
        return NULL_NODE;
    }
    // Issue #365 / #2806: depth guard uses explicit hygiene_depth
    // (public API starts at 0; recursion passes depth+1). When depth
    // exceeds MAX_HYGIENE_DEPTH, degrade gracefully with NULL_NODE.
    // Warning once per top-level call (hygiene_depth==0 resets flag).
    static thread_local bool s_warned_this_call = false;
    if (hygiene_depth == 0) {
        s_warned_this_call = false;
    }
    // Issue #2023 / #2101 / #3028: honour min(hard, runtime, capability).
    // Explicit session_depth_limit (from parent / cap guard) is sole
    // authority — TLS is not read for this decision.
    int depth_limit = session_depth_limit;
    if (hygiene_depth == 0)
        depth_limit = top_cap_guard.session_depth_limit;
    else if (depth_limit <= 0)
        depth_limit = combine_depth_limit(0);
    if (hygiene_depth >= depth_limit) {
        // Issue #3304: refactored from direct store to the public API for
        // consistency with all other deny sites (clone / expand / mutate
        // / capability — all now route through note_hygiene_last_limit_reason).
        note_hygiene_last_limit_reason(kHygieneLimitReasonDepthLimit);
        if (!s_warned_this_call) {
            s_warned_this_call = true;
            // Issue #1247: include macro-origin provenance in the diagnostic
            // so Agents can locate which MacroIntroduced path blew the depth.
            g_macro_origin_provenance_errors.fetch_add(1, std::memory_order_relaxed);
            // Issue #1652: paired bump — depth exceeded is a hygiene violation
            // against the macro expand contract. Bump the new g_* counter.
            g_hygiene_violation_in_macro_expand_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2097: per-fiber hygiene violation snapshot (zero-cost
            // when not requested; live fiber-id here gives per-fiber attribution).
            bump_fiber_hygiene_on_violation(aura_fiber_current_id());
            if (depth_limit < MAX_HYGIENE_DEPTH)
                g_macro_self_evo_depth_clamp_total.fetch_add(1, std::memory_order_relaxed);
            const char* origin = (cloned_marker == aura::ast::SyntaxMarker::MacroIntroduced)
                                     ? "MacroIntroduced"
                                     : "User";
            std::fprintf(stderr,
                         "[#3183 warning] clone_macro_body depth-limit hit: "
                         "depth_limit=%d (hard MAX_HYGIENE_DEPTH=%d runtime_cap=%d); "
                         "marker=%s depth=%d "
                         "[MacroIntroduced provenance path]; deny / NULL_NODE "
                         "(fail-closed under force_hygienic — behaviour already "
                         "fail-closed; stale \"unhygienic substitution\" text "
                         "replaced — #3183).\n",
                         depth_limit, MAX_HYGIENE_DEPTH, runtime_hygiene_depth_cap(), origin,
                         hygiene_depth);
        }
        // Issue #2243: if force_hygienic is set, deny instead of silently
        // falling back to the unhygienic (original-name) substitution path on
        // depth-limit. Bumps force_hygienic_denied_total + macro_origin
        // provenance error counter; outer call returns NULL_NODE.
        if (session.force_hygienic) {
            g_macro_self_evo_force_hygienic_denied_total.fetch_add(1, std::memory_order_relaxed);
            g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
            g_macro_origin_provenance_errors.fetch_add(1, std::memory_order_relaxed);
            bump_fiber_hygiene_on_violation(aura_fiber_current_id());
            return NULL_NODE;
        }
        return NULL_NODE;
    }
    // Issue #1248: hygiene provenance tracer — track max depth + expansions.
    {
        auto cur = static_cast<std::uint64_t>(hygiene_depth);
        auto prev = g_hygiene_tracer_depth_max.load(std::memory_order_relaxed);
        while (cur > prev && !g_hygiene_tracer_depth_max.compare_exchange_weak(
                                 prev, cur, std::memory_order_relaxed)) {
        }
    }
    if (body_id == NULL_NODE || body_id >= source.size()) {
        // Issue #1652: paired bump — invalid body_id is a hygiene violation
        // (caller passed an out-of-range NodeId for the macro body).
        g_hygiene_violation_in_macro_expand_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2097: per-fiber hygiene violation snapshot.
        bump_fiber_hygiene_on_violation(aura_fiber_current_id());
        // Issue #2243: force_hygienic elevates invalid-body to a deny
        // instead of silent NULL_NODE; outermost caller returns NULL with
        // sentinel.
        if (session.force_hygienic) {
            g_macro_self_evo_force_hygienic_denied_total.fetch_add(1, std::memory_order_relaxed);
            g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
            g_macro_origin_provenance_errors.fetch_add(1, std::memory_order_relaxed);
        }
        return NULL_NODE;
    }
    // Issue #3028: top-level name_map checkpoint — fail-closed rollback so
    // a mid-clone steal / abort never publishes a half-written rename table.
    using NameMapT = std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                        std::equal_to<>>;
    struct NameMapCheckpoint {
        NameMapT* map = nullptr;
        // Issue #3912: snapshot key→value (not keys-only) so in-place
        // value mutation on a reused key is restored on steal/abort.
        std::unordered_map<std::string, std::string> snap;
        bool committed = false;
        explicit NameMapCheckpoint(NameMapT* m)
            : map(m) {
            if (!map)
                return;
            snap.reserve(map->size());
            for (const auto& kv : *map)
                snap.emplace(kv.first, kv.second);
        }
        void commit() noexcept { committed = true; }
        void rollback() noexcept {
            if (!map)
                return;
            map->clear();
            for (const auto& kv : snap)
                map->emplace(kv.first, kv.second);
        }
        NameMapCheckpoint(const NameMapCheckpoint&) = delete;
        NameMapCheckpoint& operator=(const NameMapCheckpoint&) = delete;
        NameMapCheckpoint(NameMapCheckpoint&&) = delete;
        NameMapCheckpoint& operator=(NameMapCheckpoint&&) = delete;
        ~NameMapCheckpoint() {
            if (!committed)
                rollback();
        }
    };
    NameMapCheckpoint nm_ckpt{hygiene_depth == 0 ? name_map : nullptr};
    // Issue #3157: install lightweight expand checkpoint for target
    // FlatAST additions under production surface. On steal-abort /
    // depth-limit fail, try_restore() rolls back target.add_* allocations
    // so orphan MacroIntroduced nodes never reach subsequent query /
    // densify. Soft/Off keeps historical half-write (zero-cost contract)
    // — production_surface gates ensure_installed(). Nested recursion
    // (hygiene_depth > 0) does NOT install — the top-level owns the
    // checkpoint for the whole subtree. install_macro_expand_checkpoint()
    // itself is a no-op when a MutationBoundary is already active, so
    // existing boundary callers continue to roll back via the boundary
    // itself (no double-rollback).
    const bool production_surface = aura::core::sandbox::is_sandbox_active();
    // Issue #5243: the rollback guard is one shared type now; this frame
    // keeps the same lifetime it had as a local declaration.
    ExpandCheckpointGuard expand_ckpt;
    if (hygiene_depth == 0 && production_surface)
        expand_ckpt.ensure_installed();
    // Issue #3608: save failed (no current Evaluator) and no
    // MutationBoundary owns rollback — arm the local target snapshot so
    // every deny site's try_restore() truncates half-adds. Boundary
    // stays SSOT: with a boundary active install_macro_expand_checkpoint
    // returned 0 and the local snapshot is NOT armed.
    if (hygiene_depth == 0 && production_surface && !expand_ckpt.owned &&
        aura_evaluator_mutation_boundary_depth() == 0)
        expand_ckpt.install_local_snapshot(target);
    // Issue #3303: capture steal0 at ALL depths (was depth==0 only).
    // Nested clones inherit the top-level name_map but can still observe
    // mid-walk steals; the delta comparison must work at every recursion
    // level so the steal detection site can fire on nested steals (it
    // stamps a stable reason + bumps a nested-only observation counter;
    // the actual top-level rollback still happens via the top-level
    // depth's expand_ckpt.try_restore() call, which protects all nested
    // additions too). Zero-cost — atomic load on the steal counter.
    const auto steal0 = aura_fiber_static_cross_fiber_mutation_safe_steal_total() +
                        g_clone_walk_steal_inject.load(std::memory_order_relaxed);
    // Issue #3981: test-only nested steal delta when the process steal
    // counter is the weak 0-stub. Armed once, consumed on the nested frame.
    if (hygiene_depth > 0 && g_arm_nested_steal_inject.exchange(0, std::memory_order_relaxed) != 0)
        g_clone_walk_steal_inject.fetch_add(1, std::memory_order_relaxed);
    auto v = source.get(body_id);
    // Issue #3181: clone walk in_quote boundary — quote (NodeTag::Quote or
    // Call-head "quote") is data, not code. pre_scan #3154 stops at
    // NodeTag::Quote, but the clone walk kept renaming Let/Lambda/Define
    // bindings inside quote, producing binding/ref split
    // `(quote (let ((__x_0 1)) x))` because the recursive children clone
    // runs BEFORE the Let rename_binding. Mirror pre_scan at clone walk
    // entry: detect quote boundary, propagate local_in_quote to all
    // recursive children, skip subst / rename_binding / name_map writes
    // under quote. transplant verbatim (string intern only). Soft/Off
    // zero-cost preserved — flag is a function parameter, not TLS.
    bool local_in_quote = in_quote;
    if (!local_in_quote) {
        if (v.tag == NodeTag::Quote) {
            local_in_quote = true;
        } else if (v.tag == NodeTag::Call && !v.children.empty()) {
            auto callee_n = source.get(v.children[0]);
            if (callee_n.tag == NodeTag::Variable) {
                auto cname = std::string(source_pool.resolve(callee_n.sym_id));
                if (cname == "quote")
                    local_in_quote = true;
            }
        }
    }
    // Issue #2807: unquote / unquote-splicing are caller-scope boundaries.
    // pre_scan stops at them (no name_map writes under unquote), but the
    // clone walk was consulting name_map blindly for Variable nodes inside
    // unquote — picking up OUTER Let bindings' __x_N gensyms and breaking
    // the verbatim contract for the caller-scope body. Mirror pre_scan at
    // clone walk entry: detect unquote boundary, propagate to recursive
    // children, skip name_map lookup for Variable under unquote. Active
    // only when name_map is non-null (otherwise no gensym path is
    // possible, and the existing transplant fallback already returns
    // verbatim). #3181 fix shape is the template — analogous boundary
    // detection, analogous local flag, analogous recursive threading.
    // Issue #3606: qq_depth replaces the #2807 boolean in_unquote.
    // Caller-scope verbatim zone ≡ crossed an unquote / unquote-splicing
    // boundary at depth ≤ 1 (subtree descends at kUnquoteCallerScopeDepth,
    // a negative sentinel that never collides with real qq depth ≥ 0).
    // An unquote at depth > 1 is still OUTER-TEMPLATE scope — depth drops
    // by one and the walk continues (#2239 residual: qq_depth never
    // decremented), so bindings inside it gensym and refs resolve via
    // name_map. Cache the Call-head qq form name for the per-child depth
    // assignment at the recursion site.
    // Issue #4420: resolve() is a view into buf_. pre_scan intern on a
    // same-flat pool can realloc it before the child-depth compare.
    // Own the name here; #3606 depth rules are unchanged.
    std::string qq_head_name;
    if (!local_in_quote && v.tag == NodeTag::Call && !v.children.empty()) {
        auto callee_n = source.get(v.children[0]);
        if (callee_n.tag == NodeTag::Variable) {
            // Issue #5532: compare the view first. Own the name only when
            // this call is a quasiquote head — #4420 still requires the
            // owned string before a later intern can move the pool buffer.
            auto cname_sv = source_pool.resolve(callee_n.sym_id);
            if (cname_sv == "quasiquote" || cname_sv == "unquote" ||
                cname_sv == "unquote-splicing") {
                auto cname = std::string(cname_sv);
                qq_head_name = std::move(cname);
            }
        }
    }
    const aura::ast::NodeId qq_arg_id =
        (!qq_head_name.empty() && v.children.size() >= 2) ? v.children[1] : NULL_NODE;
    // Caller-scope verbatim zone (replaces the #2807 local_in_unquote).
    const bool local_in_unquote = qq_depth < 0;
    // Variable substitution: if this variable is a macro param, return the arg clone.
    //
    // Issue #120: the arg's NodeId is in the *calling* FlatAST (= target),
    // not in `source` (the macro definition's FlatAST). The recursive
    // call to clone_macro_body with body_id=it->second would try to
    // read it->second from `source`, which is wrong (NodeId indices
    // are per-FlatAST). The fix: detect this case and return the
    // arg's NodeId as-is, then recursively clone its children from
    // `target` (not `source`).
    //
    // Issue #2169: template-introduced *rest* gensyms in name_map shadow
    // macro-param subst so nested `(lambda (... . rest) rest)` does not
    // capture the outer rest list wrap. Ordinary template bindings keep
    // pre-#2169 subst-first semantics (free macro-param uses).
    // Issue #3181: under quote (local_in_quote), quoted data is not
    // substituted — even if a quoted Variable matches a macro-param name,
    // it stays as the verbatim literal symbol.
    if (!local_in_quote && subst && v.tag == NodeTag::Variable && v.sym_id != INVALID_SYM) {
        // Issue #5532: both maps accept string_view. The view is consumed
        // by find() before any intern on this pool.
        auto name = source_pool.resolve(v.sym_id);
        bool shadowed_by_rest_gensym = false;
        if (name_map) {
            auto mit = name_map->find(name);
            if (mit != name_map->end() && mit->second.rfind("__rest_", 0) == 0)
                shadowed_by_rest_gensym = true;
        }
        if (!shadowed_by_rest_gensym) {
            auto it = subst->find(name);
            if (it != subst->end()) {
                // Issue #334 follow-up: REVERTED Quote-wrap from commit
                // 6b90641. The Quote-wrap made Variables in macro
                // bodies evaluate to the literal arg value (helped
                // define-struct), but it broke `set!` semantics in
                // normal macros: the set! target became a literal
                // symbol (the arg name) instead of the caller's
                // variable, causing test_a/190 to fail. The
                // original AST subst (returning the arg NodeId
                // directly) is restored for now. The proper fix for
                // #230 #1 (define-struct) is the env-binding path
                // (tracked in issue 334), not Quote-wrap.
                return it->second;
            }
        }
    }
    std::uint64_t hyg_ctr = 0; // Issue #265: per-call counter
    // Issue #120: pre-scan the body to populate name_map BEFORE cloning.
    // The body may reference gensym'd bindings (e.g., `(let ((tmp a)) (set! b tmp))`
    // — the inner `tmp` Variable reference must see the gensym'd name
    // when it's cloned). Without the pre-scan, the recursive clone
    // would process the inner `tmp` (as a Variable reference) before the
    // let binding is processed (which is what gensym's `tmp`).
    //
    // Issue #2018: Lambda / MacroDef with dotted rest — last param is a
    // rest binding; gensym via rename_rest_binding_pre (`__rest_` prefix).
    // Issue #3181: skip pre_scan when local_in_quote — quoted data has no
    // binding gensym. Issue #3754: also skip when local_in_unquote
    // (caller-scope verbatim zone). Nested clone frames used to start
    // pre_scan at qq depth zero, gensym'ing Let/Lambda/Define under
    // unquote into name_map while Variable refs still transplant
    // → binding/ref split. Inherit walk qq_depth so nested-qq unquote
    // at depth > 1 still decrements. Call-head "quote" is now a
    // pre_scan stop (parity with NodeTag::Quote / #3154).
    if (name_map && !local_in_quote && !local_in_unquote) {
        // Issue #2239 / #2807: qq-aware pre_scan. Tracks `(quasiquote ...)`,
        // `(unquote ...)`, and `(unquote-splicing ...)` boundaries so
        // rest-param bindings nested inside qq templates get gensym'd
        // (template scope), while unquote / unquote-splicing inner
        // expressions are NOT gensym'd (caller scope). Also bumps
        // g_macro_rest_param_nested_qq_hits_total whenever a dotted
        // Lambda/MacroDef is discovered inside qq (qq_depth > 0).
        ctx.pre_scan(body_id, qq_depth, session, expand_ckpt, hyg_ctr);
        // Issue #3506: pre_scan ignores rename_*_pre NULL_NODE; a ceiling
        // deny already try_restore'd. Abort the clone walk so later add_*
        // are not unguarded (checkpoint consumed). Soft/Off: continue.
        // Issue #3888 / #4034: sticky MI/rest still aborts via fiber ceiling
        // stamp (deny() consults per-fiber 1/2/3/6/7; global is dashboard).
        if (production_surface && inner_expand_production_limit_deny()) {
            expand_ckpt.try_restore();
            return aura::ast::NULL_NODE;
        }
    }
    // Clone children recursively (pass cloned_marker through).
    std::vector<aura::ast::NodeId> child_ids;
    if (!ctx.clone_children(body_id, hygiene_depth, depth_limit, local_in_quote, qq_depth,
                            qq_head_name, qq_arg_id, session, expand_ckpt, production_surface,
                            child_ids))
        return NULL_NODE;
    // Clone params (for Lambda nodes) — with hygienic renaming.
    // Issue #2018: rest (dotted last) already mapped via pre-scan
    // rename_rest_binding_pre; rename_binding prefers name_map.
    // Issue #3181: under quote, params are cloned verbatim (transplant
    // only, no rename_binding / no name_map write). Outside quote,
    // rename_binding (which consults name_map for pre-scan gensyms) is
    // the default.
    std::vector<aura::ast::SymId> param_syms;
    for (auto pid : v.params)
        param_syms.push_back((local_in_quote || local_in_unquote)
                                 ? ctx.transplant(pid)
                                 : ctx.rename_binding(pid, session, expand_ckpt, hyg_ctr));
    // Issue #3816: mirror #3506 after param/rename phase. rename_binding on
    // gensym-map ceiling try_restore + return NULL_NODE without advancing
    // hyg_ctr (#2811), but the walk still built param_syms and would
    // add_lambda / set_marker(MacroIntroduced) after the checkpoint was
    // consumed — unguarded half-write under production. Soft/Off: leave
    // historical continue/half-write (production_surface false when Off).
    if (production_surface && inner_expand_production_limit_deny()) {
        expand_ckpt.try_restore();
        return aura::ast::NULL_NODE;
    }
    // Optional hard abort: NULL SymId in param_syms under production means
    // a prior rename_binding deny (NULL_NODE == INVALID_SYM sentinel).
    if (production_surface) {
        for (auto sid : param_syms) {
            if (sid == aura::ast::NULL_NODE) {
                expand_ckpt.try_restore();
                return aura::ast::NULL_NODE;
            }
        }
    }
    aura::ast::NodeId new_id = NULL_NODE;
    switch (v.tag) {
        case NodeTag::LiteralInt:
            new_id = target.add_literal(v.int_value);
            break;
        case NodeTag::LiteralString:
            new_id = target.add_literalstring(ctx.transplant(v.sym_id));
            break;
        case NodeTag::Variable:
            new_id = ctx.clone_variable(v, local_in_quote, local_in_unquote);
            break;
        case NodeTag::Call:
            new_id = ctx.clone_call(child_ids);
            break;
        case NodeTag::IfExpr:
            if (child_ids.size() >= 3)
                new_id = target.add_if(child_ids[0], child_ids[1], child_ids[2]);
            break;
        case NodeTag::Lambda:
            new_id = ctx.clone_lambda(v, child_ids, param_syms, session, local_in_quote,
                                      local_in_unquote);
            break;
        case NodeTag::Let:
        case NodeTag::LetRec: {
            bool aborted = false;
            new_id = ctx.clone_let(v, child_ids, session, expand_ckpt, production_surface,
                                   local_in_quote, local_in_unquote, hyg_ctr, aborted);
            if (aborted)
                return NULL_NODE;
            break;
        }
        case NodeTag::Begin:
            if (!child_ids.empty())
                new_id = target.add_begin(child_ids);
            break;
        case NodeTag::Set:
            new_id = ctx.clone_set(v, child_ids, local_in_quote, local_in_unquote);
            break;
        case NodeTag::Quote:
            if (!child_ids.empty())
                new_id = target.add_quote(child_ids[0]);
            break;
        case NodeTag::Define: {
            bool aborted = false;
            new_id = ctx.clone_define(v, child_ids, session, expand_ckpt, production_surface,
                                      local_in_quote, local_in_unquote, hyg_ctr, aborted);
            if (aborted)
                return NULL_NODE;
            break;
        }
        case NodeTag::MacroDef: {
            bool aborted = false;
            new_id = ctx.clone_macrodef(v, child_ids, param_syms, production_surface, expand_ckpt,
                                        aborted);
            if (aborted)
                return NULL_NODE;
            break;
        }
        default:
            break;
    }
    if (new_id != NULL_NODE)
        ctx.stamp_cloned_node(new_id, body_id, v);
    // Issue #2171: cross-flat top-level clones must restamp + counter-bump
    // before returning so the freshly introduced MacroIntroduced subtree
    // leaves consistent marker / provenance / kMacroExpansion bits in
    // the target even when source pool's generation counter differs.
    // Single-flat and recursive frames are no-op (perf-stable for the
    // hot in-flat path used by macro_expand_all).
    if (cross_flat_top && new_id != NULL_NODE) {
        ensure_cross_flat_expand_consistency(target, target_pool, source, source_pool, new_id,
                                             owned_floor);
    }
    if (new_id != NULL_NODE) {
        if (ctx.detect_mid_walk_steal(hygiene_depth, steal0, session, expand_ckpt))
            return NULL_NODE;
        // Commit name_map only at depth==0 (nested inherits top-level).
        if (hygiene_depth == 0)
            nm_ckpt.commit();
    }
    if (hygiene_depth == 0 && new_id != NULL_NODE)
        ctx.clear_sticky_hygiene_on_success(reason0);
    return new_id;
}
static aura::ast::NodeId clone_macro_body_at_depth(
    aura::ast::FlatAST& target, aura::ast::StringPool& target_pool, aura::ast::FlatAST& source,
    aura::ast::StringPool& source_pool, aura::ast::NodeId body_id,
    const std::unordered_map<std::string, aura::ast::NodeId, aura::core::TransparentStringHash,
                             std::equal_to<>>* subst,
    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                       std::equal_to<>>* name_map,
    aura::ast::SyntaxMarker cloned_marker, int hygiene_depth, int session_depth_limit,
    bool in_quote = false, int qq_depth = 0, CloneSessionPolicy session = CloneSessionPolicy{});
aura::ast::NodeId clone_macro_body(
    aura::ast::FlatAST& target, aura::ast::StringPool& target_pool, aura::ast::FlatAST& source,
    aura::ast::StringPool& source_pool, aura::ast::NodeId body_id,
    const std::unordered_map<std::string, aura::ast::NodeId, aura::core::TransparentStringHash,
                             std::equal_to<>>* subst,
    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                       std::equal_to<>>* name_map,
    aura::ast::SyntaxMarker cloned_marker, std::size_t owned_floor, bool stdlib_macro) {
    // Issue #2806 / #3028: public API is always top-level depth=0.
    // session_depth_limit=0 → compute at entry from capability+runtime (not TLS).
    // Issue #4309: sentinel lets depth-0 snapshot target.size() before add_*.
    // An explicit floor (rest spine checkpoint) rides the session, which
    // nested frames copy. Depth stays the explicit argument.
    if (owned_floor == static_cast<std::size_t>(-1) && !stdlib_macro) {
        return clone_macro_body_at_depth(target, target_pool, source, source_pool, body_id, subst,
                                         name_map, cloned_marker, /*hygiene_depth=*/0,
                                         /*session_depth_limit=*/0, /*in_quote=*/false,
                                         /*qq_depth=*/0, CloneSessionPolicy{});
    }
    CloneSessionPolicy session{};
    session.owned_floor = owned_floor;
    session.stdlib_macro = stdlib_macro;
    return clone_macro_body_at_depth(target, target_pool, source, source_pool, body_id, subst,
                                     name_map, cloned_marker, /*hygiene_depth=*/0,
                                     /*session_depth_limit=*/0, /*in_quote=*/false,
                                     /*qq_depth=*/0, session);
}
static aura::ast::NodeId clone_macro_body_at_depth(
    aura::ast::FlatAST& target, aura::ast::StringPool& target_pool, aura::ast::FlatAST& source,
    aura::ast::StringPool& source_pool, aura::ast::NodeId body_id,
    const std::unordered_map<std::string, aura::ast::NodeId, aura::core::TransparentStringHash,
                             std::equal_to<>>* subst,
    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                       std::equal_to<>>* name_map,
    aura::ast::SyntaxMarker cloned_marker, int hygiene_depth, int session_depth_limit,
    bool in_quote, int qq_depth, CloneSessionPolicy session) {
    CloneWalkCtx ctx{target, target_pool, source,        source_pool,
                     subst,  name_map,    cloned_marker, session.owned_floor};
    return clone_walk(ctx, body_id, hygiene_depth, session_depth_limit, in_quote, qq_depth,
                      session);
}
namespace detail {
    aura::ast::NodeId unwrap_cons_chain_to_call(
        aura::ast::FlatAST* flat, aura::ast::StringPool* pool, aura::ast::NodeId root,
        const std::unordered_map<std::string, MacroExpansionDef, aura::core::TransparentStringHash,
                                 std::equal_to<>>& macros) {
        using namespace aura::ast;
        if (root == NULL_NODE)
            return NULL_NODE;
        auto v = flat->get(root);
        if (v.tag != NodeTag::Call || v.children.size() != 3)
            return NULL_NODE;
        auto callee_v = flat->get(v.child(0));
        if (callee_v.tag != NodeTag::Variable)
            return NULL_NODE;
        auto callee_name = std::string(pool->resolve(callee_v.sym_id));
        if (callee_name != "cons")
            return NULL_NODE;
        // First arg must be (quote <known-macro-sym>)
        auto arg0_v = flat->get(v.child(1));
        if (arg0_v.tag != NodeTag::Quote || arg0_v.children.empty())
            return NULL_NODE;
        auto quoted_v = flat->get(arg0_v.child(0));
        if (quoted_v.tag != NodeTag::Variable)
            return NULL_NODE;
        auto quoted_name = std::string(pool->resolve(quoted_v.sym_id));
        if (macros.find(quoted_name) == macros.end())
            return NULL_NODE;
        // Walk the cdr chain (v.child(2)) to collect arg NodeIds.
        // Each step: cdr is (cons <arg> <rest>) or (quote ()).
        std::vector<NodeId> args;
        NodeId cdr_id = v.child(2);
        while (cdr_id != NULL_NODE) {
            auto cdr_v = flat->get(cdr_id);
            if (cdr_v.tag == NodeTag::Quote) {
                // (quote ()) — end of list
                break;
            }
            if (cdr_v.tag != NodeTag::Call || cdr_v.children.size() != 3) {
                // Not a cons cell — bail
                return NULL_NODE;
            }
            auto c_callee = flat->get(cdr_v.child(0));
            if (c_callee.tag != NodeTag::Variable ||
                std::string(pool->resolve(c_callee.sym_id)) != "cons") {
                return NULL_NODE;
            }
            // Push the arg (cdr_v.child(1))
            args.push_back(cdr_v.child(1));
            cdr_id = cdr_v.child(2);
        }
        // Build Call(<quoted_name>, args...)
        auto macro_var = flat->add_variable(pool->intern(quoted_name));
        flat->set_marker(macro_var, SyntaxMarker::MacroIntroduced);
        auto call_id = flat->add_call(macro_var, args);
        // Issue #4649: the PUBLISHED Call carries MacroIntroduced too.
        // The head stamp alone left the Call looking like User syntax
        // (a mutate of that Call id saw User) — the unwrapped call is
        // macro-introduced, its arguments are the caller's nodes and
        // stay User.
        flat->set_marker(call_id, SyntaxMarker::MacroIntroduced);
        return call_id;
    }
} // namespace detail
// Issue #2239: focused rest-list hygiene stamp. Applied to the
// freshly allocated `(list remaining...)` Call in expand_inner_macros
// + macro_expand_all_body. Multi-pass expansion can re-introduce
// free uses of rest names without restamping the new list_call —
// without this stamp the new nodes are missing kMacroExpansion +
// provenance + schema_cache, so type checking re-infers and downstream
// hygiene gates (MutationBoundaryGuard etc.) don't see the new
// rest-list. Issue #3468: stamp Call+head (or pair cells along cdr),
// never remaining caller argument NodeIds.
// Issue #3153: helper dropped from static inline (kept inline) so
// evaluator_eval_flat.cpp dotted-rest + reexpand_call paths can call
// it from a different TU via the aura.compiler.macro_expansion module
// export (declared in macro_expansion.ixx). Definition stays here
// (single source of truth); inline keeps ODR-safe across TUs.
inline void stamp_rest_param_hygiene(aura::ast::FlatAST& target, const aura::ast::FlatAST& source,
                                     aura::ast::NodeId src_body_id, aura::ast::NodeId list_root) {
    using namespace aura::ast;
    if (list_root == NULL_NODE || list_root >= target.size())
        return;
    const std::uint32_t src_prov = source.provenance(src_body_id);
    const std::uint32_t origin =
        src_prov != 0 ? src_prov : static_cast<std::uint32_t>(src_body_id == 0 ? 1 : src_body_id);
    const std::uint64_t src_schema = source.schema_cache(src_body_id);
    // Issue #2808 / #142: rest-list spine is macro-introduced. Without
    // set_marker, is_macro_introduced() stays false and mutate gates
    // (replace-subtree / rebind) cannot reject rest-stamped nodes.
    // Issue #3468: stamp only the freshly allocated spine — never DFS
    // remaining children (those are caller User NodeIds).
    auto stamp_one = [&](NodeId id) {
        if (id == NULL_NODE || id >= target.size())
            return;
        target.apply_macro_dirty_bits(
            id, static_cast<std::uint8_t>(aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion));
        if (target.provenance(id) == 0)
            target.set_provenance(id, origin);
        if (src_schema != 0)
            target.set_schema_cache(id, src_schema);
        if (target.is_macro_introduced(id)) {
            g_stamp_rest_param_marker_skipped_total.fetch_add(1, std::memory_order_relaxed);
        } else {
            target.set_marker(id, SyntaxMarker::MacroIntroduced);
            g_stamp_rest_param_marker_set_total.fetch_add(1, std::memory_order_relaxed);
        }
        g_macro_schema_cache_rest_stamped_total.fetch_add(1, std::memory_order_relaxed);
    };
    stamp_one(list_root);
    const auto root_v = target.get(list_root);
    if (root_v.tag == NodeTag::Call) {
        if (!root_v.children.empty())
            stamp_one(root_v.child(0)); // Variable "list" / cons head
        return;
    }
    if (root_v.tag == NodeTag::Pair) {
        NodeId cur = list_root;
        for (;;) {
            const auto cv = target.get(cur);
            if (cv.tag != NodeTag::Pair || cv.children.size() < 2)
                break;
            const auto cdr = cv.child(1);
            if (cdr == NULL_NODE || cdr >= target.size())
                break;
            if (target.get(cdr).tag != NodeTag::Pair)
                break;
            stamp_one(cdr);
            cur = cdr;
        }
    }
}
// Issue #2808: test entry for static stamp_rest_param_hygiene (opaque FlatAST*).
extern "C" void aura_test_call_stamp_rest_param_hygiene(void* target_flat, void* source_flat,
                                                        std::uint32_t src_body_id,
                                                        std::uint32_t list_root) noexcept {
    if (!target_flat || !source_flat)
        return;
    stamp_rest_param_hygiene(*static_cast<aura::ast::FlatAST*>(target_flat),
                             *static_cast<const aura::ast::FlatAST*>(source_flat),
                             static_cast<aura::ast::NodeId>(src_body_id),
                             static_cast<aura::ast::NodeId>(list_root));
}
// Issue #4649: splice one child slot without moving the CALLER's edge.
// `new_child` replaces `old_child` in the slot; the CALLER keeps its live
// reverse link on either occupant.
static void splice_child_keep_caller_edge(aura::ast::FlatAST& flat, aura::ast::NodeId parent_id,
                                          std::uint32_t idx, aura::ast::NodeId new_child,
                                          aura::ast::NodeId old_child, aura::ast::NodeId caller);
// Issue #4649: the expand walk carries the STRUCTURAL parent of the
// node being expanded — the node that actually lists it in the tree
// being walked. parent_of() is NOT that node for a shared subst
// argument (#4309 keeps the CALLER's live reverse link), so a splice
// that used parent_of() wrote the caller's edge and moved the
// caller's syntax during the expand.
static aura::ast::NodeId expand_inner_macros_walk(
    aura::ast::FlatAST* flat, aura::ast::StringPool* pool, aura::ast::NodeId root,
    aura::ast::NodeId parent, int depth, int max_depth,
    const std::unordered_map<std::string, MacroExpansionDef, aura::core::TransparentStringHash,
                             std::equal_to<>>& macros,
    int ast_depth = 0) {
    using namespace aura::ast;
    // Issue #2809: this walk keeps the targeted restamp_after_qq_unwrap.
    if (root == NULL_NODE)
        return root;
    // Issue #3470: Restricted/Strict refuse qq-unwrap half-writes.
    // Soft/Off keeps historical half-write (one sandbox load; no ckpt).
    const bool production_surface = aura::core::sandbox::is_sandbox_active();
    // Issue #4292 / #4101: side flat only. Workspace uses truncate_to;
    // set-code would detach the caller. Nested sees the same flat.
    const bool in_place_workspace = aura_evaluator_expand_flat_is_workspace(flat) != 0;
    [[maybe_unused]] InnerExpandCkptFrame expand_ckpt(production_surface && !in_place_workspace);
    if (depth >= max_depth || ast_depth >= 256) {
        // Issue #3470: inner depth ceiling is DepthLimit (2), not PassLimit (3).
        // Issue #3304 / #3029: public note API (stable Agent reason).
        note_hygiene_last_limit_reason(kHygieneLimitReasonDepthLimit);
        return root;
    }
    // Issue #158: unwrap qq-built cons chains whose head is a
    // known macro. Without this, `(bar ,x)` inside a macro body
    // stays as `(cons (quote bar) ...)` after expand_qq, and the
    // main macro check below (which expects a Call head matching
    // a known macro) misses it.
    if (auto unwrapped = detail::unwrap_cons_chain_to_call(flat, pool, root, macros);
        unwrapped != NULL_NODE) {
        // Substitute the unwrapped Call for the original cons chain
        // at the parent's child slot, then recurse.
        // Issue #4649: the slot is the one that lists the cons chain.
        const auto parent_id = parent;
        const auto caller_edge = flat->parent_of(root);
        std::uint32_t unwrap_ci = 0;
        bool rewrote = false;
        if (parent_id != NULL_NODE) {
            auto parent_v = flat->get(parent_id);
            std::vector<aura::ast::NodeId> parent_children(parent_v.children.begin(),
                                                           parent_v.children.end());
            for (std::uint32_t ci = 0; ci < parent_children.size(); ++ci) {
                if (parent_children[ci] == root) {
                    unwrap_ci = ci;
                    splice_child_keep_caller_edge(*flat, parent_id, unwrap_ci, unwrapped, root,
                                                  caller_edge);
                    restamp_after_qq_unwrap(*flat, parent_id, unwrap_ci, unwrapped); // #2809
                    rewrote = true;
                    break;
                }
            }
        }
        // Recurse into the unwrapped Call (which is now a real
        // macro call site).
        auto next =
            expand_inner_macros_walk(flat, pool, unwrapped, parent_id, depth, max_depth, macros);
        // Issue #3470: production rolls back the unwrap edge if inner
        // expand hit depth/pass/steal/capability deny. clone / expand_all
        // own the checkpoint — try_restore only (no second install).
        // Soft/Off keeps the rewrite.
        if (production_surface && inner_expand_production_limit_deny_all()) {
            // Issue #4649: the consult widens to deny_all — a nested clone
            // that refused (same-flat 8 / name-map-shared 9 /
            // concurrent-top-level 10) rolls the unwrap edge back.
            // Issue #4077: do not set-code a Guard-owned checkpoint.
            // Issue #4292: owned frame calls
            // aura_evaluator_try_restore_macro_expand_checkpoint.
            if (expand_inner_checkpoint_owned())
                restore_owned_inner_expand_checkpoint();
            if (rewrote) {
                // #3470 belt restore: the pre-unwrap NodeId goes back into
                // the slot; #4649 puts the caller's live reverse link back.
                flat->set_child(parent_id, unwrap_ci, root);
                flat->restore_parent_link(root, caller_edge);
            }
            return root;
        }
        // Clone/expand may set_child again; restamp parent + result so
        // is_valid stays current (#2809 / #3388 observe-only oracle).
        if (rewrote)
            restamp_after_qq_unwrap(*flat, parent_id, unwrap_ci, next);
        return next;
    }
    {
        auto v = flat->get(root);
        if (v.tag == NodeTag::Call && !v.children.empty()) {
            std::vector<aura::ast::NodeId> call_args(v.children.begin(), v.children.end());
            auto callee_v = flat->get(call_args[0]);
            if (callee_v.tag == NodeTag::Variable) {
                auto cname = std::string(pool->resolve(callee_v.sym_id));
                auto it = macros.find(cname);
                if (it != macros.end()) {
                    // Build substitution: macro param → arg NodeId.
                    // Issue #146 follow-up: route through the pure helper
                    // so the substitution logic lives in evaluator_pure.ixx
                    // (single source of truth) and the legacy inline loop
                    // goes away. call_args is snapshotted above (Issue #483)
                    // so set_child during clone/expand cannot UAF v.children.
                    const auto& md = it->second;
                    // Issue #4834: fixed-arity call check. This walk has no
                    // diagnostic channel, so leave a mismatched call
                    // unexpanded; eval_flat then reports the arity error at
                    // the call site against the runtime registry.
                    const std::size_t provided_args = call_args.size() - 1;
                    const std::size_t regular_params =
                        md.dotted && !md.params.empty() ? md.params.size() - 1 : md.params.size();
                    if (md.dotted ? provided_args < regular_params
                                  : provided_args != regular_params)
                        return root;
                    auto subst = aura::compiler::pure::compute_macro_subst_pure(
                        md.params, call_args, md.dotted);
                    // Issue #2018: rest params on inner macros — build
                    // (list remaining...) into subst (same as eval_flat
                    // hygienic path).
                    // Issue #3817: snapshot before rest add_*/stamp —
                    // ExpandCheckpointGuard is inside clone and cannot
                    // rewind pre-entry MacroIntroduced rest spine.
                    // Soft/Off keeps historical half-write.
                    std::size_t rest_spine_ckpt = 0;
                    bool rest_spine_pending = false;
                    if (md.dotted && !md.params.empty()) {
                        rest_spine_ckpt = flat->size();
                        rest_spine_pending = true;
                        const std::size_t regular_count = md.params.size() - 1;
                        std::vector<aura::ast::NodeId> remaining;
                        for (std::size_t ai = regular_count + 1; ai < call_args.size(); ++ai)
                            remaining.push_back(call_args[ai]);
                        auto list_var = flat->add_variable(pool->intern("list"));
                        auto list_call = flat->add_call(list_var, remaining);
                        subst[md.params.back()] = list_call;
                        // Issue #2239: focused rest-list hygiene stamp —
                        // apply kMacroExpansion + provenance +
                        // schema_cache copy from the source rest
                        // binding (macro body in the source flat) to
                        // every node in the freshly allocated
                        // `(list remaining...)` spine. Without this,
                        // multi-pass expand_inner_macros can
                        // re-introduce free uses of rest names
                        // without restamping the new list_call.
                        stamp_rest_param_hygiene(*flat, *md.flat, md.body_id, list_call);
                    }
                    // Clone the macro body into the current flat and
                    // re-intern sym_ids. Use the runtime registry's
                    // `flat` / `pool` pointers as the source.
                    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                       std::equal_to<>>
                        rename_map;
                    auto* src_pool = md.pool ? md.pool : pool;
                    // Issue #3151: stamp MacroIntroduced on nested-expand clones.
                    // Top-level eval_flat (#3854) and macro_expand_all_body (#6105)
                    // already pass MacroIntroduced; inner expand was dropping to
                    // default User, so mutate:replace-subtree / mutate:remove-node
                    // would default-allow nested-expanded nodes without
                    // :allow-macro?, and query:pattern skip_macro_introduced would
                    // not hide nested expansion residue. Closure-materialization
                    // path (evaluator_eval_flat.cpp #1543) intentionally keeps
                    // User — that path is not touched.
                    // Issue #3890: snapshot before clone so inner-deny can
                    // truncate the committed MI body when no Guard owns the
                    // range (C-ABI ckpt restore does not drop those nodes).
                    const auto clone_ckpt = rest_spine_pending ? rest_spine_ckpt : flat->size();
                    const std::size_t clone_floor =
                        rest_spine_pending ? rest_spine_ckpt : static_cast<std::size_t>(-1);
                    // Issue #4649: the splice target is the node that
                    // ACTUALLY lists the macro call in the tree being
                    // walked (the walk's structural parent). For a
                    // shared subst argument parent_of(root) is the
                    // CALLER — the old target wrote the caller's edge
                    // and moved the caller's syntax during the expand.
                    const auto parent_id = parent;
                    // Issue #4649: the caller's edge for the shared
                    // node — the old occupant keeps it when the slot is
                    // rewritten (set_child clears the old occupant's
                    // reverse link).
                    const auto caller_edge = flat->parent_of(root);
                    // clang-format off
                    auto cloned =
                        clone_macro_body(*flat, *pool, *md.flat, *src_pool, md.body_id, &subst,
                                         &rename_map, aura::ast::SyntaxMarker::MacroIntroduced,
                                         clone_floor, md.stdlib_module);
                    // clang-format on
                    if (cloned == NULL_NODE) {
                        if (rest_spine_pending && production_surface)
                            flat->truncate_to(rest_spine_ckpt);
                        // Issue #4292: a clone that produced no body is
                        // not a successful expand. Capability / same-flat
                        // rejects do not all stamp the depth predicate;
                        // committing would publish this frame's snapshot
                        // as success. Restore only when this frame saved.
                        if (expand_inner_checkpoint_owned())
                            restore_owned_inner_expand_checkpoint();
                        return root;
                    }
                    // Recursively expand inner macros in the cloned body
                    cloned = expand_inner_macros_walk(flat, pool, cloned, parent_id, depth + 1,
                                                      max_depth, macros);
                    // Issue #3684: production refuses to splice a
                    // half-expanded clone — if the recursive inner expand
                    // hit a deny, try_restore the expand checkpoint and
                    // return the original (unexpanded) call root; the
                    // parent set_child below is skipped so no half tree is
                    // committed. Soft/Off keeps the splice (contract).
                    // Issue #4511: the child-walk consult widens to deny_all
                    // so a nested expand that stamped same-flat (8) /
                    // name-map-shared (9) / concurrent-top-level (10) also
                    // refuses — the unexpanded clone root is not published
                    // as if it were an expansion (#3753 face).
                    if (production_surface && inner_expand_production_limit_deny_all()) {
                        // Issue #4077: set-code only a checkpoint this expand
                        // installed. A Guard snapshot stays live until the
                        // dtor (depth is 0 after the stack pop, so depth is
                        // not ownership). Issue #4292: this frame owns one
                        // when the entry install returned non-zero.
                        // Truncate this expand's clone on the flat being
                        // expanded (#3890 / #3979).
                        if (expand_inner_checkpoint_owned())
                            restore_owned_inner_expand_checkpoint();
                        flat->truncate_to(clone_ckpt);
                        return root;
                    }
                    // Rewrite the parent's child to use the cloned body
                    if (parent_id != NULL_NODE) {
                        auto parent_v = flat->get(parent_id);
                        std::vector<aura::ast::NodeId> parent_children(parent_v.children.begin(),
                                                                       parent_v.children.end());
                        for (std::uint32_t ci = 0; ci < parent_children.size(); ++ci) {
                            if (parent_children[ci] == root) {
                                splice_child_keep_caller_edge(*flat, parent_id, ci, cloned, root,
                                                              caller_edge);
                                // Issue #2019: set_child bumps generation_;
                                // restamp MacroIntroduced so cloned body
                                // matches surrounding AST gen.
                                // Issue #2096: also run per-cloned-subtree
                                // restamp on the freshly introduced subtree.
                                restamp_after_expand(*flat, cloned);
                                break;
                            }
                        }
                    } else {
                        // Root-level expand: still restamp MacroIntroduced.
                        // Issue #2096: also restamp the cloned subtree root.
                        restamp_after_expand(*flat, cloned);
                    }
                    return cloned;
                }
            }
        }
    }
    // Not a macro call — recurse into children.
    // Issue #483: snapshot child ids; recursive set_child on this
    // node (or descendants) replaces PersistentChildVector storage.
    std::vector<aura::ast::NodeId> child_ids;
    {
        auto rv = flat->get(root);
        child_ids.assign(rv.children.begin(), rv.children.end());
    }
    // Issue #4151: the non-macro child walk needs the same production
    // gate as the macro-call arms above. A later sibling hitting
    // depth/pass/gensym/steal/cap deny otherwise leaves EARLIER
    // successful sibling expansions committed, and standalone callers
    // (Agent / self-evo / reexpand) install no outer
    // inner_expand_production_limit_deny(_all) + checkpoint-restore
    // belt — the sibling half-expand is observable. Per-child consult:
    // the first deny rolls this level back — restore the snapshotted
    // child edges (set_child re-links the original subtrees), truncate
    // this level's committed clone nodes back to the pre-walk size
    // (the same truncate_to / restore pattern the macro-call arm and
    // the outer belts use), and return the original root. Ancestors
    // observe the same deny and roll their own commits, so the whole
    // walk unwinds to the pre-expand tree. Soft/Off keeps the
    // historical partial expand (contract; #3062/#4078).
    const std::size_t child_ckpt = flat->size();
    for (auto child : child_ids) {
        // Issue #4649: the walk threads the STRUCTURAL parent — the
        // node that actually lists this child. parent_of(child) is
        // the CALLER for a shared subst argument, so a nested splice
        // that used it wrote the caller's edge.
        // Issue #6258: walking non-macro AST children advances ast_depth, not
        // macro expansion depth, so normal nested test-case bodies do not hit
        // max_depth=10 under sandboxed --preset dev.
        (void)expand_inner_macros_walk(flat, pool, child, root, depth, max_depth, macros,
                                       ast_depth + 1);
        // Issue #4511: this consult widens from inner_expand_production_limit_deny
        // to deny_all so sibling-refuse codes 8/9/10 (same-flat /
        // name-map-shared / concurrent-top-level, stamped by the next
        // sibling's depth-0 ConcurrentCloneGuard) roll back an EARLIER
        // sibling's committed splice too. A standalone caller (reexpand,
        // Agent self-evo) installs no outer belt, so with the narrow
        // predicate the half-expand stayed observable from the pre-call
        // root. Soft/Off keeps the historical partial expand (contract).
        if (production_surface && inner_expand_production_limit_deny_all()) {
            // Issue #4077: set-code only a checkpoint this expand
            // installed. A Guard snapshot stays live for the Guard
            // dtor. Issue #4292: nested frames do not re-claim, so
            // only the entry that saved restores.
            if (expand_inner_checkpoint_owned())
                restore_owned_inner_expand_checkpoint();
            std::vector<aura::ast::NodeId> current_children;
            {
                auto rv_now = flat->get(root);
                current_children.assign(rv_now.children.begin(), rv_now.children.end());
            }
            const std::size_t restore_n = child_ids.size() < current_children.size()
                                              ? child_ids.size()
                                              : current_children.size();
            for (std::size_t ci = 0; ci < restore_n; ++ci)
                if (current_children[ci] != child_ids[ci])
                    flat->set_child(root, static_cast<std::uint32_t>(ci), child_ids[ci]);
            flat->truncate_to(child_ckpt);
            return root;
        }
    }
    return root;
}
// Issue #4649: the exported entry point. The entry root's parent is
// the node that lists it (parent_of); every nested frame inherits the
// structural parent from the walk, so a nested splice never reaches
// the caller's edge.
aura::ast::NodeId expand_inner_macros(
    aura::ast::FlatAST* flat, aura::ast::StringPool* pool, aura::ast::NodeId root, int depth,
    int max_depth,
    const std::unordered_map<std::string, MacroExpansionDef, aura::core::TransparentStringHash,
                             std::equal_to<>>& macros) {
    const auto parent = (flat == nullptr || root == aura::ast::NULL_NODE) ? aura::ast::NULL_NODE
                                                                          : flat->parent_of(root);
    // Issue #4511: test-only inner-window claim (see the arm helper above).
    // One-shot exchange: armed → claim this flat before the nested clone, so
    // a same-flat refuse is deterministic instead of scheduler-dependent.
    if (flat != nullptr) {
        if (auto* armed = g_test_inner_claim_flat.exchange(nullptr, std::memory_order_acq_rel)) {
            if (armed == flat) {
                (void)claim_same_flat_clone(flat);
                g_test_inner_claim_taken.store(1, std::memory_order_release);
            }
        }
    }
    return expand_inner_macros_walk(flat, pool, root, parent, depth, max_depth, macros);
}
// Issue #4649: splice one child slot without moving the CALLER's edge.
// `old_child` is the slot's current occupant; `caller` is the node that
// still lists it (a shared subst argument — #4309 keeps the caller's
// live reverse link, so parent_of(old_child) is the CALLER and not the
// node that lists the child inside the expansion). The old occupant
// keeps that link (a plain set_child would clear it) and the new
// occupant keeps it too when the caller still lists it (the rollback
// restores the original child into the slot).
static void splice_child_keep_caller_edge(aura::ast::FlatAST& flat, aura::ast::NodeId parent_id,
                                          std::uint32_t idx, aura::ast::NodeId new_child,
                                          aura::ast::NodeId old_child, aura::ast::NodeId caller) {
    using namespace aura::ast;
    if (parent_id == NULL_NODE)
        return;
    const auto old_link = flat.parent_of(old_child);
    flat.set_child_keep_caller_edge(parent_id, idx, new_child);
    if (caller == NULL_NODE || caller == parent_id || caller >= flat.size())
        return;
    const auto cv = flat.get(caller);
    bool caller_lists_old = false;
    bool caller_lists_new = false;
    for (const auto cid : cv.children) {
        if (cid == old_child)
            caller_lists_old = true;
        if (cid == new_child)
            caller_lists_new = true;
    }
    if (caller_lists_old && old_link != parent_id)
        flat.restore_parent_link(old_child, caller);
    if (caller_lists_new)
        flat.restore_parent_link(new_child, caller);
}
// Issue #4687: child -> the live node that lists it, rebuilt at most
// once per macro_expand_all pass (and updated on every splice). A dead
// Call carries a preserved caller edge (#4309/#4649), so the
// parent_of == NULL skip cannot see it; a per-call tree walk would be
// O(live tree) per dead node on truncation-heavy flats.
// Issue #5530: post_mutation_macro_reexpand shares one map across every
// splice of a mutation, so this walk runs once per mutation, not once
// per Call.
using LiveSlotCache = std::unordered_map<aura::ast::NodeId, aura::ast::NodeId>;
// Issue #5530: full-walk count. The reexpand AC observes one fill per
// mutation; macro_expand_all still fills once per pass on its own map.
std::atomic<std::uint64_t> g_fill_live_slot_cache_calls{0};
extern "C" std::uint64_t aura_test_fill_live_slot_cache_calls_for_test(void) noexcept {
    return g_fill_live_slot_cache_calls.load(std::memory_order_relaxed);
}
extern "C" void aura_test_reset_fill_live_slot_cache_calls_for_test(void) noexcept {
    g_fill_live_slot_cache_calls.store(0, std::memory_order_relaxed);
}
// Full live-tree walk: record the first live parent of every child.
static void fill_live_slot_cache(aura::ast::FlatAST& flat, aura::ast::NodeId live_root,
                                 LiveSlotCache& cache) {
    using namespace aura::ast;
    g_fill_live_slot_cache_calls.fetch_add(1, std::memory_order_relaxed);
    cache.clear();
    // Empty means "not built yet" (find_live_child_slot_parent). A
    // childless root would stay empty and refill on every Call.
    // NULL_NODE is never a recorded child.
    auto seal = [&] { cache.emplace(NULL_NODE, NULL_NODE); };
    if (live_root == NULL_NODE || live_root >= flat.size() || !flat.is_live_node(live_root)) {
        seal();
        return;
    }
    std::vector<std::uint8_t> seen(flat.size(), 0);
    std::vector<NodeId> stack;
    auto push_once = [&](NodeId id) {
        if (id == NULL_NODE || id >= flat.size() || !flat.is_live_node(id) || seen[id] != 0)
            return;
        seen[id] = 1;
        stack.push_back(id);
    };
    push_once(live_root);
    while (!stack.empty()) {
        const auto cur = stack.back();
        stack.pop_back();
        const auto v = flat.get(cur);
        for (const auto cid : v.children) {
            if (cid == NULL_NODE || cid >= flat.size())
                continue;
            cache.emplace(cid, cur); // first live parent wins
            push_once(cid);
        }
    }
    seal();
}
// Incremental cache update after a splice: everything under the newly
// installed subtree is live now, so its children map to their parent.
static void record_subtree_slots(aura::ast::FlatAST& flat, aura::ast::NodeId root,
                                 LiveSlotCache& cache) {
    using namespace aura::ast;
    if (root == NULL_NODE || root >= flat.size())
        return;
    std::unordered_set<NodeId> seen;
    std::vector<NodeId> stack{root};
    while (!stack.empty()) {
        const auto cur = stack.back();
        stack.pop_back();
        if (cur == NULL_NODE || cur >= flat.size() || !flat.is_live_node(cur) ||
            !seen.insert(cur).second)
            continue;
        const auto v = flat.get(cur);
        for (const auto cid : v.children) {
            if (cid == NULL_NODE || cid >= flat.size())
                continue;
            cache[cid] = cur;
            stack.push_back(cid);
        }
    }
}
static aura::ast::NodeId find_live_child_slot_parent(aura::ast::FlatAST& flat,
                                                     aura::ast::NodeId live_root,
                                                     aura::ast::NodeId child,
                                                     LiveSlotCache* cache) {
    using namespace aura::ast;
    if (child == NULL_NODE || child >= flat.size())
        return NULL_NODE;
    auto lists_child = [&](NodeId parent) {
        if (parent == NULL_NODE || parent >= flat.size() || parent == child ||
            !flat.is_live_node(parent))
            return false;
        const auto pv = flat.get(parent);
        for (const auto cid : pv.children) {
            if (cid == child)
                return true;
        }
        return false;
    };
    const auto caller = flat.parent_of(child);
    const bool have_root = live_root != NULL_NODE && live_root < flat.size();
    if (!have_root)
        return lists_child(caller) ? caller : NULL_NODE; // legacy: no live root
    // Issue #4687: the live slot comes from a forward walk of the live
    // tree, never from a reverse-edge climb. parent_of is the CALLER
    // edge (#4309/#4649 keeps a shared subst child's live caller link),
    // and after truncation a dead node's stale reverse chain can
    // coincidentally pass through a live node — splicing there wrote a
    // dead slot and made the mutation bookkeeping walk a corrupt chain.
    // The per-pass map is built once (and updated on every splice) so
    // the cost is O(live tree) per pass, not per Call.
    if (cache != nullptr) {
        // Empty means this map has not been walked yet. fill seals it
        // (Issue #5530) so a childless root does not refill per Call.
        if (cache->empty())
            fill_live_slot_cache(flat, live_root, *cache);
        const auto it = cache->find(child);
        if (it == cache->end() || it->second == NULL_NODE)
            return NULL_NODE;
        return it->second;
    }
    // One-shot walk for a caller that did not pass a pass cache.
    // post_mutation_macro_reexpand passes one map for the mutation
    // (Issue #5530); this branch stays for other one-shot callers.
    LiveSlotCache local;
    fill_live_slot_cache(flat, live_root, local);
    const auto it = local.find(child);
    return it == local.end() ? NULL_NODE : it->second;
}
// Issue #4687: install a successful non-root expansion in the LIVE tree
// slot. parent_of() is only the caller edge handed to the existing
// splice_child_keep_caller_edge (a shared subst Call's reverse link stays
// on its caller). The bug shape: the caller was already spliced away, so
// set_child(parent_of) wrote the dead caller's slot, cleared the Call's
// live reverse edge and published an unexpanded Call in the clone while
// returning success.
bool splice_expansion_into_live_slot(aura::ast::FlatAST& flat, aura::ast::NodeId live_root,
                                     aura::ast::NodeId old_child, aura::ast::NodeId new_child,
                                     LiveSlotCache* live_slots) {
    using namespace aura::ast;
    if (old_child == NULL_NODE || new_child == NULL_NODE || old_child == new_child)
        return false;
    const auto caller = flat.parent_of(old_child);
    const auto structural = find_live_child_slot_parent(flat, live_root, old_child, live_slots);
    if (structural == NULL_NODE || structural >= flat.size())
        return false;
    // Snapshot the slots: splice_child_keep_caller_edge mutates them.
    const auto sv = flat.get(structural);
    std::vector<NodeId> slots(sv.children.begin(), sv.children.end());
    for (std::uint32_t ci = 0; ci < slots.size(); ++ci) {
        if (slots[ci] == old_child) {
            splice_child_keep_caller_edge(flat, structural, ci, new_child, old_child, caller);
            if (live_slots != nullptr) {
                // The old occupant no longer lives in this slot. Drop its
                // entry; a still-shared node is re-discovered by the next
                // pass's forward walk.
                live_slots->erase(old_child);
                (*live_slots)[new_child] = structural;
                record_subtree_slots(flat, new_child, *live_slots);
            }
            return true;
        }
    }
    return false;
}
aura::ast::NodeId macro_expand_all(aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                                   aura::ast::NodeId root, int max_passes, bool stdlib_module) {
    using namespace aura::ast;
    // Issue #4034-residual / #4598: retire THIS fiber's pre-walk deny stamp at
    // TOP-LEVEL ENTRY — the #4598 macro-free fast path and the #2023
    // capability gate both return before macro_expand_all_body, so a stamp
    // from a PREVIOUS top-level call survived those early exits and the
    // #4078 eval-entry consult then misattributed the old deny to this
    // macro-free program (set-code / eval-current returned InternalError
    // hygiene-pass-limit under Restricted with a stale reason armed).
    retire_own_fiber_pre_walk_deny();
    // Issue #2023: MacroSelfEvo capability gate — consult before any clone work.
    // Sandbox Off → permissive (no clamp). Strict / Restricted+active without
    // grant → reject with clear error and return root unchanged.
    // Issue #6258 / #5195: lib/std modules are runtime-shipped; loading and
    // expanding their hygienic macros does not require user MacroSelfEvo.
    if (stdlib_module) {
        const int rt_pass = runtime_hygiene_pass_cap();
        if (rt_pass > 0 && max_passes > rt_pass)
            max_passes = rt_pass;
        if (!flat.summary_has(SummaryFlag::HasMacroDef))
            return root;
        return macro_expand_all_body(flat, pool, root, max_passes, /*stdlib_module=*/true);
    }
    {
        using aura::core::capability::check_macro_self_evo;
        using aura::core::capability::g_capability_effect_metrics;
        const auto tenant = tenant_for_macro_self_evo_check();
        const bool sandbox_active = aura::core::sandbox::is_sandbox_active();
        const auto chk = check_macro_self_evo(tenant, sandbox_active, /*wildcard_ok=*/false,
                                              /*call_fiber_id=*/0, /*caller_mid=*/0,
                                              /*record=*/true, /*probe=*/true);
        if (!chk.allowed) {
            g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
            // Expected under Restricted without MacroSelfEvo grant — quiet
            // unless AURA_VERBOSE=1 (metrics still count denials).
            if (detail::macro_self_evo_verbose()) {
                std::fprintf(stderr,
                             "[#2023 MacroSelfEvo] macro_expand_all denied: %s "
                             "(no clone work performed)\n",
                             chk.deny_reason ? chk.deny_reason : "capability denied");
            }
            // Issue #4389: a define-hygienic-macro in this flat would have
            // entered clone_macro_body. Stamp the fiber (code 7) so #4078
            // refuses typecheck and eval of the unexpanded tree. A macro-free
            // tree, and defmacro / define-hygienic-macro* (preserved, no
            // clone), keep the #2023 quiet deny: process sentinel only, so
            // `(+ 1 2)` still evals. Do not move this stamp into the
            // capability sentinel — #4149 mutate denies must not arm the fiber.
            bool hygienic_clone_def = false;
            for (NodeId id = 0; id < flat.size(); ++id) {
                auto v = flat.get(id);
                if (v.tag == NodeTag::MacroDef && (v.int_value & 2) != 0 &&
                    (v.int_value & 4) == 0) {
                    hygienic_clone_def = true;
                    break;
                }
            }
            if (hygienic_clone_def)
                note_hygiene_last_limit_reason(kHygieneLimitReasonCapabilityDeny);
            return root;
        }
        g_macro_self_evo_allowed_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2101: process-wide runtime pass cap first (capability only tightens).
        {
            const int rt_pass = runtime_hygiene_pass_cap();
            if (rt_pass > 0 && max_passes > rt_pass) {
                max_passes = rt_pass;
                g_macro_self_evo_pass_clamp_total.fetch_add(1, std::memory_order_relaxed);
                g_capability_effect_metrics().macro_self_evo_pass_clamp_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        // Clamp passes further when MacroSelfEvo policy sets a tighter bound.
        if (chk.effective.max_expansion_passes > 0 &&
            max_passes > static_cast<int>(chk.effective.max_expansion_passes)) {
            max_passes = static_cast<int>(chk.effective.max_expansion_passes);
            g_macro_self_evo_pass_clamp_total.fetch_add(1, std::memory_order_relaxed);
            g_capability_effect_metrics().macro_self_evo_pass_clamp_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        // Issue #3028: TLS policy mirror is diagnostics / observability only.
        // clone_macro_body_at_depth uses explicit hygiene_depth + session
        // depth_limit (not s_effective_max_depth) for rename/ceiling.
        struct DepthPolicyGuard {
            int prev_depth;
            bool prev_rest;
            DepthPolicyGuard(int d, bool rest) noexcept
                : prev_depth(s_effective_max_depth())
                , prev_rest(s_allow_rest_hygiene()) {
                s_effective_max_depth() = d;
                s_allow_rest_hygiene() = rest;
            }
            ~DepthPolicyGuard() noexcept {
                s_effective_max_depth() = prev_depth;
                s_allow_rest_hygiene() = prev_rest;
            }
            DepthPolicyGuard(const DepthPolicyGuard&) = delete;
            DepthPolicyGuard& operator=(const DepthPolicyGuard&) = delete;
            DepthPolicyGuard(DepthPolicyGuard&&) = delete;
            DepthPolicyGuard& operator=(DepthPolicyGuard&&) = delete;
        };
        // Issue #2101: min(hard, runtime, capability) — capability cannot loosen.
        int cap_d = 0;
        if (chk.effective.max_depth > 0)
            cap_d = static_cast<int>(chk.effective.max_depth);
        const int eff_depth = combine_depth_limit(cap_d);
        if (eff_depth < MAX_HYGIENE_DEPTH) {
            g_macro_self_evo_depth_clamp_total.fetch_add(1, std::memory_order_relaxed);
            g_capability_effect_metrics().macro_self_evo_depth_clamp_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        // Concurrent-fiber policy: deny when other top-level clones are live
        // and policy forbids concurrent expand.
        if (!chk.effective.allow_concurrent_fiber &&
            g_macro_clone_in_flight.load(std::memory_order_relaxed) > 0) {
            g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
            g_capability_effect_metrics().macro_self_evo_denied_total.fetch_add(
                1, std::memory_order_relaxed);
            if (detail::macro_self_evo_verbose()) {
                std::fprintf(stderr, "[#2023 MacroSelfEvo] macro_expand_all denied: "
                                     "concurrent fiber expand not allowed by policy\n");
            }
            return root;
        }
        // Issue #4598: a macro-free workspace (the hot-swap bench) has no
        // MacroDef. The #402 summary bit is OR-ed eagerly at add_node and
        // recomputed on the heavy paths, so bit==0 is exact-absent — skip
        // the body walk (and the phase-1 linear probe, which scanned every
        // live node of a macro-free workspace on each eval-current).
        // Sticky-true after the last MacroDef is removed only re-enables
        // the scan that the walk performs anyway; it never skips work.
        if (!flat.summary_has(SummaryFlag::HasMacroDef))
            return root;
        DepthPolicyGuard depth_guard(eff_depth, chk.effective.allow_rest_hygiene);
        // Fall through into expand body with max_passes possibly clamped
        // and TLS depth set. Guard must outlive the loop — so we restructure:
        // the rest of the function body continues below with guard in scope.
        return macro_expand_all_body(flat, pool, root, max_passes);
    }
}
// Issue #4078: pre-pass child edges + markers of the FlatAST the caller
// holds. set-code publishes a new workspace and does not edit this
// object; truncate_to resizes the tail and leaves set_child slots on
// parents below size0. Defined above macro_expand_all_body so the
// #3062 source window still reaches the deny predicate.
// Issue #2023: body of macro_expand_all after capability gate (DepthPolicyGuard
// is held by the caller via TLS already set).
static aura::ast::NodeId macro_expand_all_body(aura::ast::FlatAST& flat,
                                               aura::ast::StringPool& pool, aura::ast::NodeId root,
                                               int max_passes, bool stdlib_module) {
    using namespace aura::ast;
    // Issue #4034-residual: a prior walk's own deny stamp must not abort
    // this pass-loop before its own ceiling can stamp (see helper note).
    retire_own_fiber_pre_walk_deny();
    const auto original_root = root;
    // Issue #3062: Restricted/Strict (sandbox active) refuse partial writes
    // on limit. Soft/Off keeps the historical half-expand return (zero-cost).
    const bool production_surface = aura::core::sandbox::is_sandbox_active();
    // Issue #5243: shared rollback guard type (same lifetime).
    ExpandCheckpointGuard expand_ckpt;
    // Issue #2019: track whether any pass expanded so we restamp
    // MacroIntroduced gens once before return (FlatAST consistency).
    bool any_expand = false;
    for (int pass = 0; pass < max_passes; ++pass) {
        // Phase 1: collect macro definitions
        struct MD {
            aura::ast::FlatAST* src_flat;
            aura::ast::StringPool* src_pool;
            std::vector<std::string> params;
            NodeId body_id;
            bool dotted;
            bool hygienic;  // Issue #120
            bool preserved; // Issue #230 #2
            NodeId def_id;  // Issue #4901: position of the MacroDef node
        };
        // Issue #4901: one entry per definition, in node order. A single
        // name -> MD map made the file final definition rewrite every call
        // (macro hoisting: 11 1000 printed as 1000 1000).
        std::unordered_map<std::string, std::vector<MD>, aura::core::TransparentStringHash,
                           std::equal_to<>>
            local_macros;
        bool has_macro_def = false;
        for (NodeId id = 0; id < flat.size(); ++id) {
            auto v = flat.get(id);
            if (v.tag == NodeTag::MacroDef) {
                has_macro_def = true;
                // Macro name is in sym_id; params follow
                auto macro_name = std::string(pool.resolve(v.sym_id));
                std::vector<std::string> params;
                for (auto pid : v.params)
                    params.push_back(std::string(pool.resolve(pid)));
                auto body_id = v.children.empty() ? NULL_NODE : v.child(0);
                // Issue #120: dotted is bit 0, hygienic is bit 1
                bool is_dotted = (v.int_value & 1) != 0;
                bool is_hygienic = (v.int_value & 2) != 0;
                bool is_preserved = (v.int_value & 4) != 0;
                // Issue #4759: a legacy `defmacro` is procedural - its body
                // runs with the arguments bound as DATA and the resulting
                // form is evaluated as code (eval_flat's legacy arm,
                // eval_data_as_code). This pass only clones the body with the
                // argument ASTs substituted, which for `(list 'begin e e)`
                // evaluated the arguments and returned the expansion as data
                // (`(twice 1)` -> `(begin 1 1)`, `(my-inc! z)` a no-op). Leave
                // legacy call sites to the walker, the same path a
                // single-form string `eval` already takes.
                if (!is_hygienic && !is_preserved)
                    continue;
                local_macros[macro_name].push_back(MD{&flat, &pool, std::move(params), body_id,
                                                      is_dotted, is_hygienic, is_preserved, id});
            }
        }
        if (!has_macro_def) {
            // No more macro defs — final restamp if we expanded earlier.
            if (any_expand)
                restamp_after_expand(flat);
            return root;
        }
        // Issue #3062: before any clone work, install a lightweight
        // expand checkpoint when production and no MutationBoundary.
        if (production_surface) {
            expand_ckpt.ensure_installed();
            // Issue #3608: no-Evaluator local target snapshot — deny sites
            // truncate half-adds without TLS (clone walk parity).
            if (!expand_ckpt.owned && aura_evaluator_mutation_boundary_depth() == 0)
                expand_ckpt.install_local_snapshot(flat);
            // Issue #4078: snapshot child edges even when the C-ABI
            // checkpoint is owned. depth>0 stays the boundary SSOT
            // (no second snapshot, no double restore).
            if (aura_evaluator_mutation_boundary_depth() == 0)
                expand_ckpt.arm_caller_edges(flat);
        }
        // Phase 2: find and expand macro calls
        bool expanded_any = false;
        NodeId new_root = root;
        // Issue #4687: per-pass live-slot map for the rare stale-caller
        // splice. Built lazily by the helper, updated on every splice.
        std::unordered_map<NodeId, NodeId> live_slot_cache;
        // Issue #4687: scan only the nodes that existed when the pass
        // began. A recursive macro otherwise re-enters its own fresh
        // clones in the same pass and flat.size() grows on every
        // expansion, so the loop never terminates; each pass then
        // expands one level and the pass limit stays the outer bound.
        const std::size_t pass_scan_limit = flat.size();
        for (NodeId id = 0; id < pass_scan_limit && id < flat.size(); ++id) {
            // Issue #3508: spliced-away Calls stay in the flat as User
            // orphans. Re-expanding them every pass sets expanded_any
            // forever and hits hygiene-pass-limit (production would
            // restore original_root and undo the splice).
            if (id != root && flat.parent_of(id) == NULL_NODE)
                continue;
            auto v = flat.get(id);
            if (v.tag == NodeTag::Call && !v.children.empty()) {
                std::vector<aura::ast::NodeId> call_args(v.children.begin(), v.children.end());
                auto callee_v = flat.get(call_args[0]);
                if (callee_v.tag == NodeTag::Variable) {
                    auto cname = std::string(pool.resolve(callee_v.sym_id));
                    auto it = local_macros.find(cname);
                    if (it != local_macros.end()) {
                        // Issue #4901: the definition in effect at this call
                        // is the last one written before it, not the file
                        // final one. Entries are pushed in ascending node
                        // order, so stop at the first definition at or after
                        // this call. A call before any definition stays
                        // unexpanded and is reported as an unbound call.
                        const MD* md_at = nullptr;
                        for (const auto& cand : it->second) {
                            if (cand.def_id >= id)
                                break;
                            md_at = &cand;
                        }
                        if (md_at == nullptr)
                            continue;
                        auto& md = *md_at;
                        // Build substitution: macro param → arg expression.
                        // Issue #146 follow-up: route through the pure
                        // helper. Rest-param handling stays here because
                        // it requires FlatAST mutation (allocating a
                        // pair-list) — that's stateful, not pure.
                        // Issue #4834: leave a fixed-arity mismatch
                        // unexpanded here so eval_flat reports it at the
                        // call site (this pass has no diagnostic channel).
                        const std::size_t provided_args = call_args.size() - 1;
                        const std::size_t regular_params = md.dotted && !md.params.empty()
                                                               ? md.params.size() - 1
                                                               : md.params.size();
                        if (md.dotted ? provided_args < regular_params
                                      : provided_args != regular_params)
                            continue;
                        auto subst = aura::compiler::pure::compute_macro_subst_pure(
                            md.params, call_args, md.dotted);
                        // Issue #2018: rest param → (list remaining...) in subst
                        // so clone_macro_body substitutes free rest uses.
                        // Issue #3817: checkpoint before rest add_*/stamp
                        // so production NULL-clone can truncate orphans
                        // ExpandCheckpointGuard cannot see. Soft/Off
                        // historical half-write unchanged.
                        std::size_t rest_spine_ckpt = 0;
                        bool rest_spine_pending = false;
                        if (md.dotted && !md.params.empty()) {
                            rest_spine_ckpt = flat.size();
                            rest_spine_pending = true;
                            const std::size_t regular_count = md.params.size() - 1;
                            std::vector<aura::ast::NodeId> remaining;
                            for (std::size_t ai = regular_count + 1; ai < call_args.size(); ++ai)
                                remaining.push_back(call_args[ai]);
                            auto list_var = flat.add_variable(pool.intern("list"));
                            auto list_call = flat.add_call(list_var, remaining);
                            subst[md.params.back()] = list_call;
                            // Issue #2239: focused rest-list hygiene
                            // stamp — apply kMacroExpansion +
                            // provenance + schema_cache copy from the
                            // source rest binding (macro body in the
                            // source flat) to every node in the freshly
                            // allocated `(list remaining...)` spine.
                            // Without this, multi-pass macro_expand_all
                            // can re-introduce free uses of rest names
                            // without restamping the new list_call.
                            stamp_rest_param_hygiene(flat, *md.src_flat, md.body_id, list_call);
                        }
                        // Clone macro body with substitution
                        std::unordered_map<std::string, std::string,
                                           aura::core::TransparentStringHash, std::equal_to<>>
                            rename_map;
                        auto expanded = clone_macro_body(
                            flat, pool, *md.src_flat, *md.src_pool, md.body_id, &subst, &rename_map,
                            /*cloned_marker=*/aura::ast::SyntaxMarker::MacroIntroduced,
                            rest_spine_pending ? rest_spine_ckpt : static_cast<std::size_t>(-1),
                            stdlib_module);
                        if (expanded == NULL_NODE) {
                            if (rest_spine_pending && production_surface)
                                flat.truncate_to(rest_spine_ckpt);
                        } else if (id == root) {
                            new_root = expanded;
                            expanded_any = true;
                        } else {
                            // Issue #3508: splice non-root expansions into
                            // the live tree (same face as expand_inner_macros).
                            // Without a splice the clone is a MacroIntroduced
                            // orphan and the source Call stays in the tree.
                            // Issue #4687: the slot is the LIVE node that
                            // lists the Call, not blindly parent_of(id) — a
                            // shared subst Call keeps the CALLER's reverse
                            // edge (#4309), and that caller may already be
                            // spliced away. set_child(parent_of) then wrote
                            // the dead caller slot, cleared the Call's live
                            // reverse edge, and the next pass skipped it
                            // (parent_of == NULL) while returning success.
                            // The #3508 skip below cannot see that shape:
                            // the preserved caller edge keeps parent_of
                            // non-NULL, so the dead Call is visited every
                            // pass. Only a LIVE-slot splice is progress —
                            // counting an orphan clone as progress would
                            // hit hygiene-pass-limit and (production)
                            // restore the checkpoint over a good expand.
                            if (splice_expansion_into_live_slot(flat, new_root, id, expanded,
                                                                &live_slot_cache))
                                expanded_any = true;
                        }
                    }
                }
            }
        }
        if (!expanded_any) {
            // Issue #3062: earlier passes expanded, this pass could not
            // (depth ceiling in clone_macro_body) — refuse the residual
            // half-tree under production. NameMapCheckpoint already
            // rolled the failed clone.
            // Issue #3651: the deny codes are wider than depth-limit —
            // gensym-ceiling / steal-abort / capability-deny in a later
            // pass leave the same vacuous half-tree (pass-0 payload
            // spliced, later pass refused). Production refuses the
            // residual half-tree for every inner expand deny code via
            // inner_expand_production_limit_deny() (depth/pass/steal/
            // cap/gensym); the pass-limit loop-end restore below stays
            // the #3062 belt and is untouched.
            if (production_surface && any_expand && inner_expand_production_limit_deny_all()) {
                expand_ckpt.try_restore();
                return original_root;
            }
            if (any_expand)
                restamp_after_expand(flat);
            return root;
        }
        any_expand = true;
        root = new_root;
    }
    // Issue #121 / #3029 / #3062: pass limit with macros still in the tree.
    // Stable Agent reason + refuse partial write (checkpoint restore when
    // one exists; production always returns original_root even without).
    // Issue #3304: refactored from direct store to the public API.
    note_hygiene_last_limit_reason(kHygieneLimitReasonPassLimit);
    if (root != NULL_NODE) {
        std::println(std::cerr,
                     "warning: macro_expand_all hit pass limit ({}); "
                     "hygiene-pass-limit (half-expand refused when checkpointed)",
                     max_passes);
    }
    if (production_surface || aura_evaluator_mutation_boundary_depth() > 0) {
        expand_ckpt.try_restore();
        return original_root;
    }
    // Issue #2019: restamp after multi-pass expand (pass-limit exit).
    // Soft/Off only — production refused the partial write above.
    if (any_expand)
        restamp_after_expand(flat);
    return root;
}
} // namespace aura::compiler::macro_exp
