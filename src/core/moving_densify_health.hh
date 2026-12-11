// moving_densify_health.hh — Issue #2619: Agent-visible Moving densify health.
//
// Pairs with #2596 (AURA_MOVING_UNTRACKED=hard under production). Runtime
// hard-abort lives in arena.ixx; this surface answers:
//   "is Moving densify safe to rely on for the next mutate batch?"
//
// Zero cost when Moving off / no densify (last-window defaults = healthy;
// publish is atomic stores only after densify work). Soft/sandbox remains
// observe-only unless production-hard (#2596 pref) is active.
//
// Soft throttle: agent_throttle_for_moving_densify mirrors mailbox
// starvation throttle (#2551) so orch can refuse new mutate without
// waiting for Phase 5 hard abort.

#ifndef AURA_CORE_MOVING_DENSIFY_HEALTH_HH
#define AURA_CORE_MOVING_DENSIFY_HEALTH_HH

#include "core/runtime_config.hh"
#include "core/arena_auto_policy_stats.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace aura::core::moving_densify_health {

inline constexpr int kMovingDensifyHealthIssue = 2619;
// Lineage: #2596 production hard, #2495 untracked incomplete-remap fail-closed.
inline constexpr int kMovingUntrackedHardIssue = 2596;
inline constexpr int kMovingDensifyFailClosedIssue = 2495;
// Issue #3123: production auto-arm + sticky-clear reason on this surface.
inline constexpr int kProductionAutoArmMovingIssue = 3123;
// Issue #3200: production pin/EnvFrame Soft-gate arms sticky densify-off.
// Issue #5151: it does not arm the agent throttle. Nothing moved.
inline constexpr int kMovingPinGuardSoftGateIssue = 3200;
// Issue #4019: Soft live_compact gen/remapped_pins ≠ Moving window green.
// Agent admit uses Moving publish + window_would_allow_mutate only.
inline constexpr int kSoftNotMovingWindowGreenIssue = 4019;

// ── Last densify window (Soft / no densify → healthy defaults) ──
inline std::atomic<std::uint64_t> g_last_objects_moved{0};
inline std::atomic<std::uint64_t> g_last_untracked_kept{0};
inline std::atomic<std::uint8_t> g_last_pin_contract_held{1};
inline std::atomic<std::uint8_t> g_last_moving_incomplete_remap{0};
// Issue #5907: the CLI std::thread backend runs multiple closure bodies on
// native threads. A Moving densify window is published process-wide, so one
// fiber's apply can observe another fiber's rebind mid-window and leave it
// red; every later apply is then fail-closed forever. Once this backend
// spawns its first fiber, Moving compact is not safe to rely on. The flag is
// process-wide and sticky (Moving is a performance path, not semantics).
inline std::atomic<std::uint8_t> g_cli_thread_fiber_force_no_moving{0};
inline std::atomic<std::uint64_t> g_last_root_remap_fail_total{0};
inline std::atomic<std::uint8_t> g_last_had_moving_densify{0};
inline std::atomic<std::uint64_t> g_last_window_seq{0};
// Issue #4006: full window-atomic consults in apply densify-stale refuse
// (not the seq-match skip). Test observability; no query key.
inline std::atomic<std::uint64_t> g_apply_densify_window_consult_total{0};

// Issue #2775: last-window snapshot of external roots registered via
// ASTArena::register_external_root_for_densify(void*) / batch span that
// were consumed by the most recent Moving densify (regardless of whether
// Moving succeeded, hard-failed, or completed quietly). Per-window
// (last-call semantics #2376); Agent dashboards observe via
// snapshot().external_roots_prep_registered_last. zero = no caller
// registered external roots before that Moving window.
inline std::atomic<std::uint64_t> g_last_external_roots_prep_registered{0};

// Soft orch throttle (1 = refuse new mutate until healthy densify).
inline std::atomic<std::uint8_t> g_agent_throttle_for_moving_densify{0};
inline std::atomic<std::uint64_t> g_agent_throttle_moving_densify_set_total{0};
inline std::atomic<std::uint64_t> g_agent_throttle_moving_densify_clear_total{0};

// Issue #3123: production auto-arm + last sticky-clear reason (Agent).
inline std::atomic<std::uint64_t> g_production_auto_arm_moving_total{0};
inline std::atomic<std::uint8_t> g_last_auto_arm_fired{0};
inline std::atomic<std::uint8_t> g_sticky_last_clear_reason{0};
// Issue #3200: production pack + pins/EnvFrame blocked Moving.
inline std::atomic<std::uint64_t> g_production_pin_guard_soft_gate_total{0};
inline std::atomic<std::uint8_t> g_last_pin_guard_soft_gate{0};
// Issue #3370: production auto-arm attempted live_compact(Moving) but
// no Evaluator known-roots hook was bound. Single-inventory policy —
// refuse to relocate objects the Evaluator still holds in unregistered
// void** slots. Soft fallback path (mark-only) instead of Moving.
inline std::atomic<std::uint64_t> g_production_auto_arm_no_hook_fallback_total{0};
inline std::atomic<std::uint8_t> g_last_auto_arm_no_hook_fallback{0};
// Issue #3404: production auto-arm Moving actually relocated (real
// success). Distinct from `note_production_auto_arm` (which fires on
// every auto-arm attempt) and from `note_production_auto_arm_no_hook_
// fallback` (Soft fallback when no hook is bound). Agent dashboards
// MUST NOT sum the soft-fallback counters into success — the success
// rate is `auto_arm_moving_success / auto_arm_moving_attempted`. The
// `auto_alloc_trigger_count` (arena.ixx) is now gated on this success
// counter via the `real_reclaim` flag — Soft fallback paths no longer
// bump the trigger.
inline std::atomic<std::uint64_t> g_production_auto_arm_moving_success_total{0};
inline std::atomic<std::uint8_t> g_last_auto_arm_moving_success{0};

inline void note_production_auto_arm() noexcept {
    g_production_auto_arm_moving_total.fetch_add(1, std::memory_order_relaxed);
    g_last_auto_arm_fired.store(1, std::memory_order_relaxed);
}

// Issue #3404 AC1 / AC3: bump the success counter when Moving
// actually relocated (objects_moved > 0 || bytes_reclaimed > 0).
// Soft fallback paths (no hook / pin / soft-gated) do NOT call this —
// they call `note_production_auto_arm_no_hook_fallback` instead.
// Agent dashboards distinguish `auto_arm_moving_success_total` vs
// `auto_arm_no_hook_fallback_total` + `pin_guard_soft_gate_total`:
// the success rate is computed from the first; the fallback counters
// are surfaced separately so Agents cannot accidentally sum them into
// success.
inline void note_production_auto_arm_moving_success() noexcept {
    g_production_auto_arm_moving_success_total.fetch_add(1, std::memory_order_relaxed);
    g_last_auto_arm_moving_success.store(1, std::memory_order_relaxed);
}

// Issue #3370: separate counter for the Soft-fallback path when the
// owning Evaluator hasn't bound a known-roots hook yet (e.g. before
// Phase-5 recover runs, or in test/host-thread paths). Agent dashboards
// distinguish this from the pin/guard sticky path (#3200) and the
// successful auto-arm path.
inline void note_production_auto_arm_no_hook_fallback() noexcept {
    g_production_auto_arm_no_hook_fallback_total.fetch_add(1, std::memory_order_relaxed);
    g_last_auto_arm_no_hook_fallback.store(1, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t production_auto_arm_no_hook_fallback_total() noexcept {
    return g_production_auto_arm_no_hook_fallback_total.load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool last_auto_arm_no_hook_fallback() noexcept {
    return g_last_auto_arm_no_hook_fallback.load(std::memory_order_relaxed) != 0;
}

inline void note_sticky_last_clear_reason(std::uint8_t reason) noexcept {
    g_sticky_last_clear_reason.store(reason, std::memory_order_release);
}

inline void note_production_pin_guard_soft_gate() noexcept {
    g_production_pin_guard_soft_gate_total.fetch_add(1, std::memory_order_relaxed);
    g_last_pin_guard_soft_gate.store(1, std::memory_order_relaxed);
}

inline void note_agent_throttle_for_moving_densify() noexcept {
    const auto prev = g_agent_throttle_for_moving_densify.exchange(1, std::memory_order_relaxed);
    if (prev == 0)
        g_agent_throttle_moving_densify_set_total.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t production_pin_guard_soft_gate_total() noexcept {
    return g_production_pin_guard_soft_gate_total.load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool last_pin_guard_soft_gate() noexcept {
    return g_last_pin_guard_soft_gate.load(std::memory_order_relaxed) != 0;
}

[[nodiscard]] inline std::uint64_t production_auto_arm_moving_total() noexcept {
    return g_production_auto_arm_moving_total.load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool last_auto_arm_fired() noexcept {
    return g_last_auto_arm_fired.load(std::memory_order_relaxed) != 0;
}

[[nodiscard]] inline std::uint8_t sticky_last_clear_reason() noexcept {
    return g_sticky_last_clear_reason.load(std::memory_order_acquire);
}

// Force-reason codes for Agents (stable ints).
inline constexpr std::int64_t kForceNone = 0;
inline constexpr std::int64_t kForceUntrackedIncomplete = 1;
inline constexpr std::int64_t kForcePin = 2;
inline constexpr std::int64_t kForceRootRemap = 3;

struct MovingDensifyHealthSnapshot {
    bool production_hard_active = false;
    bool moving_compact_enabled = false;
    bool had_moving_densify = false;
    bool pin_contract_held = true;
    bool moving_incomplete_remap = false;
    std::uint64_t objects_moved = 0;
    std::uint64_t untracked_kept = 0;
    std::uint64_t root_remap_fail_total = 0;
    std::uint64_t untracked_external_roots_total = 0;
    // Issue #2775: external roots registered by callers via
    // ASTArena::register_external_root_for_densify that were consumed by
    // the last Moving densify. Observability only — does not gate any
    // success / fail predicate; lets Agents verify caller compliance
    // with "register all external roots before Moving" contract.
    std::uint64_t external_roots_prep_registered_last = 0;
    std::uint64_t objects_moved_total = 0;
    std::uint64_t moving_blocked_precondition_total = 0;
    std::uint64_t window_seq = 0;
    bool would_allow_mutate = true;
    std::int64_t force_reason_code = kForceNone;
    bool agent_throttle = false;
    // Issue #3123: auto-arm fired + last sticky-clear reason.
    bool last_auto_arm_fired = false;
    std::uint64_t production_auto_arm_total = 0;
    std::uint8_t sticky_last_clear_reason = 0;
    // Issue #3200: last production pin/EnvFrame Soft-gate.
    bool last_pin_guard_soft_gate = false;
    std::uint64_t production_pin_guard_soft_gate_total = 0;
};

// Production-hard active when #2596 pref is hard (1). Soft/sandbox
// leaves pref at -1 (observe-only) unless operator sets env=hard.
[[nodiscard]] inline bool production_hard_active() noexcept {
    return aura::ast::g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed) > 0;
}

// Env / pref for Moving compact on (arena.ixx also has moving_compact_enabled;
// we duplicate a soft probe via env to avoid module import from this header).
[[nodiscard]] inline bool moving_compact_enabled_probe() noexcept {
    if (g_cli_thread_fiber_force_no_moving.load(std::memory_order_relaxed) != 0)
        return false;
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_ARENA_MOVING_COMPACT);
    if (e != nullptr) {
        if (e[0] == '0')
            return false;
        if (e[0] == '1')
            return true;
    }
    return true; // #2256 production default ON
}

// Window is safe for next mutate when: no densify, or densify held pin +
// no incomplete remap + no untracked kept + no root-remap fails.
// Issue #4019: this predicate is Moving-publish only. Soft live_compact
// gen / remapped_pins / Soft recycle counters must never be joined as
// "Moving green" — Agents use query key moving-window-green (mirrors this).
[[nodiscard]] inline bool window_would_allow_mutate(bool had_densify, bool pin_held,
                                                    bool incomplete, std::uint64_t untracked_kept,
                                                    std::uint64_t root_fail) noexcept {
    if (!had_densify)
        return true; // vacuous healthy (AC4)
    return pin_held && !incomplete && untracked_kept == 0 && root_fail == 0;
}

// Issue #4928: a Moving attempt whose relocation was REFUSED before it
// touched anything (#4288 / #3857 temp-canary or #2971 precondition soft
// gate: objects_moved == 0, no root-remap fail) publishes a red window —
// that is right for the mutate admit (would_allow_mutate stays false,
// #4288). Issue #5151: the pre-relocate gates also set the incomplete bit
// and an untracked count without moving; that is the same refuse, not a
// stale heap, and it must not arm the agent throttle. It is NOT
// evidence of a stale reference: the heap layout is exactly the previous
// window's. The apply-side densify-stale refuse (#3421 / #3648) used to read
// that red window as "references may be stale" and refused every closure
// apply until the next green window, so a mutate inside a running closure
// (temp canaries live → Moving always soft-gated) made every later lambda
// return void. Such a publish records its seq here; the apply arms skip the
// window refuse only while this exact window is current AND the window it
// replaced was not itself apply-red (a refused attempt never clears an
// earlier real stale window). LCP + remap tombstone checks still run.
// Test injectors that store the g_last_* atomics directly bump the seq and
// therefore never match.
inline constexpr int kRelocateRefusedNoStaleIssue = 4928;
inline std::atomic<std::uint64_t> g_last_relocate_refused_clean_seq{~std::uint64_t{0}};

[[nodiscard]] inline bool window_relocate_refused_clean() noexcept {
    return g_last_relocate_refused_clean_seq.load(std::memory_order_relaxed) ==
           g_last_window_seq.load(std::memory_order_relaxed);
}

// Apply-side view: red window that is not a clean refused-relocation window.
[[nodiscard]] inline bool window_apply_red() noexcept {
    if (window_would_allow_mutate(g_last_had_moving_densify.load(std::memory_order_relaxed) != 0,
                                  g_last_pin_contract_held.load(std::memory_order_relaxed) != 0,
                                  g_last_moving_incomplete_remap.load(std::memory_order_relaxed) !=
                                      0,
                                  g_last_untracked_kept.load(std::memory_order_relaxed),
                                  g_last_root_remap_fail_total.load(std::memory_order_relaxed)))
        return false;
    return !window_relocate_refused_clean();
}

// Issue #3421 soak: did the last publish actually move objects? Helper so
// the apply arms can refuse a densify-old publish under an LCP deny without
// reading g_last_objects_moved directly (#3848 AC5 pins objects_moved-keyed
// early returns out of the arm bodies — this ADDS a refuse, it never skips
// one for moved==0).
[[nodiscard]] inline bool last_publish_moved_objects() noexcept {
    return g_last_objects_moved.load(std::memory_order_relaxed) > 0;
}

// Issue #2682: single unified Moving success predicate (AC1-AC4).
//   success_moving ⇔
//     !moving_blocked_precondition
//     ∧ pin_contract_held
//     ∧ root_remap_stable_ref_fail_total == 0
//     ∧ root_remap_closure_capture_fail_total == 0
//     ∧ untracked_kept_count == 0   // when objects_moved > 0
// Used by Phase-5 outermost exit, AdaptiveCompactResult consumers, and
// Agent health surface. Replaces the scattered local-variable checks
// that previously lived inline in evaluator_mutation_boundary.cpp.
[[nodiscard]] inline bool
compute_moving_unified_success(bool moving_blocked_precondition, bool pin_contract_held,
                               std::uint64_t root_remap_stable_ref_fail_total,
                               std::uint64_t root_remap_closure_capture_fail_total,
                               std::uint64_t objects_moved,
                               std::uint64_t untracked_kept_count) noexcept {
    if (moving_blocked_precondition)
        return false;
    if (!pin_contract_held)
        return false;
    if (root_remap_stable_ref_fail_total > 0)
        return false;
    if (root_remap_closure_capture_fail_total > 0)
        return false;
    if (objects_moved > 0 && untracked_kept_count > 0)
        return false;
    return true;
}

[[nodiscard]] inline std::int64_t compute_force_reason(bool pin_held, bool incomplete,
                                                       std::uint64_t untracked_kept,
                                                       std::uint64_t root_fail) noexcept {
    if (incomplete || untracked_kept > 0)
        return kForceUntrackedIncomplete;
    if (!pin_held)
        return kForcePin;
    if (root_fail > 0)
        return kForceRootRemap;
    return kForceNone;
}

// Publish last densify window + soft throttle under production-hard.
// Called from Phase 5 / compact_all_moving_pinned / test inject.
// Soft/sandbox: still publish last-window (observe) but only set throttle
// when production_hard_active (AC3).
inline void publish_last_moving_densify_window(
    bool had_moving_densify, bool pin_contract_held, bool moving_incomplete_remap,
    std::uint64_t objects_moved, std::uint64_t untracked_kept, std::uint64_t root_remap_fail_total,
    std::uint64_t external_roots_prep_registered_cleared = 0,
    bool relocate_refused_no_move = false) noexcept {
    // Issue #4928: sample the apply view of the window being replaced.
    const bool prev_apply_red = window_apply_red();
    g_last_had_moving_densify.store(had_moving_densify ? 1 : 0, std::memory_order_relaxed);
    g_last_pin_contract_held.store(pin_contract_held ? 1 : 0, std::memory_order_relaxed);
    g_last_moving_incomplete_remap.store(moving_incomplete_remap ? 1 : 0,
                                         std::memory_order_relaxed);
    g_last_objects_moved.store(objects_moved, std::memory_order_relaxed);
    g_last_untracked_kept.store(untracked_kept, std::memory_order_relaxed);
    g_last_root_remap_fail_total.store(root_remap_fail_total, std::memory_order_relaxed);
    // Issue #2775: publish last-window external-root prep-register count.
    // Optional additive arg (default 0) preserves existing callers; new
    // Phase-5 caller passes LiveCompactResult::external_roots_prep_
    // registered_cleared so Agent dashboards see caller compliance.
    g_last_external_roots_prep_registered.store(external_roots_prep_registered_cleared,
                                                std::memory_order_relaxed);
    const auto seq = g_last_window_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    // Issue #5151: a pre-relocate refuse (unpinned intermediate, pre-densify
    // untracked, pin/EnvFrame soft-gate) sets moving_incomplete_remap and may
    // report untracked roots even though objects_moved stays 0. Nothing was
    // relocated, so the heap is the previous window's. That publish must not
    // arm the agent throttle or look apply-stale. A real move never qualifies.
    // A previous apply-red window stays red (!prev_apply_red).
    const bool refused_clean = relocate_refused_no_move && !prev_apply_red && objects_moved == 0 &&
                               root_remap_fail_total == 0;
    if (refused_clean)
        g_last_relocate_refused_clean_seq.store(seq, std::memory_order_relaxed);

    const bool allow =
        window_would_allow_mutate(had_moving_densify, pin_contract_held, moving_incomplete_remap,
                                  untracked_kept, root_remap_fail_total);
    // Soft throttle only under production-hard (#2596). Soft/sandbox observe-only.
    // Issue #4928: a clean refused relocation neither sets nor clears the
    // throttle. Setting it locked every later mutate out (#4067 recover
    // retries the same soft gate while the caller's closure is still on the
    // stack, so it never clears) although the heap is exactly the previous
    // window's; it still cannot vacuous-clear (#4288: would_allow stays false).
    if (refused_clean) {
        // leave g_agent_throttle_for_moving_densify as the previous window left it
    } else if (production_hard_active() && had_moving_densify && !allow) {
        const auto prev =
            g_agent_throttle_for_moving_densify.exchange(1, std::memory_order_relaxed);
        if (prev == 0)
            g_agent_throttle_moving_densify_set_total.fetch_add(1, std::memory_order_relaxed);
    } else if (allow) {
        const auto prev =
            g_agent_throttle_for_moving_densify.exchange(0, std::memory_order_relaxed);
        if (prev != 0)
            g_agent_throttle_moving_densify_clear_total.fetch_add(1, std::memory_order_relaxed);
    }
}

inline void clear_agent_throttle_for_moving_densify() noexcept {
    const auto prev = g_agent_throttle_for_moving_densify.exchange(0, std::memory_order_relaxed);
    if (prev != 0)
        g_agent_throttle_moving_densify_clear_total.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline bool agent_throttle_for_moving_densify() noexcept {
    return g_agent_throttle_for_moving_densify.load(std::memory_order_relaxed) != 0;
}

// Test-only: reset last window to vacuous healthy.
inline void reset_moving_densify_health_for_test() noexcept {
    g_last_objects_moved.store(0, std::memory_order_relaxed);
    g_last_untracked_kept.store(0, std::memory_order_relaxed);
    g_last_pin_contract_held.store(1, std::memory_order_relaxed);
    g_last_moving_incomplete_remap.store(0, std::memory_order_relaxed);
    g_last_root_remap_fail_total.store(0, std::memory_order_relaxed);
    g_last_had_moving_densify.store(0, std::memory_order_relaxed);
    // Issue #4006: advance seq so apply TLS skip cannot keep a pre-reset
    // quiet sample. Do not store 0 — that would match a leftover seq=0 hit.
    g_last_window_seq.fetch_add(1, std::memory_order_relaxed);
    g_apply_densify_window_consult_total.store(0, std::memory_order_relaxed);
    g_agent_throttle_for_moving_densify.store(0, std::memory_order_relaxed);
    g_last_external_roots_prep_registered.store(0, std::memory_order_relaxed);
    g_production_auto_arm_moving_total.store(0, std::memory_order_relaxed);
    g_last_auto_arm_fired.store(0, std::memory_order_relaxed);
    g_sticky_last_clear_reason.store(0, std::memory_order_relaxed);
    g_production_pin_guard_soft_gate_total.store(0, std::memory_order_relaxed);
    g_last_pin_guard_soft_gate.store(0, std::memory_order_relaxed);
}

// Pure snapshot for query / orch (no side effects).
// Process totals are loaded via function pointers / extern atomics set by
// callers that include arena.ixx — or pass 0 and let query fill from arena.
struct ProcessTotals {
    std::uint64_t untracked_external_roots_total = 0;
    std::uint64_t objects_moved_total = 0;
    std::uint64_t moving_blocked_precondition_total = 0;
};

[[nodiscard]] inline MovingDensifyHealthSnapshot
snapshot(const ProcessTotals& totals = {}) noexcept {
    MovingDensifyHealthSnapshot s;
    s.production_hard_active = production_hard_active();
    s.moving_compact_enabled = moving_compact_enabled_probe();
    s.had_moving_densify = g_last_had_moving_densify.load(std::memory_order_relaxed) != 0;
    s.pin_contract_held = g_last_pin_contract_held.load(std::memory_order_relaxed) != 0;
    s.moving_incomplete_remap = g_last_moving_incomplete_remap.load(std::memory_order_relaxed) != 0;
    s.objects_moved = g_last_objects_moved.load(std::memory_order_relaxed);
    s.untracked_kept = g_last_untracked_kept.load(std::memory_order_relaxed);
    s.root_remap_fail_total = g_last_root_remap_fail_total.load(std::memory_order_relaxed);
    s.untracked_external_roots_total = totals.untracked_external_roots_total;
    s.objects_moved_total = totals.objects_moved_total;
    s.moving_blocked_precondition_total = totals.moving_blocked_precondition_total;
    s.window_seq = g_last_window_seq.load(std::memory_order_relaxed);
    // Issue #2775: surface the last-window prep-register count to Agent
    // dashboards. Pure observability — does not gate would_allow_mutate.
    s.external_roots_prep_registered_last =
        g_last_external_roots_prep_registered.load(std::memory_order_relaxed);
    s.would_allow_mutate = window_would_allow_mutate(s.had_moving_densify, s.pin_contract_held,
                                                     s.moving_incomplete_remap, s.untracked_kept,
                                                     s.root_remap_fail_total);
    s.force_reason_code = s.would_allow_mutate
                              ? kForceNone
                              : compute_force_reason(s.pin_contract_held, s.moving_incomplete_remap,
                                                     s.untracked_kept, s.root_remap_fail_total);
    s.agent_throttle = agent_throttle_for_moving_densify();
    s.last_auto_arm_fired = last_auto_arm_fired();
    s.production_auto_arm_total = production_auto_arm_moving_total();
    s.sticky_last_clear_reason = g_sticky_last_clear_reason.load(std::memory_order_acquire);
    s.last_pin_guard_soft_gate = last_pin_guard_soft_gate();
    s.production_pin_guard_soft_gate_total = production_pin_guard_soft_gate_total();
    return s;
}

inline std::atomic<std::uint64_t> g_moving_densify_health_wired{1};

[[nodiscard]] inline std::uint64_t moving_densify_health_wired() noexcept {
    return g_moving_densify_health_wired.load(std::memory_order_acquire);
}

// Issue #4006: seq-match skip on apply densify-stale refuse. Stamp only
// (consult counter lives next to g_last_window_seq; no query key).
inline constexpr int kApplyDensifyWindowSeqSkipIssue = 4006;

} // namespace aura::core::moving_densify_health

#endif // AURA_CORE_MOVING_DENSIFY_HEALTH_HH
