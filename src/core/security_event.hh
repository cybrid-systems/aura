// Issue #2075 / #2054 — shared SecurityEvent schema for unified audit surface.
//
// Before #2075: three in-memory audit rings existed (effect 128,
// isolation 128, mutation 64) with different schemas. Agents had no
// single query primitive to ask "what was the last deny and why?"
// across all three rings. The mutation WAL was also opt-in.
//
// #2075 introduces a shared SecurityEvent type + an append_security_event
// helper that deny paths (effect / isolation / invariant) call into.
// The shared schema is also what query:security-audit-trail reads back.
//
// #2054 extends the surface to success+deny correlation:
//   - EffectAllow kind + denied=false on allow paths
//   - fiber_id for multi-fiber filter
//   - per-event seq for :since-seq filtering
//   - check_and_record_effect always emits (allow and deny) and feeds
//     TypedMutationAudit so rings stay correlated by mutation_id
//   - query:security-audit joins security / mutation / typed trails
//
// #2388: CapabilityRegistry::record_audit and
// WorkspaceIsolationPolicy::record_audit dual-write into this ring + the
// optional SecurityEvent WAL (emit_security_event_durable). Private 128-
// slot rings remain for fine-grained local scrape; under deny storms the
// durable join key is SecurityEvent (ring 1024 + WAL). Evaluator must not
// append a second SE for the same check (AC2 single IsolationDeny).
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

// Issue #2388: no include of capability_model / workspace_isolation here —
// those headers dual-write into this surface; keeping this file leaf-level
// avoids include cycles.

namespace aura::core::security_event {

// Issue #2075 / #2054: unified event kind for the audit surface.
// Extensible — invariant failures, macro hygiene, effect allow, etc.
enum class SecurityEventKind : std::uint8_t {
    EffectDeny = 0,
    IsolationDeny = 1,
    InvariantFail = 2,
    MacroHygiene = 3,
    EffectAllow = 4, // #2054: correlated success path
    // Issue #2237: agent-driven MacroIntroduced rollback under
    // Strict sandbox. Emitted from mutate:rollback-macro-introduced
    // when `g_macro_expand_sandbox_strict` is set (sandbox-strict
    // mode). kind=5 keeps the audit class distinguishable from the
    // existing hygiene class (MacroHygiene=3) so AI agents can
    // grep for "rollback under strict" specifically without
    // matching other hygiene violations. Cross-links #2225 WAL
    // (durable side-car append when WAL enabled) + #2176
    // unstamp C-linkage (existing counter bumped alongside).
    MacroHygieneRollbackOnStrict = 5,
    // Issue #3630: undeclared multi-tenant autodetect arm — posture
    // observation (denied=false; reason "undeclared-multi-tenant-armed",
    // one per process at first detection). Appended (never renumber).
    PostureObserve = 6,
};

// Issue #2054 stamp (schema key on query:security-audit / stats).
inline constexpr int kSecurityAuditUnifyIssue = 2054;
// Issue #2156: isolation-deny SecurityEvent.mutation_id is Mutation epoch
// (or non-zero audit mid), never a tenant id.
inline constexpr int kIsolationAuditMidIssue = 2156;
// Issue #2388: Capability + Isolation private audit rings dual-write into
// SecurityEvent ring + WAL (durable forensic trail under wrap).
inline constexpr int kSecurityAuditFoldIssue = 2388;

// Issue #2075 / #2054: shared SecurityEvent record. Fixed-size, no allocation.
// check_and_record_effect always appends (allow + deny); isolation deny
// and invariant paths also append. query:security-audit reads back with
// tenant / fiber / since-seq / mutation-id filters.
struct SecurityEvent {
    SecurityEventKind kind = SecurityEventKind::EffectDeny;
    std::uint64_t seq = 0; // ring seq at append (stable filter key)
    std::uint64_t tenant_id = 0;
    std::uint64_t mutation_id = 0; // caller's mutation_id / provenance
    std::uint64_t epoch = 0;       // Mutation epoch at emit (#2149; was Bridge)
    std::int64_t fiber_id = 0;     // #2054: multi-fiber filter
    std::uint16_t effect_bits = 0;
    bool denied = true;
    char op[40]{};      // NUL-terminated op name (e.g. "mutate")
    char reason[256]{}; // NUL-terminated reason / error class
};

// Issue #2075: ring size for the unified trail. Same as the existing
// mutation ring (64) so the shared surface doesn't blow up memory.
// Replay path uses the existing mutation_audit_wal for persistence.
//
// Issue #2225: ring expanded from 64 to 1024 so a deny storm under
// multi-tenant / Strict can't wrap mid-history. Memory cost:
// 1024 * sizeof(SecurityEvent) ≈ 1024 * (1+8*6+2+1+40+64 padded)
// ≈ 144 KiB process-wide. Within the audit surface budget.
// AURA_SECURITY_EVENT_RING overrides the default (must be power-of-2
// for fast seq%size mask; rejected silently if not).
constexpr std::size_t kSecurityEventRingSize = 1024;

// Issue #4766: sanity ceiling for a SecurityEvent seq that a durable WAL
// replay may adopt as the live ring head. A live ring bumps `seq` once per
// appended event, so reaching 2^40 (~1.1e12) appends is far beyond any
// deployment's lifetime at any audit rate. A larger value cannot have been
// produced by this process's ring: it is a foreign / corrupt archived seq
// (byte-shifted record, poisoned segment from an older build). Adopting one
// as `ring.seq` made every O(head) ring drain spin (#4766: a 7.3e17 head
// hung test_security_capability_batch), and every later append re-persisted
// it, so one bad segment kept the poison alive across restarts. Replay must
// renumber such a window instead of trusting its seq.
inline constexpr std::uint64_t kSecurityEventSeqSanityCeiling = 1ull << 40;

struct SecurityEventRing {
    std::array<SecurityEvent, kSecurityEventRingSize> ring{};
    std::atomic<std::uint64_t> seq{0};
    std::atomic<std::uint64_t> total{0};
    // Issue #2225: monotonic wrap counter — bumps every time the
    // ring overwrites an un-replayed slot. Agents can compute "how
    // many events got lost since ring start" via total - ring.size.
    // Paired with the durable SecurityEventWAL (#2225 Phase B) so
    // forensic replay can recover events that wrapped out of the
    // in-memory window.
    std::atomic<std::uint64_t> ring_wrap_total{0};
};

// Issue #2075 / #2054: thread-safe append. Deny paths set denied=true;
// allow path (#2054) sets denied=false + EffectAllow. Stores op + reason
// (truncated to buffer size, NUL-terminated). No heap allocation.
// Issue #4027: returns the allocated ring seq so persist_security_event
// can stamp WAL rec.seq without a ring read-back (#2225 race).
inline std::uint64_t append_security_event(SecurityEventRing& ring, SecurityEventKind kind,
                                           std::uint64_t tenant_id, std::uint64_t mutation_id,
                                           std::uint64_t epoch, std::uint16_t effect_bits,
                                           std::string_view op, std::string_view reason,
                                           bool denied = true, std::int64_t fiber_id = 0) noexcept {
    const auto s = ring.seq.fetch_add(1, std::memory_order_relaxed);
    auto& slot = ring.ring[s % kSecurityEventRingSize];
    // Issue #2225: bump wrap counter if this seq overwrites a slot
    // that hasn't been replayed into the durable WAL. Cheap O(1)
    // increment, no I/O — the ring_wrap_total counter drives
    // observability and lets Agents reason about forensic loss
    // when WAL is disabled.
    if (s >= kSecurityEventRingSize) {
        ring.ring_wrap_total.fetch_add(1, std::memory_order_relaxed);
    }
    slot.kind = kind;
    slot.seq = s;
    slot.tenant_id = tenant_id;
    slot.mutation_id = mutation_id;
    slot.epoch = epoch;
    slot.fiber_id = fiber_id;
    slot.effect_bits = effect_bits;
    slot.denied = denied;
    if (!op.empty()) {
        const auto n = std::min(op.size(), sizeof(slot.op) - 1);
        std::memcpy(slot.op, op.data(), n);
        slot.op[n] = '\0';
    } else {
        slot.op[0] = '\0';
    }
    if (!reason.empty()) {
        const auto n = std::min(reason.size(), sizeof(slot.reason) - 1);
        std::memcpy(slot.reason, reason.data(), n);
        slot.reason[n] = '\0';
    } else {
        slot.reason[0] = '\0';
    }
    ring.total.fetch_add(1, std::memory_order_relaxed);
    return s;
}

// Issue #2075 / #2054: process-global security event ring. One instance
// per process; all evaluators share it. query:security-audit /
// query:security-audit-trail read from this.
inline SecurityEventRing& g_security_event_ring() noexcept {
    static SecurityEventRing ring;
    return ring;
}

// Test helper: clear ring (not for production hot path).
inline void reset_security_event_ring_for_test() noexcept {
    auto& ring = g_security_event_ring();
    ring.seq.store(0, std::memory_order_relaxed);
    ring.total.store(0, std::memory_order_relaxed);
    ring.ring_wrap_total.store(0, std::memory_order_relaxed);
    for (auto& e : ring.ring)
        e = SecurityEvent{};
}

// Issue #3877: forensic join for a mid. Last matching EffectAllow/Deny
// wins; any SE whose reason is mutation_wal_append_miss forces Deny
// (Agents must not stop at a preceding EffectAllow). Privilege path
// (#3855/#3856) is unchanged — this is an Agent-facing join helper.
inline constexpr int kForensicLastSeWinsIssue = 3877;
inline constexpr std::string_view kMutationWalAppendMissReason = "mutation_wal_append_miss";

enum class ForensicEffectVerdict : std::uint8_t { None = 0, Allow = 1, Deny = 2 };

// Issue #4118: SE WAL / overflow-extended mid join behind the helpers
// below. Declared here; DEFINED in core/security_event_wal.hh (that
// header includes this one — a definition here would be circular, so
// every caller TU must include the WAL header as well). Semantics are
// the query:security-audit durable join (#3498/#3674/#3970): lookup
// window, then scan-all retained segments, then the #3109/#3780
// overflow ring. Ring hits never reach these (zero extra I/O), and
// allow_durable_join=false pins the Soft / WAL-off ring-only contract
// (AC2 — the primitive passes its production/Full hard-face gate).
[[nodiscard]] ForensicEffectVerdict
forensic_effect_verdict_for_mid_full(std::uint64_t mid) noexcept;
[[nodiscard]] bool forensic_mid_has_wal_append_miss_full(std::uint64_t mid) noexcept;

[[nodiscard]] inline ForensicEffectVerdict
forensic_effect_verdict_for_mid(std::uint64_t mid, bool allow_durable_join = true) noexcept {
    auto& ring = g_security_event_ring();
    const auto head = ring.seq.load(std::memory_order_acquire);
    const auto max_i =
        head < kSecurityEventRingSize ? head : static_cast<std::uint64_t>(kSecurityEventRingSize);
    ForensicEffectVerdict last = ForensicEffectVerdict::None;
    bool found = false;
    for (std::uint64_t i = 0; i < max_i; ++i) {
        const auto& e = ring.ring[(head - 1 - i) % kSecurityEventRingSize];
        if (e.mutation_id != mid)
            continue;
        found = true;
        if (std::string_view(e.reason) == kMutationWalAppendMissReason)
            return ForensicEffectVerdict::Deny;
        if (last != ForensicEffectVerdict::None)
            continue; // already captured last matching SE; keep scanning for miss
        if (e.kind == SecurityEventKind::EffectDeny || e.denied)
            last = ForensicEffectVerdict::Deny;
        else if (e.kind == SecurityEventKind::EffectAllow)
            last = ForensicEffectVerdict::Allow;
    }
    // Issue #4118: ring has no row for mid but the SE WAL (or the
    // overflow ring) still does — join it instead of reporting the wrap
    // lie (verdict None after ring_wrap_total advances).
    if (!found && allow_durable_join)
        return forensic_effect_verdict_for_mid_full(mid);
    return last;
}

[[nodiscard]] inline bool
forensic_mid_has_wal_append_miss(std::uint64_t mid, bool allow_durable_join = true) noexcept {
    auto& ring = g_security_event_ring();
    const auto head = ring.seq.load(std::memory_order_acquire);
    const auto max_i =
        head < kSecurityEventRingSize ? head : static_cast<std::uint64_t>(kSecurityEventRingSize);
    bool found = false;
    for (std::uint64_t i = 0; i < max_i; ++i) {
        const auto& e = ring.ring[(head - 1 - i) % kSecurityEventRingSize];
        if (e.mutation_id != mid)
            continue;
        found = true;
        if (std::string_view(e.reason) == kMutationWalAppendMissReason)
            return true;
    }
    // Issue #4118: same ring-miss → WAL/overflow join as the verdict
    // helper above.
    if (!found && allow_durable_join)
        return forensic_mid_has_wal_append_miss_full(mid);
    return false;
}

} // namespace aura::core::security_event
