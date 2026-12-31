// evaluator_security.cpp — Issue #676/#1565/#1566/#1567 security + audit WAL.
module;
#include "core/scale_constants.hh"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include "security_capabilities.h"
#include "compiler/package_caps.hh" // #5700: package ∩ grant names and mask
#include "tenant_host_path.hh"      // #3802 tenant FS path-prefix
#include "tenant_exec_fs_jail.hh"   // #4413 landlock + stat emulation
#include "security_defaults.hh"     // #2076/#2053 production defaults (header-inline)
#include "typed_mutation_audit.h"
#include "core/agent_security.hh"
#include "core/capability_model.hh"
#include "core/resource_quota.hh" // #2384: host provenance_mutation_id for require_effect
#include "core/sandbox.hh"
#include "core/workspace_epoch.hh"
#include "core/workspace_isolation.hh"
#include "core/mutation_audit_wal.hh"
#include "core/provenance_tracker.hh"
#include "core/security_event.hh"     // #2075: shared SecurityEvent surface
#include "core/security_event_wal.hh" // #2225: durable SecurityEvent side-car WAL
#include "core/request_arena.hh"      // #5714: promote arena values on workspace publish
#include "observability_metrics.h"
// Issue #2883: resume_had_mismatch / g_current_fiber for hard principal deny.
#include "serve/fiber.h"
#include "mutation_hold_budget.h" // #4278: host-thread session mid lives on the hold snapshot
#include "hash_meta.h"            // #5190: live hash slots while sealing a table
#include "runtime_shared.h"       // #5190: g_hash_tables + local-hash reachability C ABI
#include "core/runtime_config.hh"
module aura.compiler.evaluator;
import std;
import aura.core.ast;
// Issue #3386 / #3487: query_stable_hard_reject_torn and
// allow_query_stable_ref_export consult the multi-worker production
// latch (C ABI, aura::serve lookup). Declared here instead of
// including steal_safety.h so this TU does not pick up that header's
// process-wide statics.
namespace aura::serve {
extern "C" int aura_runtime_multi_worker_production_latched() noexcept;
}
namespace aura::compiler {
// Issue #918: explicit using-declarations (no using-namespace).
using security::kCapWildcard;
// Issue #6334: transient capability-denial text is produced and consumed on
// the same execution thread (require_effect -> take_effect_deny_message) with
// no yield in between; keep it off the shared Evaluator so concurrent
// HeapSlotShared guards cannot race on the buffer.
static thread_local char g_package_deny[384]{};
static void agent_deny_fill(std::string_view op, std::uint16_t bits, std::uint64_t tenant,
                            const std::string& why) {
    const auto layer = ::aura::core::agent_security::current_layer();
    const auto aid = layer ? layer->id : std::uint64_t{0};
    std::snprintf(g_package_deny, sizeof(g_package_deny),
                  "effect-denied: agent %llu op=%s denied (%s)",
                  static_cast<unsigned long long>(aid), std::string(op).c_str(), why.c_str());
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    const auto epoch = ::aura::core::current_mutation_epoch();
    const auto fid = static_cast<std::int64_t>(aura_fiber_current_id());
    emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, epoch, epoch, bits, op, why,
                                /*denied=*/true, fid);
}
// Issue #3801: production deny SE mid — TypedMid-then-epoch / join SSOT;
// epoch=0 → mid=0 (no phantom 1). Soft Soft-gen / mid=1 observe stays on
// Soft arms only (#2493). Call sites are Restricted/Strict deny paths.
[[nodiscard]] static std::uint64_t production_deny_se_mid(std::uint64_t caller_mid = 0) noexcept {
    using typed_audit::AuditStrategy;
    using typed_audit::get_strategy;
    using typed_audit::join_audit_and_se_mid;
    using typed_audit::last_type_linear_commit_proof_stamp_v_read;
    using typed_audit::production_defaults_active;
    if (production_defaults_active() || get_strategy() == AuditStrategy::Full)
        return join_audit_and_se_mid(caller_mid);
    if (caller_mid != 0)
        return caller_mid;
    const auto tm = last_type_linear_commit_proof_stamp_v_read();
    if (tm != 0)
        return tm;
    return ::aura::core::current_mutation_epoch(); // 0 stays 0
}
// Issue #3801: C ABI for WorkspaceIsolationPolicy::record_audit — same TU as
// require_effect so TypedMid / boundary join matches grant.bound_mutation_id.
extern "C" std::uint64_t aura_isolation_deny_se_mid() noexcept {
    return production_deny_se_mid();
}
// Issue #2077 / #2387: unify has_capability string path with Effect matrix
// (single source of truth). When `effect_for_cap_name(needed) != None`
// the Effect bit in `g_capability_registry().effects_for(tenant)` is
// consulted — grant_capability / grant_effect_capability already mirror
// these names into the registry, and now has_capability reads them
// from there too. Wildcard "*" still grants everything via the
// explicit string-grant path; it also maps to the full effect mask
// so an effect-only grant (without pushing "*" as a string) can
// satisfy wildcard queries if every bit is held.
// Issue #2387: tenant-admin + syscall promoted into the matrix (epoch /
// fiber bind).
// Issue #2489: remaining high-risk sensitive caps promoted —
//   self-evo / synthesize / strategy / sys-open / sys-write / sys-read /
//   agent / capability now also map to matrix bits (MacroSelfEvo / Syscall
//   / TenantAdmin). Caps that remain intentionally string-only
//   (effect_for_cap_name == None, SECURITY_EXEMPT staged):
//   compile, compile-stats, compile-dirty, compile-deopt, fiber, workspace,
//   exception-control, macro, query, sandbox.
// Issue #4058: capability_stack_ (with-capability pushes) is lexical scope
// only — check-capability / capability-stack readouts. It NEVER satisfies
// has_capability: authorization = effects_effective_for(tenant) + the
// granted_capabilities_ string mirror written by grant_capability.
bool Evaluator::has_capability(std::string_view needed) const noexcept {
    // Sandbox fully off (Evaluator sandbox + global registry effect mode)
    // preserves legacy "always allow" semantics — matches check_and_record_effect.
    if (!sandbox_mode_ && effect_sandbox_mode() == 0)
        return true;
    if (needed.empty())
        return false;
    using namespace ::aura::core::capability;
    {
        const auto eff_bits = effect_for_cap_name(needed);
        if (::aura::core::agent_security::authorize(
                needed,
                eff_bits == Effect::None ? std::uint16_t{0} : static_cast<std::uint16_t>(eff_bits),
                capability_tenant_id_, /*consume_use=*/false))
            return false;
    }
    // Issue #3411: compute eff BEFORE the wildcard short-circuit so TA/MSE
    // bits can be routed through effects_for (#3144 strip). Wildcard-only
    // must NOT satisfy has_capability("tenant-admin" / "self-evo" /
    // "capability") — those map to TA / MSE bits and the #3144 effects_for
    // strip removes TA+MSE from a wildcard-only holder, so the routed
    // has_effect check returns false. AC1 AC3: mutate / render / etc.
    // (non-TA/MSE) still wildcard-grant via the existing string + effect
    // path. AC4: Soft/Off short-circuits at the top (zero extra).
    const Effect eff = effect_for_cap_name(needed);
    const bool is_ta_mse_eff =
        (eff != Effect::None) && ((static_cast<std::uint16_t>(eff) &
                                   (static_cast<std::uint16_t>(Effect::TenantAdmin) |
                                    static_cast<std::uint16_t>(Effect::MacroSelfEvo))) != 0);
    // Explicit "*" grants non-TA/MSE effect-mapped caps + string-only
    // caps. TA/MSE queries always fall through to effects_effective_for
    // (#3876; still the #3144 effects_for strip).
    // Issue #4058: the with-capability stack is lexical scope only (the
    // check-capability / capability-stack readouts scan it); it is NOT an
    // authorization oracle. A pushed "*" satisfies nothing here.
    // Issue #4277: the granted_capabilities_ mirror is necessary but not
    // sufficient. Session / steal / single-use revoke clears the by_tenant
    // row and leaves the string. A stranded "*" must not authorize
    // mutate / io-read / compile. Consult the same live+retain predicate
    // as effects_effective_for. Soft/Off already returned above.
    if (!is_ta_mse_eff) {
        bool mirror_wildcard = false;
        for (const auto& cap : granted_capabilities_) {
            if (cap == kCapWildcard) {
                mirror_wildcard = true;
                break;
            }
        }
        if (mirror_wildcard && g_capability_registry().holds_live_wildcard(capability_tenant_id_))
            return true;
    }
    // Delegate to effect matrix when name maps to a known Effect bit.
    // effect_for_cap_name returns the full mask for "*" so an effect-only
    // full-grant (registry has every bit) satisfies individual effect-mapped
    // cap queries even without an explicit "*" string grant. #3144 strip
    // removes TA+MSE bits from wildcard-only holders.
    if (eff != Effect::None) {
        // Issue #3876: Agent has_capability must not overstate Mutate after
        // grant-epoch retain (effects_for ORs expired grants; require_effect
        // already denies via provenance_ok). Soft/Off effective == effects_for.
        return has_effect(g_capability_registry().effects_effective_for(capability_tenant_id_),
                          eff);
    }
    // Legacy string-only caps keep the list path. Issue #4058:
    // granted_capabilities_ only — with-capability pushes never authorize
    // (the capability_stack_ scan that used to live here let a zero-grant
    // Agent read host files, clear process exception stacks, and open the
    // kPrimSecSandboxed dispatch gate with no EffectDeny).
    // Issue #4430: production string-only authorization uses the same
    // principal as the effect matrix. A missing stamp fail-closes.
    // Soft/Off already returned above. The "*" scan above stays global;
    // holds_live_wildcard is the tenant check for that short-circuit.
    for (std::size_t i = 0; i < granted_capabilities_.size(); ++i) {
        if (granted_capabilities_[i] != needed)
            continue;
        if (i >= granted_capability_tenants_.size())
            continue;
        if (granted_capability_tenants_[i] != capability_tenant_id_)
            continue;
        return true;
    }
    return false;
}
// Issue #3436 / #3839: single-arg public form is the documented string path
// (security:grant-capability! prim + Evaluator callers). Under production
// defaults (Restricted/Strict) any name mapping to a high-risk effect bit
// (Mutate | MacroSelfEvo | TenantAdmin | Syscall - the #2882 mask) is
// force-promoted to single_use AND session_bound — same lifetime as
// grant_effect_capability (#3561) so unused high-risk string grants die at
// outermost session-mid-exit instead of surviving sticky until first
// consume / retain K. Soft/Off: no force, zero extra fence (AC5).
// Reuses the existing capability_high_risk_forced_single_use_total counter.
// String "self-evo" (MacroSelfEvo) aligns with grant_macro_self_evo #3721.
void Evaluator::grant_capability(std::string cap) {
    using namespace ::aura::core::capability;
    const auto eff = effect_for_cap_name(cap);
    bool single_use = false;
    bool session_bound = false;
    if (eff != Effect::None) {
        // Issue #4234: Exec joins the production high-risk force family — a
        // once-granted Exec was privilege-sticky (survived outermost
        // session-mid exit; grant-epoch retain K=64 was the only age-out),
        // unlike Mutate which dies with the session mid. Restricted/Strict
        // now force single_use + session_bound for Exec; Soft/Off stays
        // zero-cost (no force). True sticky escape remains the #3177
        // grant_effect_durable_sticky env gate.
        using aura::compiler::security::kEffectExec;
        using aura::compiler::security::kEffectMacroSelfEvo;
        using aura::compiler::security::kEffectMutate;
        using aura::compiler::security::kEffectSyscall;
        using aura::compiler::security::kEffectTenantAdmin;
        constexpr std::uint16_t kHighRiskMask =
            static_cast<std::uint16_t>(kEffectExec | kEffectMutate | kEffectMacroSelfEvo |
                                       kEffectTenantAdmin | kEffectSyscall);
        const bool production_defaults = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
        const bool is_high_risk = (static_cast<std::uint16_t>(eff) & kHighRiskMask) != 0;
        if (production_defaults && is_high_risk) {
            single_use = true;
            g_capability_effect_metrics().capability_high_risk_forced_single_use_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        // Issue #3839: align with grant_effect_capability (#3561) — production
        // high-risk also session-binds (Soft/Off: false).
        session_bound = production_defaults && is_high_risk;
    }
    grant_capability(std::move(cap), single_use, session_bound,
                     /*provenance_mutation_id=*/0);
}
namespace {
    // Issue #4278: exact write-side names. compile-stats is intentionally
    // absent — it does not open the dirty / deopt prim gates.
    [[nodiscard]] bool session_retires_write_side_cap(std::string_view name) noexcept {
        using aura::compiler::security::kCapCompile;
        using aura::compiler::security::kCapCompileDeopt;
        using aura::compiler::security::kCapCompileDirty;
        return name == std::string_view(kCapCompile) ||
               name == std::string_view(kCapCompileDirty) ||
               name == std::string_view(kCapCompileDeopt);
    }
    // Fiber body: Fiber::session_mid is what the outermost Guard published.
    // Host thread: set_current_fiber_session_mid is a no-op (no Fiber), and the
    // same session_mid_at_enter_ is stored on the hold snapshot (#2944/#3048).
    // A bare Mutation epoch is not a session the dtor will revoke once
    // production mints a distinct mid (#3964).
    [[nodiscard]] std::uint64_t published_session_mid_for_string_cap() noexcept {
        const auto fiber_mid = aura::serve::current_fiber_session_mid();
        if (fiber_mid != 0)
            return fiber_mid;
        return aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire);
    }
    // Issue #4279: same gate as the fiber resume rebind, but keyed to the
    // capability principal the caller just stored. Map-off is the Soft/Off
    // zero-cost path (quota_per_tenant_enabled is false under AURA_SANDBOX=off
    // unless a test override or multi-tenant arm is on).
    void bind_quota_tls_to_principal(bool production, std::uint64_t tenant_id) noexcept {
        if (!production)
            return;
        if (!::aura::core::resource_quota::quota_per_tenant_enabled())
            return;
        ::aura::core::resource_quota::set_current_quota_tenant(tenant_id);
    }
} // namespace
// Issue #3436: explicit-lifetime mirror form. grant_effect_* wrappers call
// this AFTER their registry write and lock release so the legacy string
// mirror (granted_capabilities_ push + self-tenant registry row) carries
// the wrapper's lifetime verbatim (#2882 forced single_use / #3177 durable
// session_bound / sticky escape / #2944 session) and the wrapper's
// provenance mid - never re-taking the registry mutex while it is still
// held, and never fresh-grant-resetting the row the wrapper just wrote.
void Evaluator::grant_capability(std::string cap, bool single_use, bool session_bound,
                                 std::uint64_t provenance_mutation_id) {
    using namespace ::aura::core::capability;
    // Issue #3997: dedup on live registry state, not string presence.
    // Auto-revokes (session mid-exit, single-use consume, steal/abort,
    // TenantScope cascade) clear by_tenant only and strand the mirror;
    // a string hit then early-returns and re-grant silently no-ops
    // (`security:grant-capability!` reports "grant did not land").
    // Soft/Off: string dedup is enough (zero extra lock). String-only
    // names (no Effect mapping) keep the list as SSOT.
    {
        auto it = std::find(granted_capabilities_.begin(), granted_capabilities_.end(), cap);
        if (it != granted_capabilities_.end()) {
            const bool force_bind = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
            if (!force_bind)
                return;
            if (effect_for_cap_name(cap) == Effect::None) {
                // Issue #4430: production dedup is this principal only.
                for (std::size_t i = 0; i < granted_capabilities_.size(); ++i) {
                    if (granted_capabilities_[i] == cap && i < granted_capability_tenants_.size() &&
                        granted_capability_tenants_[i] == capability_tenant_id_)
                        return;
                }
            } else {
                auto& reg = g_capability_registry();
                std::scoped_lock<std::mutex> lock(reg.mtx);
                bool live = false;
                if (auto git = reg.by_tenant.find(capability_tenant_id_);
                    git != reg.by_tenant.end()) {
                    for (const auto& g : git->second) {
                        if (g.name == cap && !g.revoked && !g.stolen) {
                            live = true;
                            break;
                        }
                    }
                }
                if (live)
                    return;
                const auto idx = static_cast<std::size_t>(it - granted_capabilities_.begin());
                granted_capabilities_.erase(it);
                if (idx < granted_capability_tenants_.size())
                    granted_capability_tenants_.erase(granted_capability_tenants_.begin() +
                                                      static_cast<std::ptrdiff_t>(idx));
            }
        }
    }
    const auto eff = effect_for_cap_name(cap);
    // Issue #3141: production fence - wildcard-only holder cannot write
    // privilege-bearing cap names without explicit TenantAdmin. Gate BEFORE
    // pushing to granted_capabilities_ so dedup state stays consistent on
    // deny. AC3 Soft/Off zero-cost (sandbox_mode atomic relaxed load).
    if (eff != Effect::None) {
        auto& reg = g_capability_registry();
        std::scoped_lock<std::mutex> lock(reg.mtx);
        // Deny SE mid joins the audit-TU SSOT (#3801/#3837): compute in THIS
        // TU — the header-inline fence clone's weak-symbol binding reads
        // empty TypedMid join state and lands the deny SE on raw epoch.
        const auto fence_deny_mid = production_deny_se_mid();
        if (!try_grant_capability_string_path_privileged_locked(
                capability_tenant_id_, cap, static_cast<std::uint16_t>(eff), &fence_deny_mid)) {
            return; // AC1 deny: skip both push and effect-grant
        }
    }
    granted_capabilities_.push_back(std::move(cap));
    // Issue #4430: stamp the granting principal in every mode. The
    // production compare is in has_capability; Soft/Off returns first.
    granted_capability_tenants_.push_back(capability_tenant_id_);
    // #1565 / #2055: mirror named grant into effect matrix for current tenant.
    // Stamp WorkspaceEpoch Mutation + fiber (not Bridge) so grant_epoch matches
    // the mutation epoch at grant time and long-running blame stays consistent.
    if (eff != Effect::None) {
        const bool force_bind = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
        // Issue #2151: honor effect_fiber_id_or so tests can stamp fiber A/B
        // without a real scheduler; production override stays 0.
        const auto fiber = effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id()));
        // Issue #3646: grant mid joins the #3143 SSOT — same resolver as
        // require_effect / emit_mutation_audit. Inside a Guard the boundary
        // TypedMid wins so grant rows join SE/Typed by mid; without a
        // boundary Soft keeps the epoch stamp and a cascade-empty production
        // resolve returns 0 → the #3090 grant-mid-refused policy fires.
        const auto mid = typed_audit::join_audit_and_se_mid(provenance_mutation_id);
        const auto node = typed_audit::current_boundary_target_node();
        auto prov = make_grant_provenance(mid, force_bind, node, fiber);
        // Issue #3436: single_use / session_bound now carry the caller's
        // lifetime (forced single_use on the plain string path; wrapper
        // lifetime on the grant_effect_* mirrors) instead of sticky false.
        // Issue #3878: registry refuse (mid-refuse / TA deny) must not
        // leave an orphan string (incl. "*") in granted_capabilities_.
        if (!g_capability_registry().grant(capability_tenant_id_, granted_capabilities_.back(), eff,
                                           prov, single_use, session_bound,
                                           capability_tenant_id_)) {
            granted_capabilities_.pop_back();
            granted_capability_tenants_.pop_back();
            return;
        }
        // Issue #2136: count Render effect grants for Agent dashboards.
        if (has_effect(eff, Effect::Render)) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->render_effect_granted_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #4278: Effect::None never writes a by_tenant row, so
    // session / steal / scope revoke cannot see it. Write-side names
    // that gate sandboxed compile prims (compile, compile-dirty,
    // compile-deopt) bind to the published session mid (fiber session mid,
    // else the host hold snapshot) and die with that mid. No published
    // session → pop the string (fail-closed; a bare Mutation epoch is
    // not a session the dtor will revoke).
    // compile-stats, query, sandbox, macro, exception-control stay
    // sticky: read-only observability, not a write prim. Soft/Off
    // records nothing.
    if (eff == Effect::None) {
        const bool production = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
        if (production && session_retires_write_side_cap(granted_capabilities_.back())) {
            const auto mid = published_session_mid_for_string_cap();
            if (mid == 0) {
                granted_capabilities_.pop_back();
                granted_capability_tenants_.pop_back();
                return;
            }
            session_string_caps_.push_back(
                SessionStringCap{granted_capabilities_.back(), mid, capability_tenant_id_});
        }
    }
}
void Evaluator::drop_granted_string_for_tenant(std::string_view name,
                                               std::uint64_t tenant) noexcept {
    std::size_t i = 0;
    while (i < granted_capabilities_.size()) {
        const bool name_hit = granted_capabilities_[i] == name;
        const bool tenant_hit =
            i < granted_capability_tenants_.size() && granted_capability_tenants_[i] == tenant;
        if (!name_hit || !tenant_hit) {
            ++i;
            continue;
        }
        granted_capabilities_.erase(granted_capabilities_.begin() + static_cast<std::ptrdiff_t>(i));
        granted_capability_tenants_.erase(granted_capability_tenants_.begin() +
                                          static_cast<std::ptrdiff_t>(i));
    }
}
void Evaluator::retire_session_string_caps(std::uint64_t mid) noexcept {
    if (mid == 0 || session_string_caps_.empty())
        return;
    for (const auto& row : session_string_caps_) {
        if (row.mid != mid)
            continue;
        // Issue #4430: drop this mid's rows per granting principal.
        // A name match alone would erase another tenant's copy.
        drop_granted_string_for_tenant(row.name, row.tenant);
    }
    session_string_caps_.erase(
        std::remove_if(session_string_caps_.begin(), session_string_caps_.end(),
                       [mid](const SessionStringCap& row) noexcept { return row.mid == mid; }),
        session_string_caps_.end());
}
void Evaluator::retire_session_string_caps_for_principal(std::uint64_t mid,
                                                         std::uint64_t tenant) noexcept {
    if (mid == 0 || session_string_caps_.empty())
        return;
    for (const auto& row : session_string_caps_) {
        if (row.mid != mid || row.tenant != tenant)
            continue;
        drop_granted_string_for_tenant(row.name, row.tenant);
    }
    session_string_caps_.erase(std::remove_if(session_string_caps_.begin(),
                                              session_string_caps_.end(),
                                              [mid, tenant](const SessionStringCap& row) noexcept {
                                                  return row.mid == mid && row.tenant == tenant;
                                              }),
                               session_string_caps_.end());
}
bool Evaluator::emit_mutation_audit(std::uint32_t nodes_changed, std::uint32_t epoch_delta,
                                    std::string_view op, ast::NodeId target_node) noexcept {
    using namespace ::aura::core::audit_wal;
    // Issue #3462: production/Full must not stamp phantom mid|epoch=1 — such
    // rows can never join resolve/grant refuse (both mid=0). Join the SSOT
    // (composite pin / boundary mid / noted TypedMid / epoch) BEFORE any ring
    // write; when everything is unset the resolve refuse already emitted the
    // joinable mid=0 SE ("mid-fallback-refused") — emit nothing here.
    // Soft / Off keeps the last-resort non-zero observe stamp (#2493 AC4).
    const auto me = ::aura::core::current_mutation_epoch();
    const bool production_or_full = typed_audit::production_defaults_active() ||
                                    typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
    std::uint64_t mid = 0;
    std::uint64_t epoch = me;
    if (production_or_full) {
        mid = typed_audit::join_audit_and_se_mid(0);
        if (mid == 0)
            return true; // refuse SE (mid=0) is the evidence; no ring/WAL row
    } else {
        epoch = me != 0 ? me : 1;
        // Issue #3296 / #3335: prefer TypedMid then Mutation so structural
        // audits are not permanently mid=0. Soft/Off: relaxed loads only.
        mid = typed_audit::last_type_linear_commit_proof_stamp_v_read();
        if (mid == 0)
            mid = epoch;
    }
    const auto seq = mutation_audit_seq_.fetch_add(1, std::memory_order_relaxed);
    auto& slot = mutation_audit_ring_[seq % kMutationAuditRingSize];
    slot.seq = seq;
    slot.timestamp_ms =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    slot.fiber_id = static_cast<std::int64_t>(aura_fiber_current_id());
    slot.nodes_changed = nodes_changed;
    slot.epoch_delta = epoch_delta;
    slot.target_node = static_cast<std::uint32_t>(target_node);
    const auto n = std::min(op.size(), sizeof(slot.op) - 1);
    std::memcpy(slot.op, op.data(), n);
    slot.op[n] = '\0';
    // #1565: default mutate effect stamp on structural audits
    slot.effect_bits = static_cast<std::uint16_t>(aura::core::capability::Effect::Mutate);
    slot.tenant_id = capability_tenant_id_;
    slot.effect_denied = false;
    // Issue #3335: ring.epoch is WorkspaceEpoch Mutation (same vocabulary
    // as grant.bound_mutation_id / SE.mutation_id / TypedMid). Bridge is
    // AOT/JIT/closure only — never the audit join key. #3462: production
    // epoch stays raw (0 legal — never coerced to a phantom 1); Soft/Off
    // keeps the non-zero observe stamp decided above.
    slot.epoch = epoch;
    slot.bridge_epoch = ::aura::core::current_bridge_epoch();
    slot.provenance_mutation_id = mid;
    mutation_audit_total_.fetch_add(1, std::memory_order_relaxed);
    // #1567: WAL append (optional; no-op when disabled)
    // Issue #3056: Soft / WAL-off stays fail-open — disk error does not
    // abort (contract). Issue #3734: overflow ring still stamps the join
    // mid under fail-closed. Issue #3780 residual: return false on
    // production fail-closed miss so MutationBoundaryGuard can deny
    // BEFORE Occurrence persist (preferred pre-commit). check_and_record_effect
    // (#3639) still denies BEFORE the mutate body. No extra I/O when WAL-off.
    if (g_mutation_audit_wal().is_enabled()) {
        const auto rec = make_record(slot.seq, slot.timestamp_ms, slot.fiber_id, slot.nodes_changed,
                                     slot.epoch_delta, slot.target_node, slot.op, slot.effect_bits,
                                     slot.tenant_id, slot.provenance_mutation_id, slot.epoch,
                                     slot.effect_denied);
        if (::aura::core::wal_slo::wal_append_fail_closed_active()) {
            if (!g_mutation_audit_wal().append(rec)) {
                // Issue #3856: the ring slot published above reads success
                // (effect_denied=false) while the #3780 gate is about to
                // deny the mutate (Guard abort before Occurrence persist).
                // Flip the slot so Agents joining the ring for this mid see
                // the miss-shaped face, not a committed one.
                slot.effect_denied = true;
                // Issue #3907: align emit_mutation_audit miss with #3855 —
                // ring flip is not enough; Agents joining SE by mid need a
                // compensating EffectDeny (reason mutation_wal_append_miss).
                (void)::aura::core::security_event_wal::emit_security_event_durable(
                    ::aura::core::security_event::SecurityEventKind::EffectDeny,
                    static_cast<std::uint32_t>(slot.tenant_id),
                    production_deny_se_mid(rec.provenance_mutation_id), slot.epoch,
                    slot.effect_bits, op, "mutation_wal_append_miss", /*denied=*/true,
                    slot.fiber_id);
                ::aura::core::security_event_wal::WalOverflowRecord ovr{};
                ovr.mid = rec.provenance_mutation_id;
                ovr.tenant_id = static_cast<std::uint32_t>(slot.tenant_id);
                ovr.fiber_id = static_cast<std::uint64_t>(slot.fiber_id);
                ovr.epoch = slot.epoch;
                ovr.op = op.empty() ? std::string("emit_mutation_audit") : std::string(op);
                ovr.reason = "mutation_wal_append_miss";
                (void)::aura::core::security_event_wal::wal_overflow_ring_push(ovr);
                return false;
            }
        } else {
            (void)g_mutation_audit_wal().append(rec);
        }
    }
    return true;
}
namespace {
    // Issue #3465: copy the just-appended SE reason into the mutation WAL
    // record so a sidecar-empty rebuild can restore Agent-stable deny class
    // (mid-fallback-refused / invariant-denied: …) instead of inventing a
    // replay tag. Ring peek is the same-thread append; empty is fine.
    [[nodiscard]] std::string_view peek_last_security_event_reason() noexcept {
        using ::aura::core::security_event::g_security_event_ring;
        using ::aura::core::security_event::kSecurityEventRingSize;
        auto& ring = g_security_event_ring();
        const auto s = ring.seq.load(std::memory_order_relaxed);
        if (s == 0)
            return {};
        return ring.ring[(s - 1) % kSecurityEventRingSize].reason;
    }
    // Issue #5163: in-place slot updates, not AST edits. string-fill! and
    // mw:closure-free stay on the workspace-scoped grant (#4036). The
    // names match infer_required_effects_from_name's heap groups
    // (#3720 / #4874 / #4036) minus those two.
    [[nodiscard]] bool ordinary_heap_update_op(std::string_view op) noexcept {
        return op == "hash-set!" || op == "hash-remove!" || op == "vector-set!" ||
               op == "vector-fill!" || op == "set-car!" || op == "set-cdr!";
    }
    // Issue #5163: evo:trial's child used to refuse these with
    // "mutate not granted". The Soft row still holds Mutate; isolation's
    // unset-principal deny (#2385) and the workspace filter hid it.
    // set-code is not in this set (#4575). A foreign ref does not inherit.
    // Zero-grant Restricted has no row (#3720 / #4874).
    [[nodiscard]] bool slot_ok(const Evaluator* ev, std::string_view op, std::uint64_t ref_tenant,
                               std::uint16_t req_bits) noexcept {
        if (ev == nullptr || ref_tenant != 0 || !ev->kernel_self_single_tenant() ||
            !ordinary_heap_update_op(op))
            return false;
        return ::aura::core::capability::g_capability_registry()
            .soft_session_grant_workspace(ev->capability_tenant_id(), req_bits)
            .has_value();
    }
} // namespace
// Issue #1565 / #1876 / #2706: private capability effect check + audit.
// Production entry is require_effect / require_effect_on_ref only (#2706).
// #1876: under sandbox, also validate/record StableNodeRef provenance and
// bump sandbox_violations_total + capability_denials_by_effect metrics.
bool Evaluator::check_and_record_effect(std::uint16_t required_effect_bits,
                                        std::uint16_t actual_effect_bits, std::string_view op,
                                        ast::NodeId target_node, std::uint64_t tenant_id,
                                        std::uint64_t provenance_mutation_id) noexcept {
    using namespace ::aura::core::capability;
    using namespace ::aura::core::sandbox;
    using namespace ::aura::core::provenance;
    // Issue #2657: removed inline direct writes to
    // g_capability_registry().sandbox_mode. The process-wide authority
    // aura::core::sandbox::set_mode is the SOLE writer (atomic + plain
    // enum + registry + workspace_isolation + provenance_tracker).
    // Direct writes from per-call sites leaked drift (Strict in name
    // but Restricted/Off in registers) — the historical hot-fix loop
    // is now unnecessary because the authority keeps the stores in
    // agreement at every set.
    EffectProvenance prov;
    prov.node_id = static_cast<std::uint32_t>(target_node);
    prov.mutation_id = provenance_mutation_id;
    // Issue #2151: effect_fiber_id_or lets tests simulate fiber A vs B;
    // production leaves override at 0 → live TLS fiber id.
    prov.fiber_id = effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id()));
    // Issue #4575: the Soft grant is scoped to the active workspace layer.
    // A null tree is the CLI root (workspace 0).
    prov.workspace_id = 0;
    if (workspace_tree_ != nullptr)
        prov.workspace_id = static_cast<WorkspaceTree*>(workspace_tree_)->active_idx();
    // Issue #2883: production hard principal check on side-effect entry.
    // If the current fiber resume had a hard principal mismatch under
    // production/Restricted (ambient worker principal diverged from
    // fiber `assigned_tenant_id`), deny the side-effect at entry with SE
    // reason `fiber-principal-mismatch` rather than silently letting an
    // ambient principal escape through. Soft / Off path: the flag stays
    // false (set only by hard path), so this check is a no-op. Off path
    // never flips the flag so the existing soft metric-only behaviour
    // is preserved.
    if (sandbox_mode_ != 0 || effect_sandbox_mode() != 0) {
        // Issue #2883: live TLS fiber (serve::g_current_fiber). Metric lives on
        // CapabilityEffectMetrics (capability_model.hh), not CompilerMetrics.
        if (auto* f = ::aura::serve::g_current_fiber) {
            if (f->resume_had_mismatch()) {
                // Bump hard-deny counter distinct from mismatch-detected.
                f->bump_fiber_principal_mismatch_hard_deny();
                g_capability_effect_metrics()
                    .capability_fiber_principal_mismatch_hard_deny_total.fetch_add(
                        1, std::memory_order_relaxed);
                using ::aura::core::security_event::SecurityEventKind;
                using ::aura::core::security_event_wal::emit_security_event_durable;
                const auto epoch = ::aura::core::current_mutation_epoch();
                auto mid = provenance_mutation_id != 0
                               ? provenance_mutation_id
                               : (epoch != 0 ? epoch : static_cast<std::uint64_t>(1));
                // Issue #3462: production/Full never stamps phantom mid=1 —
                // join the SSOT instead; when everything is unset the resolve
                // refuse SE ("mid-fallback-refused", mid=0) is the joinable
                // evidence, so this site emits no SE at all.
                if (typed_audit::production_defaults_active() ||
                    typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) {
                    mid = typed_audit::join_audit_and_se_mid(provenance_mutation_id);
                    if (mid == 0)
                        return false; // hard deny stands; refuse row is mid=0
                }
                const auto fid = static_cast<std::int64_t>(f->id());
                // Tenant: prefer caller's tenant_id; fall back to evaluator ambient.
                const auto tenant =
                    tenant_id != 0 ? tenant_id : static_cast<std::uint64_t>(capability_tenant_id_);
                // SE reason: 'fiber-principal-mismatch' (same shape as the
                // resume-time SE so Agent dashboards chart a single reason).
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                            /*effect_bits=*/required_effect_bits,
                                            /*op=*/op,
                                            /*reason=*/"fiber-principal-mismatch",
                                            /*denied=*/true, fid);
                return false; // hard deny — no partial mutate, no mid auto-bump.
            }
        }
    }
    // Issue #3844 / #2149: security provenance uses WorkspaceEpoch Mutation
    // only (same vocabulary as make_grant_provenance / grant_epoch). Bridge
    // is AOT/JIT/closure — never the capability fence key. Hard face
    // (production_defaults || Full): epoch=0 stays 0 — never invent phantom
    // 1 (Agents false-join SE/WAL/grant epoch to Mutation). Soft may keep
    // a non-zero observe stamp (#2493 AC4). #3837 is string-fence mid invent
    // — sibling vocabulary bug, different function.
    {
        const auto me = ::aura::core::current_mutation_epoch();
        if (typed_audit::production_hard_face_active())
            prov.epoch = me; // 0 stays 0
        else
            prov.epoch = me != 0 ? me : 1; // Soft observe stamp only
        // Optional observability: Mutation vs Bridge split under Strict
        // (does not deny — Agent sees capability_mutation_bridge_split_total).
        if (is_strict()) {
            const auto be = ::aura::core::current_bridge_epoch();
            if (be != 0 && me != 0 && be != me) {
                ::aura::core::capability::g_capability_effect_metrics()
                    .capability_mutation_bridge_split_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const auto tenant = tenant_id != 0 ? tenant_id : capability_tenant_id_;
    const bool wildcard = has_capability(kCapWildcard);
    // When evaluator sandbox is off and effect mode is Off, still record.
    // Issue #4322: kernel self-workspace mutate records the allow without
    // a Mutate grant. Isolation already ran (or was the #4322 skip).
    const bool kernel_self = required_effect_bits == aura::compiler::security::kEffectMutate &&
                             kernel_self_workspace_mutate(op, /*ref_tenant=*/0);
    const bool sb_active = !kernel_self && (sandbox_mode_ || is_strict() || is_sandbox_active());
    // Issue #5163: the Soft row is minted for workspace 0. A child layer
    // still uses that Mutate grant for a local hash / vector / pair slot.
    // The audit row keeps prov.workspace_id (the child). Zero-grant
    // Restricted has no row, so the check stays a deny (#3720 / #4874).
    std::optional<std::uint32_t> grant_workspace;
    if (kernel_self_single_tenant() && ordinary_heap_update_op(op)) {
        grant_workspace =
            ::aura::core::capability::g_capability_registry().soft_session_grant_workspace(
                tenant, required_effect_bits);
    }
    // Issue #2388: CapabilityRegistry::record_audit dual-writes SecurityEvent
    // + WAL (single path). fiber-grant-mismatch reason is stamped there via
    // hard-deny counter delta (#2151). Do not append SE again below.
    // Issue #4646: that dual-write persists the security event FIRST. An
    // ENABLED SecurityEventWal append miss there loses the durable audit row
    // for THIS mutate (the in-memory ring still has it). Snapshot the
    // per-thread miss counter around the capability check so a miss inside it
    // belongs to this call and not to an earlier one.
    const auto se_wal_miss_before = ::aura::core::security_event_wal::se_wal_append_miss_count();
    // Issue #4646: the process-wide append-fail counter is the
    // cross-TU-safe companion of the per-thread counter (the header
    // inline counter is one instance per link, but the metric is the
    // surface the query/read paths already share).
    const auto se_fail_before =
        ::aura::core::security_event_wal::g_security_event_wal_metrics()
            .security_event_wal_append_fail_total.load(std::memory_order_relaxed);
    const bool ok = aura::core::capability::check_and_record_effect(
        static_cast<Effect>(required_effect_bits), static_cast<Effect>(actual_effect_bits), prov,
        tenant, op, wildcard, sb_active, grant_workspace);
    const bool se_wal_miss =
        ::aura::core::security_event_wal::se_wal_append_miss_count() != se_wal_miss_before ||
        ::aura::core::security_event_wal::g_security_event_wal_metrics()
                .security_event_wal_append_fail_total.load(std::memory_order_relaxed) !=
            se_fail_before;
    // Issue #4646: hold the #3211 SLO streak across the paired mutation-WAL
    // append below. Its success must not clear the streak the security-event
    // miss just raised, not even for the microseconds before the deny
    // decision is taken. Soft / WAL-off / AURA_WAL_APPEND_FAIL_OPEN never
    // hold (their behaviour is unchanged).
    const bool se_miss_fail_closed =
        se_wal_miss && ::aura::core::wal_slo::wal_append_fail_closed_active();
    if (se_miss_fail_closed)
        ::aura::core::wal_slo::hold_wal_append_fail_streak();
    // Mirror into mutation audit ring for unified Agent visibility.
    const auto seq = mutation_audit_seq_.fetch_add(1, std::memory_order_relaxed);
    auto& slot = mutation_audit_ring_[seq % kMutationAuditRingSize];
    slot.seq = seq;
    slot.timestamp_ms =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    // Prefer effect-check fiber stamp (includes #2151 override) for audit.
    slot.fiber_id = static_cast<std::int64_t>(prov.fiber_id);
    slot.nodes_changed = 0;
    slot.epoch_delta = 0;
    slot.target_node = static_cast<std::uint32_t>(target_node);
    const auto n = std::min(op.size(), sizeof(slot.op) - 1);
    std::memcpy(slot.op, op.data(), n);
    slot.op[n] = '\0';
    slot.effect_bits = actual_effect_bits;
    slot.tenant_id = tenant;
    slot.provenance_mutation_id = provenance_mutation_id;
    slot.effect_denied = !ok;
    // #1567 / #3335: Mutation epoch + additive Bridge observability
    slot.epoch = prov.epoch;
    slot.bridge_epoch = ::aura::core::current_bridge_epoch();
    mutation_audit_total_.fetch_add(1, std::memory_order_relaxed);
    bool wal_append_missed = false;
    {
        using namespace ::aura::core::audit_wal;
        if (g_mutation_audit_wal().is_enabled()) {
            const auto rec =
                make_record(slot.seq, slot.timestamp_ms, slot.fiber_id, slot.nodes_changed,
                            slot.epoch_delta, slot.target_node, slot.op, slot.effect_bits,
                            slot.tenant_id, slot.provenance_mutation_id, slot.epoch,
                            slot.effect_denied, peek_last_security_event_reason());
            // Issue #3056: Soft / WAL-off keeps fail-open (AC3). Issue
            // #3639: production fail-closed consumes the append result —
            // a miss denies THIS mutate below so durable evidence and the
            // side effect stay paired. The #3493 overflow-full entry deny
            // (require_effect) and the #3211 next-outermost schedule-gate
            // are unchanged; this closes the same-mutate window only.
            if (!g_mutation_audit_wal().append(rec)) {
                wal_append_missed = true;
                // Issue #3109 caller pattern + #3178 join-key stamps: the
                // overflow ring still captures the lost record under
                // fail-closed. The gate site cannot distinguish a fwrite
                // miss from the #3056 inject (test-only), so the reason
                // is the caller-observed append miss.
                if (::aura::core::wal_slo::wal_append_fail_closed_active()) {
                    ::aura::core::security_event_wal::WalOverflowRecord ovr{};
                    ovr.mid = rec.provenance_mutation_id;
                    ovr.tenant_id = static_cast<std::uint32_t>(slot.tenant_id);
                    ovr.fiber_id = static_cast<std::uint64_t>(slot.fiber_id);
                    ovr.epoch = slot.epoch;
                    ovr.op =
                        op.empty() ? std::string("mutation_audit_wal_append") : std::string(op);
                    ovr.reason = std::string("mutation_wal_append_miss");
                    (void)::aura::core::security_event_wal::wal_overflow_ring_push(ovr);
                }
            }
        }
    }
    // Issue #3639: fail-closed active + WAL append miss → deny THIS
    // mutate with zero side effect (add_mutate calls require_effect before
    // the body / Guard write). Soft / production_defaults_active()==0
    // keeps #3056 fail-open; AURA_WAL_APPEND_FAIL_OPEN=1 keeps the
    // explicit opt-out. Capability-denial accounting below is untouched.
    // Issue #3855: the capability dual-write above already emitted an
    // EffectAllow SE and the ring slot reads allow — compensate before
    // the early return: rewrite the ring slot to denied (miss-shaped)
    // and emit a compensating EffectDeny with reason
    // mutation_wal_append_miss so forensics join the deny that actually
    // gates the body (the Allow row predates the miss and stays; the
    // Deny row carries the verdict).
    const auto wal_miss_compensate = [&]() noexcept {
        slot.effect_denied = true;
        // #3801: deny SEs join the mid SSOT (never a bare caller mid — a
        // mid=0 row would also trip the #3532 canonical-reason rewrite).
        (void)::aura::core::security_event_wal::emit_security_event_durable(
            ::aura::core::security_event::SecurityEventKind::EffectDeny, tenant_id,
            production_deny_se_mid(prov.mutation_id), slot.epoch, actual_effect_bits, op,
            "mutation_wal_append_miss", /*denied=*/true, static_cast<std::int64_t>(prov.fiber_id));
    };
    if (ok && wal_append_missed && ::aura::core::wal_slo::wal_append_fail_closed_active()) {
        wal_miss_compensate();
        // Issue #3879: WAL-miss early return skipped Typed correlate.
        // SE+ring already carry the deny; stamp a denied typed row for
        // the same mid so Agents join tenant+fiber+mid without a hole.
        {
            const auto mid = provenance_mutation_id != 0
                                 ? provenance_mutation_id
                                 : (prov.epoch != 0 ? prov.epoch : static_cast<std::uint64_t>(1));
            typed_audit::capture_security_correlated_audit(mid, op, prov.epoch, /*denied=*/true,
                                                           static_cast<std::uint32_t>(target_node),
                                                           slot.fiber_id, tenant_id); // Issue #3903
        }
        // Issue #4646: release the security-event miss streak hold taken
        // above (the mutation miss is the reported reason for this deny).
        if (se_miss_fail_closed)
            ::aura::core::wal_slo::release_wal_append_fail_streak();
        return false;
    }
    // Issue #4646: an ENABLED security-event WAL append miss is the same
    // class of miss as a mutation-WAL miss for THIS mutate — the durable
    // security-event row is gone, so under fail-closed the mutate is
    // denied BEFORE the body runs (add_mutate calls require_effect before
    // the body / Guard write). The compensating EffectDeny carries its
    // own reason so forensics can tell a security-event-WAL miss from a
    // mutation-WAL miss. The mutation-WAL branch above wins when BOTH
    // missed (same deny, the older reason). Soft / WAL-off /
    // AURA_WAL_APPEND_FAIL_OPEN keep the #3056 fail-open behaviour — the
    // miss is observed, the mutate is not denied.
    if (ok && se_miss_fail_closed) {
        slot.effect_denied = true;
        // #3801: deny SEs join the mid SSOT (never a bare caller mid — a
        // mid=0 row would also trip the #3532 canonical-reason rewrite).
        (void)::aura::core::security_event_wal::emit_security_event_durable(
            ::aura::core::security_event::SecurityEventKind::EffectDeny, tenant_id,
            production_deny_se_mid(prov.mutation_id), slot.epoch, actual_effect_bits, op,
            "security_event_wal_append_miss", /*denied=*/true,
            static_cast<std::int64_t>(prov.fiber_id));
        // Issue #3879: the early return skips the Typed correlate — stamp a
        // denied typed row for the same mid so Agents join tenant+fiber+mid
        // without a hole.
        {
            const auto mid = provenance_mutation_id != 0
                                 ? provenance_mutation_id
                                 : (prov.epoch != 0 ? prov.epoch : static_cast<std::uint64_t>(1));
            typed_audit::capture_security_correlated_audit(mid, op, prov.epoch, /*denied=*/true,
                                                           static_cast<std::uint32_t>(target_node),
                                                           slot.fiber_id, tenant_id); // Issue #3903
        }
        // Release the streak hold AFTER the decision: the streak the
        // security-event miss raised stays visible to the #3211 SLO (a
        // later WAL success may clear it, as usual).
        ::aura::core::wal_slo::release_wal_append_fail_streak();
        return false;
    }
    if (se_miss_fail_closed)
        ::aura::core::wal_slo::release_wal_append_fail_streak();
    if (!ok) {
        bump_capability_denial();
        g_sandbox_state().effect_denials++;
        // Issue #1876: CompilerMetrics sandbox violation + per-effect denials.
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
            if (sb_active || is_strict() || is_sandbox_active())
                m->sandbox_violations_total.fetch_add(1, std::memory_order_relaxed);
            m->capability_denials_by_effect.fetch_or(required_effect_bits,
                                                     std::memory_order_relaxed);
            using aura::compiler::security::kEffectFfi;
            using aura::compiler::security::kEffectMutate;
            using aura::compiler::security::kEffectRender;
            if (required_effect_bits & kEffectMutate)
                m->capability_denial_mutate_total.fetch_add(1, std::memory_order_relaxed);
            if (required_effect_bits & kEffectFfi)
                m->capability_denial_ffi_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2136: first-class Render deny counter (batch/FFI matrix).
            if (required_effect_bits & kEffectRender)
                m->effect_denied_render_total.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (sb_active) {
        // Issue #1876: all allowed effects under sandbox record provenance.
        g_provenance_tracker().record_mutation();
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->sandbox_provenance_records_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2388: SecurityEvent ring + WAL come from capability::record_audit
    // (emit_security_event_durable). Keep TypedMutationAudit correlation only
    // here so Agents still join by mutation_id without double-counting SE.
    // mid matches capability dual-write (prov.mutation_id / epoch, not tenant).
    {
        const auto mid = provenance_mutation_id != 0
                             ? provenance_mutation_id
                             : (prov.epoch != 0 ? prov.epoch : static_cast<std::uint64_t>(1));
        typed_audit::capture_security_correlated_audit(mid, op, prov.epoch, /*denied=*/!ok,
                                                       static_cast<std::uint32_t>(target_node),
                                                       slot.fiber_id, tenant_id); // Issue #3903
    }
    // Issue #4717: concurrent bodies both bump this process-wide counter;
    // atomic_ref keeps the aggregate ABI (plain uint64_t field) intact.
    std::atomic_ref<std::uint64_t>(g_sandbox_state().effect_checks)
        .fetch_add(1, std::memory_order_relaxed);
    return ok;
}
// Issue #2072 / #2384: single production entry for new side-effect paths.
// Wraps check_and_record_effect with the standard arguments (required =
// actual = req_bits, tenant = capability_tenant_id_).
//
// Issue #2384: NEVER hardcode provenance_mutation_id=0. Live mid is
// required so CapabilityGrant::bound_mutation_id / provenance_ok can
// fire on FFI/network/exec/render/hotpath, and so SecurityEvent +
// TypedMutationAudit join by mutation_id (not seq-only fallback).
// Stamp order (WorkspaceEpoch Mutation vocabulary, #2149):
//   1. process ResourceQuota host provenance_mutation_id when set
//   2. current_mutation_epoch() when non-zero
//   3. non-zero join stamp 1 (process origin)
// Soft / Off paths unchanged beyond filling mid (still allow when no
// grant required). Callers that already pass a real mid keep using
// check_and_record_effect directly.
// All new FFI / network / exec / render / hotpath entry points MUST
// go through require_effect (not call check_and_record_effect
// directly) so the audit ring + capability metrics surface stays
// consistent. Returns true on allow, false on deny.
//
// Issue #2490: require_effect is the single side-effect entry —
// auto-enforce workspace isolation when req_bits != 0 so callers cannot
// skip isolation by only calling require_effect. Pure / zero-bits callers
// are unchanged. Single SE IsolationDeny count is preserved via #2388
// (check_workspace_isolation emits at most one IsolationDeny; callers
// that already pair the checks short-circuit on the first deny).
// Issue #2658: optional `ref_tenant` carries StableNodeRef provenance so
// cross-tenant refs deny under Restricted/Strict BEFORE the effect runs
// (previously the auto-isolation check hardcoded ref_tenant=0 and the
// foreign-tenant gate was deferred to resolve_stamped / StableNodeRef
// access sites — a window where the effect could partially run before
// the late isolation deny). Default ref_tenant=0 keeps the legacy
// three-arg call shape unchanged; new code paths that hold a stamped
// ref should pass `ref.tenant_id` (or use require_effect_on_ref below).
//
// Issue #2689: mandate the on_ref overload on every StableNodeRef side-effect
// path. Coverage linter `side_effect_security.py` flags `require_effect(`
// inside a function/lambda that also names a `StableNodeRef` parameter/local
// without `ref_tenant` / `require_effect_on_ref` (allowlist only documented
// NodeId-only paths). Test extension per #81967 in
// `test_require_effect_auto_isolation.cpp` covers the foreign-tenant
// matrix under Restricted + Strict. Closes the residual late-isolation
// window after #2658 for paths outside `mutate:force`.
//
// Issue #3526: reverse of #2689 / #2942 — a NodeId target with the 3-arg
// form `require_effect(req, op, node_id)` (or 4-arg literal `ref_tenant=0`)
// silently takes the default and re-opens the #2658 window. Concrete
// NodeId + default tenant routes through require_effect_for_node_id
// (principal / existing stamp). Coverage linter
// side_effect_node_id_mandate.py AC7 flags residual 3-arg
// production sites. 2-arg (EXEMPT_2ARG_OPS / no-target) and Off/Soft
// `target_node==0` are unchanged.
bool Evaluator::kernel_self_single_tenant() const noexcept {
    // Issue #4322. A local single-tenant program (AURA_SANDBOX unset,
    // tenant 0) has no way to obtain kCapSandbox. Strict, multi-tenant,
    // and a non-zero principal stay on the normal production gates.
    if (capability_tenant_id_ != 0)
        return false;
    if (effect_sandbox_mode() != 1)
        return false;
    if (::aura::core::sandbox::is_strict())
        return false;
    if (::aura::core::capability::g_capability_registry().sandbox_mode ==
        ::aura::core::capability::EffectSandboxMode::Strict)
        return false;
    if (::aura::core::provenance::hard_capture_tenant_active() ||
        ::aura::core::provenance::multi_tenant_env_active())
        return false;
    return true;
}
bool Evaluator::kernel_self_workspace_mutate(std::string_view op,
                                             std::uint64_t ref_tenant) const noexcept {
    // Workspace mutate:* of the kernel's own tree is the same posture as
    // the #3235 container exemption. A foreign ref and the GUARD_EXEMPT
    // metadata setters stay on the #2385 unset-principal path.
    if (!kernel_self_single_tenant() || ref_tenant != 0)
        return false;
    if (!op.starts_with("mutate:"))
        return false;
    // Issue #5894: mutate:set-body rewrites a definition. The narrow
    // mutate:rebind grant does not cover it, and the #4322 self-workspace
    // bypass must not either. set-code is already outside this prefix.
    if (op == "mutate:set-body")
        return false;
    if (op == "mutate:check-stable-ref" || op == "mutate:set-stale-ref-policy" ||
        op == "mutate:set-pattern-index-policy" || op == "mutate:request-gc-safepoint" ||
        op == "mutate:save-hygiene-checkpoint" || op == "mutate:set-agent-fingerprint")
        return false;
    return true;
}
// Issue #4575: Soft self-call (this tenant, this workspace, every bit).
// Lives outside require_effect so the #2658 ref_tenant cite stays in window.
[[nodiscard]] static bool soft_session_skips_isolation(std::uint16_t req_bits, std::uint64_t tenant,
                                                       std::uint64_t ref_tenant,
                                                       void* tree) noexcept {
    if (ref_tenant != 0 && ref_tenant != tenant)
        return false;
    const auto ws = tree == nullptr ? 0u : static_cast<WorkspaceTree*>(tree)->active_idx();
    return ::aura::core::capability::g_capability_registry().soft_session_admits_self(tenant, ws,
                                                                                      req_bits);
}
// Issue #5897: hash data is not code mutation. The tenant gate in the
// primitive still refuses a foreign table. Multi-tenant keeps #3720.
[[nodiscard]] static bool hash_data(std::string_view op, bool kernel, std::uint64_t ref_tenant,
                                    std::uint64_t self) noexcept {
    return (op == "hash-set!" || op == "hash-remove!") && kernel &&
           (ref_tenant == 0 || ref_tenant == self);
}
// Issue #5885: mutate:rebind grant skips isolation for this principal.
// A foreign ref still walks isolation. The effect audit still runs.
[[nodiscard]] static bool rebind_grant_skips_isolation(std::uint16_t req, std::string_view op,
                                                       std::uint64_t ref_tenant,
                                                       std::uint64_t self) noexcept {
    using aura::compiler::security::kEffectMutate;
    using aura::core::capability::kRebindGrantOp;
    using aura::core::capability::rebind_grant_is_armed;
    return req == kEffectMutate && rebind_grant_is_armed() && op == kRebindGrantOp &&
           (ref_tenant == 0 || ref_tenant == self);
}
bool Evaluator::require_effect(std::uint16_t req_bits, std::string_view op, ast::NodeId target_node,
                               std::uint64_t ref_tenant) noexcept {
    // Clear a parked package sentence (#5700). The #3526 redirect re-enters.
    g_package_deny[0] = '\0';
    // Issue #5190: hash-set! / hash-remove! on a hash that has not been
    // stored in a workspace (and is not reachable from one) is a local
    // table build. The caller pushed the target before dispatch. The
    // primitive still runs the tenant gate, so a foreign table is not
    // written. A published or unknown target falls through and needs Mutate.
    if ((op == "hash-set!" || op == "hash-remove!") &&
        aura_hash_mutate_operand_is_unpublished() != 0)
        return true;
    if (hash_data(op, kernel_self_single_tenant(), ref_tenant, capability_tenant_id_))
        return true;
    // Issue #5195: same rule for vector-set! / vector-fill! — a vector this
    // evaluator has not published into a workspace is a local build, not a
    // mutation of shared state. The dispatch caller classified the target
    // (the choke cannot see the argument); a published or unknown target
    // keeps the Mutate requirement and the primitive's tenant gate.
    if ((op == "vector-set!" || op == "vector-fill!") &&
        aura_vector_mutate_operand_is_unpublished() != 0)
        return true;
    // Issue #5700: declaration intersected with the application grant.
    // Unpublished local builds returned above and stay package-exempt.
    if (deny_package_capability(req_bits))
        return false;
    // Issue #3526: NodeId + ref_tenant 0 routes through for_node_id (#2658).
    if (req_bits != 0 && target_node != 0 && ref_tenant == 0) {
        static thread_local bool redirecting = false;
        if (!redirecting) {
            struct RedirectGuard {
                bool& flag;
                explicit RedirectGuard(bool& f)
                    : flag(f) {
                    flag = true;
                }
                RedirectGuard(const RedirectGuard&) = delete;
                RedirectGuard& operator=(const RedirectGuard&) = delete;
                RedirectGuard(RedirectGuard&&) = delete;
                RedirectGuard& operator=(RedirectGuard&&) = delete;
                ~RedirectGuard() { flag = false; }
            } guard{redirecting};
            return require_effect_for_node_id(req_bits, op, target_node);
        }
    }
    // #3109: fail-closed deny at entry (overflow ring full).
    // #3302: force_wal default-arms fail-closed. #3493: not Strict-only.
    if (req_bits != 0 && ::aura::core::wal_slo::wal_append_fail_closed_active() &&
        ::aura::core::security_event_wal::wal_overflow_ring_full()) {
        return false;
    }
    if (req_bits != 0) {
        // Issue #3415: foreign stamp is the isolation target.
        const auto iso_target = (ref_tenant != 0 && ref_tenant != capability_tenant_id_)
                                    ? ref_tenant
                                    : capability_tenant_id_;
        // Issue #4575: Soft self skips unset-principal isolation.
        const bool soft_self = soft_session_skips_isolation(req_bits, capability_tenant_id_,
                                                            ref_tenant, workspace_tree_);
        const bool heap_ok = slot_ok(this, op, ref_tenant, req_bits);
        const bool rebind_self =
            rebind_grant_skips_isolation(req_bits, op, ref_tenant, capability_tenant_id_);
        if ((req_bits != aura::compiler::security::kEffectMutate ||
             !kernel_self_workspace_mutate(op, ref_tenant)) &&
            !soft_self && !heap_ok && !rebind_self &&
            !check_workspace_isolation(
                /*target=*/iso_target,
                /*ref_tenant=*/ref_tenant || target_node ? ref_tenant : capability_tenant_id_,
                req_bits, op)) {
            return false; // IsolationDeny emitted (single-count, #2388)
        }
    }
    // Issue #3296: Soft/Off SSOT is TypedMid → epoch. Issue #3966: hard
    // face joins caller_mid=0 (composite/boundary/resolve). Issue #3843/#3594/#3462:
    // join==0 refuses — no phantom mid=1
    // (mid-fallback-refused SE; Soft / Off keeps the mid=1 observe stamp,
    // #2493 AC4). #3837 string-fence mid join is a separate site.
    std::uint64_t mid = typed_audit::last_type_linear_commit_proof_stamp_v_read();
    if (mid == 0)
        mid = ::aura::core::current_mutation_epoch();
    const bool hard = typed_audit::production_defaults_active() ||
                      typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
    if (hard) {
        // #3966 join SSOT; the wrapper gate runs BEFORE the Guard enters
        // (#3691 soak), so a fresh process is session-less — a live Guard /
        // composite note / epoch!=0 always wins in the cascade. Issue
        // #4241: require_effect is a read-style admission probe — resolve
        // through peek_audit_mutation_id (pure join read, no SE). The
        // eager mid-fallback-refused emit used to land here because
        // join → resolve emitted at mid-resolution time, BEFORE this
        // function's zero-side-effect decide below; pre-Guard / session-
        // less probes must not write durable refuse rows. Commit/deny
        // faces keep resolve (emit) — ordering is the whole fix. #4239:
        // peek==0 is the absolute refuse — return false directly; a
        // proof-stamp / epoch resurrection would run EffectAllow on a
        // stale TypeLinear proof (#4098: the proof stamp is not the
        // session / TypedMid join key) and split the join key against the
        // deny trail (query by mid=0 sees refuse, by mid=P sees allow —
        // same action, two keys).
        mid = typed_audit::peek_audit_mutation_id(0);
        if (mid == 0) {
            return false; // fail-closed, zero side effect (no refuse SE, #4241)
        }
    } else if (mid == 0) {
        mid = 1; // Soft only: non-zero join stamp (process origin)
    }
    if (auto why = ::aura::core::agent_security::authorize(op, req_bits, capability_tenant_id_)) {
        bump_capability_denial();
        agent_deny_fill(op, req_bits, capability_tenant_id_, *why);
        return false;
    }
    return check_and_record_effect(req_bits, req_bits, op, target_node, capability_tenant_id_, mid);
}
// Issue #4392: a no-target mutate passes ref_tenant 0. The isolation
// argument above self-stamps that empty case onto the caller so #3365
// does not deny Restricted+MT before atomic-batch resolves each spine.
// A real NodeId with tenant 0 still redirects to require_effect_for_node_id.
// Issue #2658: thin helper for call sites that already hold a stamped
// ast::FlatAST::StableNodeRef. Extracts ref.tenant_id + ref.id and routes
// through require_effect so the cross-tenant isolation deny fires at the
// same point as the capability check (no late-isolation-deny window).
// Use this when a side-effect path holds a stamped handle (mutate prims,
// fiber mutation, render batch with cross-tenant handles, FFI on stamped
// node, etc.) — callers that don't have a ref in hand keep using the
// positional require_effect(req_bits, op, target_node) form.
//
// Issue #3773: under Restricted/Strict (production face) also refuse stale
// gen/COW the same way resolve_stamped Stage 2 does, BEFORE any effect is
// recorded. Soft/Off: zero extra cost. No workspace: skip freshness (legacy
// NodeId-only on_ref tests / non-workspace paths keep the #2658 shape —
// resolve_stamped would otherwise fail-closed on "no workspace").
bool Evaluator::require_effect_on_ref(std::uint16_t req_bits, std::string_view op,
                                      const ast::FlatAST::StableNodeRef& ref) noexcept {
    // Soft/Off contract: one mode load, no get_safe / SE / audit.
    const bool production_face = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
    if (production_face && workspace_flat_) {
        // Match resolve_stamped Stage 2 (get_safe = gen + COW + live slot).
        // Isolation stays in require_effect (single IsolationDeny, #2388).
        if (!workspace_flat_->get_safe(ref).has_value()) {
            last_mutate_error_ = std::string(op) + ": stale-ref id=" + std::to_string(ref.id) +
                                 " gen=" + std::to_string(ref.gen);
            // EffectDeny SE + Typed correlation so Agents join
            // mid+node+tenant+fiber+Mutation epoch (AC1). Reason reuses the
            // resolve_stamped "stale-ref" face — no new query key.
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            const auto mid = production_deny_se_mid(); // #3801: epoch=0 → mid=0
            const auto fiber = static_cast<std::int64_t>(aura_fiber_current_id());
            const auto tenant = ref.tenant_id != 0
                                    ? ref.tenant_id
                                    : static_cast<std::uint64_t>(capability_tenant_id_);
            emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch, req_bits,
                                        op, "stale-ref",
                                        /*denied=*/true, fiber);
            // Issue #4052: Typed correlated row epoch = Mutation epoch
            // (mid stays the TypedMid join key).
            typed_audit::capture_security_correlated_audit(mid, op, epoch, /*denied=*/true,
                                                           /*target_node=*/ref.id, fiber,
                                                           tenant); // Issue #3903
            bump_capability_denial();
            return false; // fail-closed — zero mutate body / no effect record allow
        }
    }
    return require_effect(req_bits, op, ref.id, ref.tenant_id);
}
// Issue #2839: NodeId-only side-effect entry. Force-construct stamped ref
// from the current principal then require_effect_on_ref so Restricted /
// Strict isolation + capability deny before body (no partial mutate on
// foreign-tenant NodeId under principal-unset or wrong principal). Prefer
// this over 2-arg require_effect when the op mutates a concrete NodeId.
// Exempt: non-workspace side effects (file/io/network) remain 2-arg with
// documented rationale in the coverage linter inventory.
//
// Issue #2881: residual NodeId-only workspace side-effect coverage. Every
// prim that mutates a concrete NodeId must go through this helper (or
// require_effect_on_ref with a stamped ref). Bare 2-arg require_effect is
// only allowed for non-workspace ops (file/io/network/exec with no NodeId
// target). The coverage linter inventory lives in
// scripts/coverage/modules/side_effect_fiber_principal.py and
// tracks both exempt ops and per-file scope. New mutating prims MUST use
// this helper; refactor sites that hit the late-isolation-deny window are
// not allowed after #2881.
//
// Issue #2942: mandate this helper (or require_effect_on_ref) on ALL
// workspace NodeId side-effect prims — closes residual late-isolation
// window after #2881 (add_mutate + any new NodeId path). Bare 2-arg
// require_effect remains only for documented non-workspace ops
// (EXEMPT_2ARG_OPS). Coverage linter:
// scripts/coverage/modules/side_effect_node_id_mandate.py.
//
// Issue #3040: residual compile:/verify:/syntax: NodeId writers must
// call this (or require_effect_on_ref for a stamped foreign tenant)
// BEFORE Guard / topology write — no 2-arg default ref_tenant=0
// overload (that re-opens the late-isolation window). Deny bumps
// nodeid_only_entry_prevented_total (Soft/Off allow path does not store).
bool Evaluator::require_effect_for_node_id(std::uint16_t req_bits, std::string_view op,
                                           ast::NodeId node_id) noexcept {
    // make_stamped_ref stamps capability_tenant_id_ + fiber so ref_tenant
    // matches principal — isolation auto-gate (#2490) then runs with a
    // non-zero ref_tenant (closes 3-arg default ref_tenant=0 window).
    // Issue #3415: Restricted+MT / Strict must not overwrite an existing
    // foreign stamp (last export / query-stable / stamp slot) with the
    // caller — occupancy int would otherwise pass cur==target. Soft /
    // single-tenant Restricted still stamp the caller (#2056).
    // Issue #3629: the consult store is the #3415 occupancy ring
    // (direct-mapped, per-slot seqlock) — consult logic unchanged;
    // eviction now requires a same-slot hash collision.
    ast::FlatAST::StableNodeRef ref{};
    const auto mode = effect_sandbox_mode();
    const bool strict = mode == 2 || ::aura::core::sandbox::is_strict();
    const bool restricted = mode == 1;
    const bool mt = ::aura::core::provenance::hard_capture_tenant_active() ||
                    ::aura::core::provenance::multi_tenant_env_active();
    const bool consult = strict || (restricted && mt);
    const auto caller = static_cast<std::uint64_t>(capability_tenant_id_);
    const auto fiber = static_cast<std::uint32_t>(aura_fiber_current_id());
    std::uint64_t existing = 0;
    bool collision_borrow = false; // #4039: slot occupant is a different node
    if (consult) {
        // Issue #4051: odd-seq / torn seqlock read is Uncertain, not
        // Empty — the collapsed 0 from both readers must not be claimed;
        // fail closed through the same IsolationDeny face (#3641/#4039).
        if (::aura::core::provenance::occupancy_read_state_for_node(static_cast<std::uint32_t>(
                node_id)) == ::aura::core::provenance::NodeOccupancyRead::Uncertain) {
            (void)check_workspace_isolation(caller, /*ref_tenant=*/0, req_bits, op);
            using ::aura::core::workspace_isolation::g_tenant_isolation_metrics;
            g_tenant_isolation_metrics().nodeid_only_entry_prevented_total.fetch_add(
                1, std::memory_order_relaxed);
            return false;
        }
        existing =
            ::aura::core::provenance::existing_stamp_for_node(static_cast<std::uint32_t>(node_id));
        if (existing == 0) {
            const auto& hs = ::aura::core::provenance::g_provenance_tracker().last_hygiene;
            if (hs.tenant_id != 0 && hs.node_id == static_cast<std::uint32_t>(node_id))
                existing = hs.tenant_id;
        }
        // Issue #3641: same-slot collision fail-closed. The slot held by
        // another node's stamp means this NodeId has no exact ring entry,
        // but caller-stamp would false-allow a foreign-occupied NodeId
        // (collisions are inevitable at 256 slots — no special timing).
        // Borrow the occupant's tenant so the existing foreign on_ref deny
        // fires (same IsolationDeny face, no new query key).
        // Issue #4039: the borrowed tenant is a COLLISION fact, not
        // ownership — when the occupant's tenant equals the caller (or the
        // occupant is untenanted), the old fall-through caller-stamped the
        // queried id and check_boundary_ex saw ref.tenant == caller
        // (same-tenant allow on a node the caller never owned: A's node 1
        // holds slot 1, B's live 257 cannot take the slot, A requires 257
        // → allow). Track the borrow; the branch below denies it.
        if (existing == 0) {
            const auto occ = ::aura::core::provenance::occupying_stamp_for_node(
                static_cast<std::uint32_t>(node_id));
            if (occ.node_id != 0 && occ.node_id != static_cast<std::uint32_t>(node_id)) {
                existing = occ.tenant_id;
                collision_borrow = true;
            }
        }
    }
    // Issue #4039: borrowed same-tenant (or untenanted) occupant — a
    // collision must not read as ownership. Deny through the shared
    // unstamped-ref face (check_boundary_ex ref_tenant==0 under the
    // consult face): IsolationDeny SE with fiber id + last_mutate_error_,
    // zero write, no caller-stamp. Foreign occupants keep the #3641
    // on_ref deny below; exact stamps and true misses keep #2056/#3415.
    if (consult && collision_borrow && (existing == 0 || existing == caller)) {
        (void)check_workspace_isolation(caller, /*ref_tenant=*/0, req_bits, op);
        using ::aura::core::workspace_isolation::g_tenant_isolation_metrics;
        g_tenant_isolation_metrics().nodeid_only_entry_prevented_total.fetch_add(
            1, std::memory_order_relaxed);
        return false;
    }
    if (consult && existing != 0 && existing != caller) {
        if (workspace_flat_)
            ref = workspace_flat_->make_ref_layout(node_id);
        else
            ref.id = node_id;
        ref.tenant_id = existing;
    } else {
        // Issue #3724: field stamp only; occupancy after allow.
        if (workspace_flat_)
            ref = workspace_flat_->make_ref_layout(node_id);
        else
            ref.id = node_id;
        ::aura::core::provenance::stamp_stable_ref_fields(ref, capability_tenant_id_, fiber);
    }
    const bool ok = require_effect_on_ref(req_bits, op, ref);
    if (!ok) {
        using ::aura::core::workspace_isolation::g_tenant_isolation_metrics;
        g_tenant_isolation_metrics().nodeid_only_entry_prevented_total.fetch_add(
            1, std::memory_order_relaxed);
        return false;
    }
    if (existing == 0)
        ref = make_stamped_ref(node_id); // #3724 occupancy after allow
    // Issue #4135: the NodeId-gate allow is the concrete-node context. Note
    // the gated node on the boundary TLS (same lifetime as the boundary mid)
    // so grant mints inside this mutate join mid+node on the grant row
    // (EffectProvenance.node_id → CapabilityGrant.bound_node_id). Deny and
    // node==0 paths keep the TLS unset (honest 0, no compulsory node invent).
    typed_audit::note_boundary_target_node(static_cast<std::uint32_t>(node_id));
    return true;
}
// Issue #2706: test-only public surface — forwards to private
// check_and_record_effect. Unit Soft paths that need explicit mid or
// required≠actual bits use this; production prims must not.
bool Evaluator::check_and_record_effect_for_test(std::uint16_t required_effect_bits,
                                                 std::uint16_t actual_effect_bits,
                                                 std::string_view op, ast::NodeId target_node,
                                                 std::uint64_t tenant_id,
                                                 std::uint64_t provenance_mutation_id) noexcept {
    return check_and_record_effect(required_effect_bits, actual_effect_bits, op, target_node,
                                   tenant_id, provenance_mutation_id);
}
// Issue #3640: library-side arming — see the declaration note. Executed in
// this TU so the counters the dispatch gate reads are the ones that flip
// (test-TU stores land on the test TU's header-inline copy).
void Evaluator::arm_production_audit_defaults_for_test() noexcept {
    aura::compiler::typed_audit::apply_production_audit_defaults();
}
// Issue #3646: library-side boundary-TLS note/clear — the g_tls_boundary_*
// pair is per-TU under module linkage (#3640), so the test TU's direct
// note_boundary_audit_mid() / clear_boundary_audit_mid() cannot reach
// grant_effect_capability / require_effect here. Shims execute in this
// TU — the same instance both readers use.
void Evaluator::note_boundary_audit_mid_for_test(std::uint64_t mid) noexcept {
    aura::compiler::typed_audit::note_boundary_audit_mid(mid);
    // Issue #3971: same TLS lifetime as mid — skip/refuse in this TU join
    // the Evaluator's principal (0 stays 0).
    aura::compiler::typed_audit::note_boundary_audit_tenant(capability_tenant_id_);
    // require_effect reads the proof stamp (not the noted TLS) for its
    // TypedMid — stamp it in THIS TU or its per-TU copy stays 0.
    aura::compiler::typed_audit::stamp_type_linear_commit_proof(mid);
}
void Evaluator::clear_boundary_audit_mid_for_test() noexcept {
    aura::compiler::typed_audit::clear_boundary_audit_mid();
}
// TEMP 3646DBG4 — remove before commit
std::uint64_t Evaluator::probe_join_mid_for_test() noexcept {
    return aura::compiler::typed_audit::join_audit_and_se_mid(0);
}
bool Evaluator::probe_production_active_for_test() noexcept {
    return aura::compiler::typed_audit::production_defaults_active();
}
void Evaluator::disarm_production_audit_defaults_for_test() noexcept {
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}
namespace {
    // Issue #4438: prefs apply_production_security_defaults does not unwind
    // on the AURA_SANDBOX=off path. Snapshotted in this TU (the copy the
    // production gates read) and restored after the dev-off re-apply.
    struct SecurityPrefSnap {
        bool valid = false;
        int moving = -1;
        int pin = -1;
        int epoch = 0;
    };
    SecurityPrefSnap& security_pref_snap() noexcept {
        static SecurityPrefSnap snap;
        return snap;
    }
} // namespace
void Evaluator::apply_production_security_defaults_for_test() noexcept {
    auto& snap = security_pref_snap();
    const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
    const bool dev_off = sb != nullptr && std::string_view(sb) == "off";
    if (!dev_off && !snap.valid) {
        snap.moving = aura::ast::g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
        snap.pin = aura::core::lifetime::g_general_object_pin_required_pref.load(
            std::memory_order_relaxed);
        snap.epoch = ::aura_epoch_invariant_mode();
        snap.valid = true;
    }
    security::apply_production_security_defaults();
    if (dev_off && snap.valid) {
        aura::ast::g_moving_untracked_hard_abort_pref.store(snap.moving, std::memory_order_relaxed);
        aura::core::lifetime::g_general_object_pin_required_pref.store(snap.pin,
                                                                       std::memory_order_release);
        ::aura_set_epoch_invariant_mode(snap.epoch);
        snap.valid = false;
    }
}
bool Evaluator::probe_multi_tenant_env_active_for_test() const noexcept {
    return ::aura::core::provenance::multi_tenant_env_active();
}
// Issue #1567: enable WAL under persist_dir; replay prior records into ring.
bool Evaluator::enable_mutation_audit_wal(std::string_view persist_dir, int anchor_fd) noexcept {
    using namespace ::aura::core::audit_wal;
    // The security WAL owns its own fd. Dup before the mutation enable,
    // which takes ownership of anchor_fd and closes it on failure.
    int se_fd = -1;
    if (anchor_fd >= 0) {
        se_fd = ::dup(anchor_fd);
        if (se_fd < 0) {
            ::close(anchor_fd);
            return false;
        }
    }
    std::vector<AuditWalRecord> replayed;
    if (!g_mutation_audit_wal().enable(persist_dir, &replayed, kMutationAuditRingSize, anchor_fd)) {
        if (se_fd >= 0)
            ::close(se_fd);
        return false;
    }
    // Install recovered records into ring (preserve seq continuity).
    // Issue #2054: do NOT skip rec.seq==0 — the first emit uses seq 0
    // (fetch_add starts at 0); skipping dropped the first allow on replay.
    std::uint64_t max_seq = 0;
    for (const auto& rec : replayed) {
        auto& slot = mutation_audit_ring_[rec.seq % kMutationAuditRingSize];
        slot.seq = rec.seq;
        slot.timestamp_ms = rec.timestamp_ms;
        slot.fiber_id = rec.fiber_id;
        slot.nodes_changed = rec.nodes_changed;
        slot.epoch_delta = rec.epoch_delta;
        slot.target_node = rec.target_node;
        std::memcpy(slot.op, rec.op, sizeof(slot.op));
        slot.effect_bits = rec.effect_bits;
        slot.tenant_id = rec.tenant_id;
        slot.provenance_mutation_id = rec.provenance_mutation_id;
        slot.effect_denied = rec.effect_denied != 0;
        slot.epoch = rec.epoch;
        slot.bridge_epoch = 0; // not in WAL; Mutation is rec.epoch (#3335)
        if (rec.seq + 1 > max_seq)
            max_seq = rec.seq + 1;
    }
    if (!replayed.empty()) {
        // max_seq is exclusive next; if only seq=0 was present, max_seq=1.
        if (max_seq == 0)
            max_seq = 1;
        mutation_audit_seq_.store(max_seq, std::memory_order_relaxed);
        // total reflects recovered + future; seed with recovered count.
        mutation_audit_total_.store(replayed.size(), std::memory_order_relaxed);
    }
    // Issue #2225 / #3465: auto-pair the side-car FIRST so a non-empty
    // sidecar is Agent-facing truth (original reason + kind). Mutation
    // WAL → SE rebuild is fallback only when sidecar replayed nothing
    // (old mutation-only dir / empty sidecar). Side-car enable failure
    // is non-fatal: the mutation WAL stays enabled.
    const auto se_recov_before =
        ::aura::core::security_event_wal::snapshot_security_event_wal_stats()
            .crash_recovery_success;
    // Issue #4686: the sidecar enable result is authoritative. A second
    // enable can fail to open an existing segment (read-only file) after the
    // first enable already disarmed fail-closed; the recovery counter must
    // never be read as replay success in that case.
    // Issue #5212: path mode keeps that one-arg enable. An anchored directory
    // fd (dup'd above) is handed to the sidecar so it does not reopen the
    // persist dir by path. Both arms consume the result the same way.
    if (se_fd < 0) {
        const bool se_ok = enable_security_event_wal(persist_dir);
        if (!se_ok) {
            // The enable-fail posture is only clear because an earlier enable
            // succeeded and disarmed it (#3965 / #4005). Re-arm it so deny keeps
            // the force_wal posture (wal-enable-failed + schedule deny) and the
            // existing overflow / se-wal-enable-miss accounting stays reachable
            // instead of the mutation sliding through on the 1024-entry ring.
            // Soft / WAL-off (never force_wal-defaulted) and an already-armed
            // process stay untouched; arm honours AURA_WAL_APPEND_FAIL_OPEN.
            if (::aura::core::wal_slo::wal_fail_closed_defaulted_by_force_wal() != 0 &&
                ::aura::core::wal_slo::force_wal_enable_failed() == 0)
                ::aura::core::wal_slo::arm_force_wal_enable_fail();
            return false;
        }
    } else if (!enable_security_event_wal(persist_dir, se_fd)) {
        if (::aura::core::wal_slo::wal_fail_closed_defaulted_by_force_wal() != 0 &&
            ::aura::core::wal_slo::force_wal_enable_failed() == 0)
            ::aura::core::wal_slo::arm_force_wal_enable_fail();
        return false;
    }
    const auto se_after = ::aura::core::security_event_wal::snapshot_security_event_wal_stats();
    const auto se_recov_after = se_after.crash_recovery_success;
    const bool sidecar_replayed_nonempty = se_recov_after > se_recov_before;
    // Issue #4695: truncation is this enable's stored marker (enable always
    // writes 0 or 1 when it replays). A truncated nonempty sidecar must not
    // skip the rebuild — mids the window dropped are still on disk, and the
    // mutation-WAL fallback backfills the ring. A complete nonempty replay
    // still returns here (#2225/#3465). Enable failure already returned
    // above (#4686) and did not stamp success.
    const bool se_wal_replay_truncated = se_after.replay_truncated != 0;
    if (sidecar_replayed_nonempty && !se_wal_replay_truncated)
        return true;
    // Issue #4686: the empty-sidecar rebuild arm is only reachable
    // when the sidecar actually opened (se_ok). Issue #4695: it also
    // runs when the startup window was truncated, not only when the
    // sidecar replayed nothing.
    // Issue #3465: fallback rebuild. Never invent mid from seq/1; skip
    // mid==0. Stored reason if the tail is present, else wal-replay-legacy.
    {
        using ::aura::core::security_event::append_security_event;
        using ::aura::core::security_event::g_security_event_ring;
        using ::aura::core::security_event::reset_security_event_ring_for_test;
        using ::aura::core::security_event::SecurityEventKind;
        reset_security_event_ring_for_test();
        for (const auto& rec : replayed) {
            const auto mid = rec.provenance_mutation_id;
            if (mid == 0)
                continue;
            const bool denied = rec.effect_denied != 0;
            const auto kind =
                denied ? SecurityEventKind::EffectDeny : SecurityEventKind::EffectAllow;
            const char* reason = rec.reason[0] != '\0' ? rec.reason : "wal-replay-legacy";
            append_security_event(g_security_event_ring(), kind, rec.tenant_id, mid, rec.epoch,
                                  rec.effect_bits,
                                  std::string_view(rec.op, strnlen(rec.op, sizeof(rec.op))), reason,
                                  denied, rec.fiber_id);
        }
    }
    return true;
}
void Evaluator::disable_mutation_audit_wal() noexcept {
    aura::core::audit_wal::g_mutation_audit_wal().disable();
    // #2225: also disable the side-car WAL so disable_mutation_audit_wal
    // remains a single switch for the production audit surface.
    aura::core::security_event_wal::g_security_event_wal().disable();
}
bool Evaluator::mutation_audit_wal_enabled() const noexcept {
    return aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
}
// Issue #2225: enable the durable side-car WAL for the unified
// SecurityEvent surface. Independent of mutation_audit_wal (file
// format, segment rotation, replay path are all separate), but
// enable_mutation_audit_wal auto-pairs this so production defaults
// under multi-tenant / Strict / #2150 cover both.
//
// Replay: when the side-car has records, reset the live ring and
// repopulate in disk-seq order. ring.seq is set to max+1 so
// subsequent appends do not collide with the replayed range —
// monotonic seq across restart is preserved. When the side-car is
// empty (fresh dir or old-format-only WAL), enable_mutation_audit_wal
// falls back to a mutation-WAL rebuild (#3465: stored reason or
// wal-replay-legacy; never seq/1 as mid).
bool Evaluator::enable_security_event_wal(std::string_view persist_dir, int anchor_fd) noexcept {
    using namespace ::aura::core::security_event_wal;
    std::vector<SecurityEventWalRecord> replayed;
    if (!g_security_event_wal().enable(persist_dir, &replayed, kSecurityEventRingSize, anchor_fd))
        return false;
    // Issue #3500: shared hydrate (same as force_wal process-wide enable).
    hydrate_security_event_ring_from_wal_replay(replayed);
    return true;
}
void Evaluator::disable_security_event_wal() noexcept {
    aura::core::security_event_wal::g_security_event_wal().disable();
}
bool Evaluator::security_event_wal_enabled() const noexcept {
    return aura::core::security_event_wal::g_security_event_wal().is_enabled();
}
bool Evaluator::grant_effect_capability(std::uint64_t tenant_id, std::string_view name,
                                        std::uint16_t effect_bits,
                                        std::uint64_t provenance_mutation_id,
                                        bool single_use) noexcept {
    using namespace ::aura::core::capability;
    // Issue #2074 / #2055: anti privilege-sticky + WorkspaceEpoch Mutation bind.
    // force_mutation_bind when sandbox active (Restricted/Strict or evaluator
    // sandbox_mode_). Always stamps non-zero grant_epoch + fiber_id.
    const bool force_bind = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
    // Issue #2151: stamp grant with effect_fiber_id_or (override for tests).
    const auto fiber = effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id()));
    // Issue #3646: grant mid joins the #3143 SSOT — same resolver as
    // require_effect / emit_mutation_audit. Inside a Guard the boundary
    // TypedMid wins so grant rows join SE/Typed by mid; without a
    // boundary Soft keeps the epoch stamp and a cascade-empty production
    // resolve returns 0 → the #3090 grant-mid-refused policy fires.
    const auto mid = typed_audit::join_audit_and_se_mid(provenance_mutation_id);
    const auto node = typed_audit::current_boundary_target_node();
    auto prov = make_grant_provenance(mid, force_bind, node, fiber);
    // Issue #2882: production default single-use override. Under production
    // defaults (sandbox_mode_ != 0 || effect_sandbox_mode() != 0) any grant
    // touching a high-risk effect (Mutate | MacroSelfEvo | TenantAdmin |
    // Syscall) is force-promoted to single_use=true regardless of caller
    // intent. Privilege-sticky Mutate / MacroSelfEvo / TenantAdmin grants
    // are the practical bypass vector for epoch-fenced self-modify in
    // commercial multi-tenant loads after #2586; the production surface
    // must close this. Explicit durable admin path goes through
    // grant_effect_durable() which is auditable and bumps a separate
    // counter (capability_durable_high_risk_grant_total).
    // Issue #4234: Exec joins the high-risk force (rationale at
    // grant_capability above) — same single_use + session_bound contract.
    using aura::compiler::security::kEffectExec;
    using aura::compiler::security::kEffectMacroSelfEvo;
    using aura::compiler::security::kEffectMutate;
    using aura::compiler::security::kEffectSyscall;
    using aura::compiler::security::kEffectTenantAdmin;
    constexpr std::uint16_t kHighRiskMask = static_cast<std::uint16_t>(
        kEffectExec | kEffectMutate | kEffectMacroSelfEvo | kEffectTenantAdmin | kEffectSyscall);
    const bool production_defaults = force_bind;
    const bool is_high_risk = (effect_bits & kHighRiskMask) != 0;
    if (production_defaults && is_high_risk && !single_use) {
        single_use = true;
        g_capability_effect_metrics().capability_high_risk_forced_single_use_total.fetch_add(
            1, std::memory_order_relaxed);
    }
    // Issue #3561: production high-risk also session-binds (same shape as
    // grant_effect_durable #3177) so unused Mutate dies at outermost
    // session-mid-exit instead of surviving until first consume / retain K.
    // Sticky remains grant_effect_durable_sticky. Soft/Off: false.
    const bool session_bound = production_defaults && is_high_risk;
    // Issue #2586: single_use flag forwarded to registry grant (auto-revoke
    // after first successful check_and_record_effect that uses the bits).
    // Issue #2968 AC2: granting effects onto a foreign tenant id under
    // production (Restricted/Strict) requires TenantAdmin — without the
    // meta-privilege an Agent holding a weaker path could seed foreign-
    // tenant grants in the process-global by_tenant table (multi-tenant
    // isolation then depends on grant writers being gated). Same-tenant
    // self-grant (tenant_id == capability_tenant_id_ or tenant_id == 0)
    // stays on the existing Mutate/capability policy. AC3: Off/Soft path
    // short-circuits before any privilege lookup.
    const auto self_tenant = static_cast<std::uint64_t>(capability_tenant_id_);
    const bool foreign_target = tenant_id != 0 && tenant_id != self_tenant;
    auto& reg = g_capability_registry();
    // Issue #3459: report landed-ness to the caller (prim / tests) — no
    // more unconditional #t after a refused grant.
    bool landed = true;
    if (force_bind && foreign_target) {
        using ::aura::core::capability::Effect;
        // Issue #3126: take the registry mtx + use effects_for_locked so a
        // concurrent revoke of TenantAdmin from another Evaluator / fiber
        // cannot race past this fence. The previous has_capability() call
        // (unlocked read of by_tenant via effects_for) was a TOCTOU window
        // that allowed a momentarily-held TenantAdmin to land a foreign
        // grant before revocation.
        std::scoped_lock<std::mutex> lock(reg.mtx);
        const auto held = reg.effects_effective_for_locked(self_tenant, mid);
        const bool is_admin = has_effect(held, Effect::TenantAdmin);
        if (!is_admin) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            const auto mid = production_deny_se_mid(provenance_mutation_id); // #3801
            const auto fid = static_cast<std::int64_t>(fiber);
            using ::aura::core::workspace_isolation::g_tenant_isolation_metrics;
            g_tenant_isolation_metrics().cross_tenant_grant_deny_total.fetch_add(
                1, std::memory_order_relaxed);
            emit_security_event_durable(SecurityEventKind::EffectDeny, tenant_id, mid, epoch,
                                        effect_bits, name, "cross-tenant-grant-needs-tenant-admin",
                                        /*denied=*/true, fid);
            return false; // deny — no registry grant, no allow-counter bump
        }
        // Issue #3126: act via grant_locked (caller holds mtx); no nested lock.
        // Issue #3436: pass capability_tenant_id_ as caller_principal so the
        // #3409 SSOT fence inside grant_locked evaluates the TA check on the
        // granting Evaluator's principal, not the default_tenant fallback.
        landed =
            reg.grant_locked(tenant_id, name, static_cast<Effect>(effect_bits), prov, single_use,
                             session_bound, static_cast<std::uint64_t>(capability_tenant_id_));
    } else {
        // Issue #3362: same-tenant self-grant still requires an admin fence
        // for high-risk bits (TenantAdmin | MacroSelfEvo | Syscall | Mutate)
        // under production. Without this fence, a wildcard-only holder can
        // use security:grant-effect! to write explicit TA into the registry,
        // then bypass the #3141 string fence (which denies but does not roll
        // back the registry write) and the #3144 effects_for strip — the
        // residual privilege-escalation path this issue closes.
        if (force_bind && is_high_risk) {
            std::scoped_lock<std::mutex> lock(reg.mtx);
            const auto held = reg.effects_effective_for_locked(self_tenant, mid);
            if (!has_effect(held, Effect::TenantAdmin)) {
                using ::aura::core::security_event::SecurityEventKind;
                using ::aura::core::security_event_wal::emit_security_event_durable;
                const auto epoch = ::aura::core::current_mutation_epoch();
                const auto mid = production_deny_se_mid(provenance_mutation_id); // #3801
                const auto fid = static_cast<std::int64_t>(fiber);
                // Reuse the #3141 wildcard-write-fence counter (additive, no
                // new metric per non-goals).
                g_capability_effect_metrics().capability_wildcard_write_fence_deny_total.fetch_add(
                    1, std::memory_order_relaxed);
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant_id, mid, epoch,
                                            effect_bits, name,
                                            "grant-effect-needs-explicit-tenant-admin",
                                            /*denied=*/true, fid);
                return false; // deny — no registry write, no allow-counter bump
            }
            // String fence MUST run BEFORE the registry write for high-risk
            // bits so a deny at the #3141 string-path layer does not leave
            // TA/MSE rows behind in by_tenant (the issue's "fence → string →
            // registry" ordering).
            // Deny SE mid joins the audit-TU SSOT (#3801/#3837): computed in
            // THIS TU — the header-inline fence clone's weak-symbol binding
            // reads empty TypedMid join state and lands the deny SE on raw
            // epoch.
            const auto fence_deny_mid = production_deny_se_mid();
            if (!try_grant_capability_string_path_privileged_locked(
                    self_tenant, name, static_cast<std::uint16_t>(effect_bits), &fence_deny_mid)) {
                return false; // string fence denied — no registry write
            }
            // Issue #3436: caller_principal = granting Evaluator's tenant.
            landed = reg.grant_locked(tenant_id, name, static_cast<Effect>(effect_bits), prov,
                                      single_use, session_bound,
                                      static_cast<std::uint64_t>(capability_tenant_id_));
        } else {
            // Same-tenant low-risk (or Soft/Off): no fence, plain grant().
            // Issue #3436: explicit session_bound + caller_principal.
            // Issue #3561: session_bound is false on this arm (not high-risk).
            landed = reg.grant(tenant_id, name, static_cast<Effect>(effect_bits), prov, single_use,
                               session_bound, static_cast<std::uint64_t>(capability_tenant_id_));
        }
    }
    // Issue #2136: count Render grants (effect-only path when name empty;
    // named "render" also bumps via grant_capability below).
    if ((effect_bits & static_cast<std::uint16_t>(Effect::Render)) != 0 && name.empty()) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->render_effect_granted_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Also string-grant for legacy has_capability path.
    // Issue #3436: explicit-lifetime mirror - carry the wrapper's single_use
    // (possibly #2882-forced) so the re-grant never resets it to sticky.
    if (!name.empty())
        // Issue #3561: mirror must not reset session_bound (named high-risk
        // row stays session-bound so outermost mid-exit revokes it).
        grant_capability(std::string(name), single_use, session_bound, prov.mutation_id);
    return landed;
}
// Issue #2882: explicit durable admin path for high-risk grants. Bypasses
// the production-default single-use override (capability_high_risk_
// forced_single_use_total stays at 0) and bumps the durable override
// counter so Agent dashboards can chart privilege-sticky admin grants
// separately from the auto-revoke common-case. Use only when audit
// rationale is established — long-lived Mutate / MacroSelfEvo /
// TenantAdmin / Syscall grants remain sticky for the lifetime of the
// grant even with epoch binding (#2074) and retain windows.
//
// Issue #2967: under production (Restricted/Strict) the durable surface is
// gated at the call site — the caller principal must hold
// Effect::TenantAdmin (or the string caps "tenant-admin" / "capability"
// that map to it) AND pass a non-empty agent-stable audit reason.
// Missing privilege → deny + SE reason 'durable-grant-needs-tenant-admin';
// empty reason → deny + SE reason 'durable-grant-reason-required'. Both
// deny paths bump capability_durable_grant_deny_total and do NOT bump the
// allow counter (AC4: durable counter only when allow). Soft/Off path has
// zero added cost (AC3: gate short-circuits before any privilege lookup).
void Evaluator::grant_effect_durable(std::uint64_t tenant_id, std::string_view name,
                                     std::uint16_t effect_bits,
                                     std::uint64_t provenance_mutation_id,
                                     std::string_view reason) noexcept {
    using namespace ::aura::core::capability;
    const bool force_bind = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
    const auto fiber = effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id()));
    // Issue #3646: grant mid joins the #3143 SSOT — same resolver as
    // require_effect / emit_mutation_audit. Inside a Guard the boundary
    // TypedMid wins so grant rows join SE/Typed by mid; without a
    // boundary Soft keeps the epoch stamp and a cascade-empty production
    // resolve returns 0 → the #3090 grant-mid-refused policy fires.
    const auto mid = typed_audit::join_audit_and_se_mid(provenance_mutation_id);
    const auto node = typed_audit::current_boundary_target_node();
    auto prov = make_grant_provenance(mid, force_bind, node, fiber);
    // Bump the durable high-risk counter when this durable override touches
    // a high-risk effect bit (Exec / Mutate / MacroSelfEvo / TenantAdmin / Syscall).
    // Non-high-risk durable grants are tracked only via capability_grant_total.
    using aura::compiler::security::kCapCapability;
    using aura::compiler::security::kCapTenantAdmin;
    // Issue #4234: Exec joins the high-risk force (rationale at
    // grant_capability above) — same single_use + session_bound contract.
    using aura::compiler::security::kEffectExec;
    using aura::compiler::security::kEffectMacroSelfEvo;
    using aura::compiler::security::kEffectMutate;
    using aura::compiler::security::kEffectSyscall;
    using aura::compiler::security::kEffectTenantAdmin;
    constexpr std::uint16_t kHighRiskMask = static_cast<std::uint16_t>(
        kEffectExec | kEffectMutate | kEffectMacroSelfEvo | kEffectTenantAdmin | kEffectSyscall);
    const bool is_high_risk = (effect_bits & kHighRiskMask) != 0;
    // Issue #2969 AC1: registry write-fence — under production
    // (Restricted/Strict), writing a grant for a FOREIGN tenant id
    // (tenant_id != 0 && tenant_id != capability_tenant_id_) requires
    // TenantAdmin (or the "capability" meta-cap). Without the fence a
    // weaker caller could seed foreign-tenant grants in the process-global
    // by_tenant table. AC3: Soft/Off short-circuits before any privilege
    // lookup; AC2: same-tenant self-grant keeps existing policy.
    // Issue #3126: take the registry mtx + use effects_for_locked (single
    // computation shared with the high-risk TenantAdmin + reason gate
    // #2967 below) so a concurrent revoke of TenantAdmin from another
    // Evaluator / fiber cannot race past this fence. Previous
    // has_capability() (unlocked read of by_tenant via effects_for) was
    // a TOCTOU window.
    const auto self_tenant = static_cast<std::uint64_t>(capability_tenant_id_);
    const bool foreign_target = tenant_id != 0 && tenant_id != self_tenant;
    const bool force_session = force_bind && is_high_risk;
    // Issue #3436: scope the registry lock to the fence + grant_locked act.
    // The string mirror at the tail must run with the mutex released (the
    // pre-#3436 function-scope guard made a named durable grant self-deadlock
    // on the non-recursive registry mtx via grant_capability -> reg.grant),
    // while the fence + act stay one critical section w.r.t. concurrent TA
    // revoke (#3126 TOCTOU-closed).
    {
        auto& reg_durable = g_capability_registry();
        std::scoped_lock<std::mutex> lock(reg_durable.mtx);
        const auto held_durable = reg_durable.effects_effective_for_locked(self_tenant, mid);
        const bool is_admin = has_effect(held_durable, Effect::TenantAdmin);
        if (force_bind && foreign_target && !is_admin) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            const auto mid = production_deny_se_mid(provenance_mutation_id); // #3801
            const auto tenant = tenant_id != 0 ? tenant_id : self_tenant;
            const auto fid = static_cast<std::int64_t>(fiber);
            aura::core::capability::g_capability_effect_metrics()
                .capability_grant_foreign_tenant_deny_total.fetch_add(1, std::memory_order_relaxed);
            emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                        effect_bits, name,
                                        "grant-foreign-tenant-needs-tenant-admin",
                                        /*denied=*/true, fid);
            return; // deny — no registry write, no allow-counter bump (AC4)
        }
        // Issue #2967: production gate — TenantAdmin + mandatory reason.
        // AC3: Soft / Off (sandbox_mode_ == 0 && effect_sandbox_mode() == 0)
        // short-circuits here: zero-cost legacy path, no privilege lookup.
        if (force_bind && is_high_risk) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            const auto mid = production_deny_se_mid(provenance_mutation_id); // #3801
            const auto tenant =
                tenant_id != 0 ? tenant_id : static_cast<std::uint64_t>(capability_tenant_id_);
            const auto fid = static_cast<std::int64_t>(fiber);
            // AC1: caller principal must hold TenantAdmin (string caps
            // "tenant-admin" / "capability" map to the same Effect bit via
            // effect_for_cap_name → has_effect on capability_tenant_id_).
            // Issue #3126: use the already-computed `is_admin` from
            // effects_for_locked under the registry mtx above (no re-read).
            if (!is_admin) {
                g_capability_effect_metrics().capability_durable_grant_deny_total.fetch_add(
                    1, std::memory_order_relaxed);
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                            effect_bits, name, "durable-grant-needs-tenant-admin",
                                            /*denied=*/true, fid);
                return; // deny — no grant, no allow-counter bump (AC4)
            }
            // AC2: mandatory agent-stable audit reason under production.
            if (reason.empty()) {
                g_capability_effect_metrics().capability_durable_grant_deny_total.fetch_add(
                    1, std::memory_order_relaxed);
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                            effect_bits, name, "durable-grant-reason-required",
                                            /*denied=*/true, fid);
                return; // deny — no grant, no allow-counter bump (AC4)
            }
        }
        if (is_high_risk) {
            g_capability_effect_metrics().capability_durable_high_risk_grant_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        // Issue #3177: production high-risk durable grants now stamp
        // session_bound=true by default so outermost MutationBoundaryGuard exit
        // / TenantScope dtor / steal-abort revokes them (#2944/#3048/#3142
        // path). Closes the last privilege-sticky surface for self-modifying
        // Agents under long-running multi-tenant loads. Soft/Off zero-cost (no
        // session force, AC2). Sticky escape (true privilege-sticky) is opt-in
        // via grant_effect_durable_sticky + AURA_ALLOW_DURABLE_STICKY env gate.
        reg_durable.grant_locked(
            tenant_id, name, static_cast<Effect>(effect_bits), prov,
            /*single_use=*/false, /*session_bound=*/force_session,
            /*caller_principal=*/static_cast<std::uint64_t>(capability_tenant_id_));
        if (is_high_risk && force_session) {
            g_capability_effect_metrics().capability_durable_session_bound_total.fetch_add(
                1, std::memory_order_relaxed);
        }
    } // Issue #3436: registry lock released BEFORE the string mirror.
    if ((effect_bits & static_cast<std::uint16_t>(Effect::Render)) != 0 && name.empty()) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->render_effect_granted_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (!name.empty())
        // Issue #3436: explicit-lifetime mirror outside the lock - preserve
        // the #3177 durable session_bound + the wrapper's provenance mid (no
        // single_use force, no fresh-grant reset of the durable row).
        grant_capability(std::string(name), /*single_use=*/false, force_session,
                         provenance_mutation_id);
}
// Issue #3177: explicit privilege-sticky escape for durable high-risk
// grants under production (Restricted/Strict). Stamps single_use=false
// AND session_bound=false (true sticky — survives outermost mid exit),
// but ONLY when (a) caller holds TenantAdmin (or "tenant-admin" /
// "capability") AND (b) the audit reason is non-empty AND (c) the
// AURA_ALLOW_DURABLE_STICKY env var is set to a truthy value. Missing
// any of the three gates denies with the same SE reasons as
// grant_effect_durable (#2967) plus a new
// 'durable-sticky-needs-env-allow' reason for the env gate. Off / Soft
// path: no env gate, plain sticky (zero-cost contract, AC2). Use only
// for operator-supervised long-lived admin paths — the production-default
// surface (grant_effect_durable) now force-binds session_bound under
// production (#3177), so sticky is opt-in for callers that explicitly
// need it.
void Evaluator::grant_effect_durable_sticky(std::uint64_t tenant_id, std::string_view name,
                                            std::uint16_t effect_bits,
                                            std::uint64_t provenance_mutation_id,
                                            std::string_view reason) noexcept {
    using namespace ::aura::core::capability;
    const bool force_bind = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
    const auto fiber = effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id()));
    // Issue #3646: grant mid joins the #3143 SSOT — same resolver as
    // require_effect / emit_mutation_audit. Inside a Guard the boundary
    // TypedMid wins so grant rows join SE/Typed by mid; without a
    // boundary Soft keeps the epoch stamp and a cascade-empty production
    // resolve returns 0 → the #3090 grant-mid-refused policy fires.
    const auto mid = typed_audit::join_audit_and_se_mid(provenance_mutation_id);
    const auto node = typed_audit::current_boundary_target_node();
    auto prov = make_grant_provenance(mid, force_bind, node, fiber);
    // Issue #4234: Exec joins the high-risk force (rationale at
    // grant_capability above) — same single_use + session_bound contract.
    using aura::compiler::security::kEffectExec;
    using aura::compiler::security::kEffectMacroSelfEvo;
    using aura::compiler::security::kEffectMutate;
    using aura::compiler::security::kEffectSyscall;
    using aura::compiler::security::kEffectTenantAdmin;
    constexpr std::uint16_t kHighRiskMask = static_cast<std::uint16_t>(
        kEffectExec | kEffectMutate | kEffectMacroSelfEvo | kEffectTenantAdmin | kEffectSyscall);
    const bool is_high_risk = (effect_bits & kHighRiskMask) != 0;
    const auto self_tenant = static_cast<std::uint64_t>(capability_tenant_id_);
    const bool foreign_target = tenant_id != 0 && tenant_id != self_tenant;
    // Issue #3436: scope the registry lock (same shape as grant_effect_durable)
    // so the string mirror never re-takes the mutex while it is still held.
    {
        auto& reg_sticky = g_capability_registry();
        std::scoped_lock<std::mutex> lock(reg_sticky.mtx);
        const auto held_sticky = reg_sticky.effects_effective_for_locked(self_tenant, mid);
        const bool is_admin = has_effect(held_sticky, Effect::TenantAdmin);
        // Issue #2969 AC1: foreign-tenant write-fence — same as #2967.
        if (force_bind && foreign_target && !is_admin) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            const auto mid = production_deny_se_mid(provenance_mutation_id); // #3801
            const auto tenant = tenant_id != 0 ? tenant_id : self_tenant;
            const auto fid = static_cast<std::int64_t>(fiber);
            aura::core::capability::g_capability_effect_metrics()
                .capability_grant_foreign_tenant_deny_total.fetch_add(1, std::memory_order_relaxed);
            emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                        effect_bits, name,
                                        "grant-foreign-tenant-needs-tenant-admin",
                                        /*denied=*/true, fid);
            return; // deny — no registry write, no allow-counter bump (AC4)
        }
        // Issue #2967: production gate — TenantAdmin + mandatory reason.
        // Issue #3177: adds the env gate (AURA_ALLOW_DURABLE_STICKY=1) on
        // top — explicit opt-in for true privilege-sticky escapes.
        if (force_bind && is_high_risk) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            const auto mid = production_deny_se_mid(provenance_mutation_id); // #3801
            const auto tenant =
                tenant_id != 0 ? tenant_id : static_cast<std::uint64_t>(capability_tenant_id_);
            const auto fid = static_cast<std::int64_t>(fiber);
            if (!is_admin) {
                g_capability_effect_metrics().capability_durable_grant_deny_total.fetch_add(
                    1, std::memory_order_relaxed);
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                            effect_bits, name, "durable-grant-needs-tenant-admin",
                                            /*denied=*/true, fid);
                return; // deny — no grant, no allow-counter bump (AC4)
            }
            if (reason.empty()) {
                g_capability_effect_metrics().capability_durable_grant_deny_total.fetch_add(
                    1, std::memory_order_relaxed);
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                            effect_bits, name, "durable-grant-reason-required",
                                            /*denied=*/true, fid);
                return; // deny — no grant, no allow-counter bump (AC4)
            }
            // Issue #3177: sticky requires env gate AURA_ALLOW_DURABLE_STICKY=1
            // under production (Restricted/Strict). Deny otherwise with the
            // same deny counter + a dedicated SE reason so dashboards can
            // distinguish sticky-needs-env from sticky-granted-with-env.
            const char* env = ::aura::config::raw(::aura::config::Key::AURA_ALLOW_DURABLE_STICKY);
            const bool env_ok = env != nullptr && env[0] == '1';
            if (!env_ok) {
                g_capability_effect_metrics().capability_durable_grant_deny_total.fetch_add(
                    1, std::memory_order_relaxed);
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                            effect_bits, name, "durable-sticky-needs-env-allow",
                                            /*denied=*/true, fid);
                return; // deny — no grant, no allow-counter bump (AC4)
            }
        }
        if (is_high_risk) {
            g_capability_effect_metrics().capability_durable_high_risk_grant_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        // Issue #3177: NO session_bound force — this is the explicit sticky
        // escape. Operator-supervised long-lived admin grants survive
        // outermost MutationBoundary exit (true privilege-sticky).
        reg_sticky.grant_locked(
            tenant_id, name, static_cast<Effect>(effect_bits), prov,
            /*single_use=*/false, /*session_bound=*/false,
            /*caller_principal=*/static_cast<std::uint64_t>(capability_tenant_id_));
    } // Issue #3436: registry lock released BEFORE the string mirror.
    if ((effect_bits & static_cast<std::uint16_t>(Effect::Render)) != 0 && name.empty()) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->render_effect_granted_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (!name.empty())
        // Issue #3436: explicit-lifetime mirror outside the lock - the sticky
        // escape stays su=false / sb=false (operator-supervised, env-gated).
        grant_capability(std::string(name), /*single_use=*/false, /*session_bound=*/false,
                         provenance_mutation_id);
}
// Issue #2944: mutation-session grant — mid-bound + session_bound=true.
// Outermost MutationBoundary exit revokes matching session grants
// (capability_session_revoke_total + SE reason session-mid-exit).
// Issue #3048: steal-complete / force-cancel / mark_outermost_failed
// also revoke via revoke_session_grants_on_steal_or_abort (SE reason
// session-mid-steal-exit / session-mid-abort-exit) when Guard dtor
// does not run.
// High-risk production force (#2882) still applies single_use unless
// already requested; durable sticky remains grant_effect_durable.
void Evaluator::grant_effect_session(std::uint64_t tenant_id, std::string_view name,
                                     std::uint16_t effect_bits,
                                     std::uint64_t provenance_mutation_id,
                                     bool single_use) noexcept {
    using namespace ::aura::core::capability;
    const bool force_bind = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
    const auto fiber = effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id()));
    // Issue #3646: grant mid joins the #3143 SSOT — same resolver as
    // require_effect / emit_mutation_audit. Inside a Guard the boundary
    // TypedMid wins so grant rows join SE/Typed by mid; without a
    // boundary Soft keeps the epoch stamp and a cascade-empty production
    // resolve returns 0 → the #3090 grant-mid-refused policy fires.
    const auto mid = typed_audit::join_audit_and_se_mid(provenance_mutation_id);
    const auto node = typed_audit::current_boundary_target_node();
    auto prov = make_grant_provenance(mid, force_bind, node, fiber);
    // Issue #3801: Soft/Off may leave zero → force 1 observe stamp (#2493).
    // Production force_bind: leave 0 (grant refuse / join-0) — no phantom 1.
    if (prov.mutation_id == 0 && !force_bind)
        prov.mutation_id = prov.epoch != 0 ? prov.epoch : 1;
    // Issue #4234: Exec joins the high-risk force (rationale at
    // grant_capability above) — same single_use + session_bound contract.
    using aura::compiler::security::kEffectExec;
    using aura::compiler::security::kEffectMacroSelfEvo;
    using aura::compiler::security::kEffectMutate;
    using aura::compiler::security::kEffectSyscall;
    using aura::compiler::security::kEffectTenantAdmin;
    constexpr std::uint16_t kHighRiskMask = static_cast<std::uint16_t>(
        kEffectExec | kEffectMutate | kEffectMacroSelfEvo | kEffectTenantAdmin | kEffectSyscall);
    const bool production_defaults = force_bind;
    const bool is_high_risk = (effect_bits & kHighRiskMask) != 0;
    if (production_defaults && is_high_risk && !single_use) {
        single_use = true;
        g_capability_effect_metrics().capability_high_risk_forced_single_use_total.fetch_add(
            1, std::memory_order_relaxed);
    }
    // Issue #2969 AC1: registry write-fence — under production
    // (Restricted/Strict), writing a session grant for a FOREIGN tenant id
    // requires TenantAdmin. AC3: Soft/Off short-circuits.
    // Issue #3996: same-tenant high-risk also requires TenantAdmin
    // (mirrors grant_effect_capability #3362). Session_bound shape is not
    // an admin exemption — grant_locked SSOT is token-based.
    // Issue #3126: take the registry mtx + use effects_for_locked so a
    // concurrent revoke of TenantAdmin from another Evaluator / fiber
    // cannot race past this fence. Previous has_capability() (unlocked
    // read of by_tenant via effects_for) was a TOCTOU window.
    const auto self_tenant = static_cast<std::uint64_t>(capability_tenant_id_);
    const bool foreign_target = tenant_id != 0 && tenant_id != self_tenant;
    auto& reg_session = g_capability_registry();
    if (force_bind && (foreign_target || is_high_risk)) {
        std::scoped_lock<std::mutex> lock(reg_session.mtx);
        const auto held = reg_session.effects_effective_for_locked(self_tenant, mid);
        const bool is_admin = has_effect(held, Effect::TenantAdmin);
        if (foreign_target && !is_admin) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            const auto mid = production_deny_se_mid(provenance_mutation_id); // #3801
            const auto tenant = tenant_id != 0 ? tenant_id : self_tenant;
            const auto fid = static_cast<std::int64_t>(fiber);
            aura::core::capability::g_capability_effect_metrics()
                .capability_grant_foreign_tenant_deny_total.fetch_add(1, std::memory_order_relaxed);
            emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                        effect_bits, name,
                                        "grant-foreign-tenant-needs-tenant-admin",
                                        /*denied=*/true, fid);
            return; // deny — no registry write, no allow-counter bump (AC4)
        }
        if (is_high_risk && !is_admin) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto epoch = ::aura::core::current_mutation_epoch();
            const auto mid = production_deny_se_mid(provenance_mutation_id); // #3801
            const auto tenant = tenant_id != 0 ? tenant_id : self_tenant;
            const auto fid = static_cast<std::int64_t>(fiber);
            g_capability_effect_metrics().capability_wildcard_write_fence_deny_total.fetch_add(
                1, std::memory_order_relaxed);
            emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                        effect_bits, name, "session-grant-needs-tenant-admin",
                                        /*denied=*/true, fid);
            return; // deny — no registry write
        }
        // Issue #3436: caller_principal = granting Evaluator's tenant.
        reg_session.grant_locked(tenant_id, name, static_cast<Effect>(effect_bits), prov,
                                 single_use, /*session_bound=*/true,
                                 static_cast<std::uint64_t>(capability_tenant_id_));
    } else {
        reg_session.grant(tenant_id, name, static_cast<Effect>(effect_bits), prov, single_use,
                          /*session_bound=*/true,
                          static_cast<std::uint64_t>(capability_tenant_id_));
    }
    if ((effect_bits & static_cast<std::uint16_t>(Effect::Render)) != 0 && name.empty()) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->render_effect_granted_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (!name.empty())
        // Issue #3436: explicit-lifetime mirror - keep the #2944 session
        // lifetime (single_use as requested/forced + session_bound=true).
        grant_capability(std::string(name), single_use, /*session_bound=*/true, prov.mutation_id);
}
// Issue #2055: revoke with WorkspaceEpoch Mutation stamp for audit trail.
void Evaluator::revoke_effect_capability(std::uint64_t tenant_id, std::string_view name) noexcept {
    using namespace ::aura::core::capability;
    // Issue #2969 AC1: registry write-fence — under production
    // (Restricted/Strict), revoking a FOREIGN tenant's grant requires
    // TenantAdmin. AC3: Soft/Off short-circuits; AC2: same-tenant revoke
    // keeps existing policy.
    // Issue #3126: take the registry mtx + use effects_for_locked so a
    // concurrent revoke of TenantAdmin from another Evaluator / fiber
    // cannot race past this fence. Previous has_capability() (unlocked
    // read of by_tenant via effects_for) was a TOCTOU window.
    const bool force_bind = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
    const auto self_tenant = static_cast<std::uint64_t>(capability_tenant_id_);
    const bool foreign_target = tenant_id != 0 && tenant_id != self_tenant;
    auto ep = aura::core::current_mutation_epoch();
    if (ep == 0)
        ep = 1;
    auto& reg_revoke = g_capability_registry();
    // Issue #3797: foreign path uses revoke_locked under registry mtx — after
    // unlock, if the target lost its last TenantAdmin bit, wipe matching
    // cross_grants (mint_principal join) via the installed hook. Same-tenant
    // / Soft path goes through CapabilityRegistry::revoke which does the
    // same notify. Lock order: registry released before isolation (#3597).
    bool lost_ta = false;
    if (force_bind && foreign_target) {
        {
            std::scoped_lock<std::mutex> lock(reg_revoke.mtx);
            const auto caller_mid = typed_audit::join_audit_and_se_mid(0);
            const auto held = reg_revoke.effects_effective_for_locked(self_tenant, caller_mid);
            const bool is_admin = has_effect(held, Effect::TenantAdmin);
            if (!is_admin) {
                using ::aura::core::security_event::SecurityEventKind;
                using ::aura::core::security_event_wal::emit_security_event_durable;
                const auto epoch = aura::core::current_mutation_epoch();
                const auto mid = production_deny_se_mid(); // #3801: epoch=0 → mid=0
                const auto tenant = tenant_id != 0 ? tenant_id : self_tenant;
                const auto fid = static_cast<std::int64_t>(
                    effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id())));
                aura::core::capability::g_capability_effect_metrics()
                    .capability_grant_foreign_tenant_deny_total.fetch_add(
                        1, std::memory_order_relaxed);
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant, mid, epoch,
                                            /*effect_bits=*/0, name,
                                            "grant-foreign-tenant-needs-tenant-admin",
                                            /*denied=*/true, fid);
                return; // deny — no revoke, no allow-counter bump (AC4)
            }
            const bool had_ta =
                has_effect(reg_revoke.effects_for_locked(tenant_id), Effect::TenantAdmin);
            reg_revoke.revoke_locked(tenant_id, name, ep);
            if (had_ta &&
                !has_effect(reg_revoke.effects_for_locked(tenant_id), Effect::TenantAdmin))
                lost_ta = true;
        }
        if (lost_ta)
            maybe_notify_tenant_admin_lost(tenant_id);
    } else {
        reg_revoke.revoke(tenant_id, name, ep);
    }
    // Drop this principal's string mirror so has_capability stays consistent.
    // Issue #4430: a same-name grant for another tenant stays.
    if (!name.empty())
        drop_granted_string_for_tenant(name, tenant_id);
}
SoftSessionStatus Evaluator::enter_soft_session(std::uint16_t extra, bool with_mutate) noexcept {
    using namespace ::aura::core::capability;
    SoftSessionStatus st;
    st.tenant = capability_tenant_id_;
    st.workspace_id = 0;
    if (workspace_tree_ != nullptr)
        st.workspace_id = static_cast<WorkspaceTree*>(workspace_tree_)->active_idx();
    auto emit_refuse = [&]() {
        st.active = false;
        st.refused = true;
        const auto epoch = ::aura::core::current_mutation_epoch();
        g_capability_registry().emit_soft_posture(st.tenant, epoch, epoch, /*bits=*/0, "refuse",
                                                  /*denied=*/true);
        return st;
    };
    // Same gate as kernel_self_single_tenant: Restricted, tenant 0,
    // not Strict, not multi-tenant. Off is the hatch, not this grant.
    if (!kernel_self_single_tenant())
        return emit_refuse();
    using aura::compiler::security::kEffectExec;
    using aura::compiler::security::kEffectFfi;
    using aura::compiler::security::kEffectMutate;
    using aura::compiler::security::kEffectNetwork;
    using aura::compiler::security::kEffectRead;
    using aura::compiler::security::kEffectWrite;
    const auto allow = static_cast<std::uint16_t>(kEffectRead | kEffectWrite | kEffectExec |
                                                  kEffectNetwork | kEffectFfi);
    // Read is required: load checks io-read before the Mutate choke.
    // Forbidden bits (TenantAdmin, Syscall, MacroSelfEvo) are not in allow.
    // Issue #5885: prod's network grant omits Mutate. mutate:rebind is a
    // separate named grant, not this bit.
    const auto base = static_cast<std::uint16_t>(
        (with_mutate ? kEffectMutate : static_cast<std::uint16_t>(0)) | kEffectRead);
    const auto bits = static_cast<std::uint16_t>(base | (extra & allow));
    st.effects = bits;
    // set-code pays Mutate before the Guard. peek is 0 until an epoch exists.
    if (::aura::core::current_mutation_epoch() == 0)
        ::aura::core::bump_mutation_epoch();
    EffectProvenance prov;
    prov.mutation_id = ::aura::core::current_mutation_epoch();
    prov.epoch = prov.mutation_id;
    prov.workspace_id = st.workspace_id;
    prov.fiber_id = effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id()));
    if (!g_capability_registry().begin_soft_session(st.tenant, st.workspace_id,
                                                    static_cast<Effect>(bits), prov))
        return emit_refuse();
    st.active = true;
    st.refused = false;
    // Issue #5700: this mask is the application side of the package
    // intersection. emit_refuse leaves the previous limit in place.
    package_grant_limited_ = true;
    package_grant_bits_ = bits;
    g_capability_registry().emit_soft_posture(st.tenant, prov.mutation_id, prov.epoch, bits, "mint",
                                              /*denied=*/false);
    return st;
}
void Evaluator::set_effect_sandbox_mode(std::uint8_t mode) noexcept {
    using namespace ::aura::core::sandbox;
    using namespace ::aura::core::provenance;
    if (mode > 2)
        return; // Issue #5493: reject, do not silently fold to Strict.
    // Issue #2657: route through the process-wide authority
    // aura::core::sandbox::set_mode (the SOLE writer of sandbox mode —
    // atomic + plain enum + CapabilityRegistry + workspace_isolation
    // strict link + provenance_tracker policy). After this call all
    // four stores agree; the per-Evaluator `sandbox_mode_` field and
    // `set_stable_ref_auto_refresh_policy` are per-instance legacy
    // gates that remain below.
    set_mode(static_cast<SandboxMode>(mode));
    // Strict/Restricted also set evaluator sandbox_mode_ so legacy gates engage.
    sandbox_mode_ = (mode != 0);
    // Issue #1877: under sandbox Strict, no silent restamp of
    // gen-stale StableNodeRef (multi-tenant AI self-modify must fail
    // closed rather than auto-refresh). The provenance_tracker policy
    // was already set by the authority (FailOnStale / AutoRefreshOnBoundary);
    // here we only mirror the legacy gate.
    if (mode == 2) {
        set_stable_ref_auto_refresh_policy(false);
        record_fail_on_stale_strict_sandbox();
        record_policy_enforced();
    } else {
        set_stable_ref_auto_refresh_policy(true);
    }
}
std::uint8_t Evaluator::effect_sandbox_mode() const noexcept {
    return static_cast<std::uint8_t>(
        aura::core::capability::g_capability_registry().sandbox_mode.load());
}
std::uint16_t Evaluator::package_process_grant() const noexcept {
    const auto mask = aura::compiler::pkgcap::kPackageCapMask;
    if (package_grant_limited_)
        return static_cast<std::uint16_t>(package_grant_bits_ & mask);
    // Off is the hatch: every package-vocabulary bit is granted. Restricted
    // with no soft session (prod, or a bare file) is io-read only.
    if (effect_sandbox_mode() == 0)
        return mask;
    return aura::compiler::security::kEffectRead;
}
bool Evaluator::deny_package_capability(std::uint16_t req_bits) noexcept {
    const auto mask = aura::compiler::pkgcap::kPackageCapMask;
    const auto relevant = static_cast<std::uint16_t>(req_bits & mask);
    const auto package_depth = eval_ctx().package_depth;
    if (relevant == 0 || package_depth == 0)
        return false;
    std::uint16_t owner = 0;
    bool found = false;
    for (std::uint16_t depth = package_depth; depth > 0; --depth) {
        const auto frame_id = package_frame_at(eval_ctx(), static_cast<std::uint16_t>(depth - 1));
        if (frame_id == 1)
            continue; // std executes as the nearest non-std caller
        owner = frame_id;
        found = true;
        break;
    }
    if (!found || owner < 2 || owner >= package_slots_.size() || !package_slots_[owner].intersect)
        return false;
    const auto& slot = package_slots_[owner];
    const auto missing_decl =
        static_cast<std::uint16_t>(relevant & static_cast<std::uint16_t>(~slot.declared));
    const auto grant = package_process_grant();
    const auto missing_grant =
        static_cast<std::uint16_t>(relevant & static_cast<std::uint16_t>(~grant));
    if (missing_decl == 0 && missing_grant == 0)
        return false;
    const auto denied = missing_decl != 0 ? missing_decl : missing_grant;
    const char* cap_name = aura::compiler::pkgcap::first_package_cap_name(denied);
    char package_name[96];
    const std::size_t raw_len = slot.name.size();
    if (raw_len == 0) {
        std::memcpy(package_name, "package", 7);
        package_name[7] = '\0';
    } else {
        const std::size_t name_len =
            raw_len < sizeof(package_name) - 1 ? raw_len : sizeof(package_name) - 1;
        std::memcpy(package_name, slot.name.data(), name_len);
        package_name[name_len] = '\0';
    }
    if (missing_decl != 0) {
        std::snprintf(g_package_deny, sizeof(g_package_deny),
                      "effect-denied: %s not declared by package %s; hint: add %s to [package] "
                      "capabilities in %s's aura.toml",
                      cap_name, package_name, cap_name, package_name);
    } else {
        std::snprintf(g_package_deny, sizeof(g_package_deny),
                      "effect-denied: %s not granted to package %s; hint: grant %s in the "
                      "application (--grant or the preset in aura.toml)",
                      cap_name, package_name, cap_name);
    }
    bump_capability_denial();
    return true;
}
std::uint16_t Evaluator::bind_loaded_module_package(std::uint8_t kind, std::string name,
                                                    std::uint16_t declared) {
    if (kind == 0)
        return 0;
    if (kind == 1)
        return 1;
    if (package_slots_.size() < 2)
        package_slots_.resize(2);
    const auto masked =
        static_cast<std::uint16_t>(declared & aura::compiler::pkgcap::kPackageCapMask);
    for (std::size_t index = 2; index < package_slots_.size(); ++index) {
        if (package_slots_[index].name != name)
            continue;
        package_slots_[index].declared = masked;
        package_slots_[index].intersect = true;
        return static_cast<std::uint16_t>(index);
    }
    if (package_slots_.size() >= kPackageTableCap)
        return 0; // caller reports package_table_full_message(name)
    PackageSlot slot;
    slot.name = std::move(name);
    slot.declared = masked;
    slot.intersect = true;
    package_slots_.push_back(std::move(slot));
    return static_cast<std::uint16_t>(package_slots_.size() - 1);
}
std::uint16_t Evaluator::initial_package_depth_limit() noexcept {
    // Issue #5819: AURA_PACKAGE_DEPTH_LIMIT=N (1..65535) per process start;
    // anything else keeps the default.
    const char* raw = std::getenv("AURA_PACKAGE_DEPTH_LIMIT");
    if (raw == nullptr || *raw == '\0')
        return kPackageDepthDefault;
    unsigned long value = 0;
    const auto* end = raw + std::strlen(raw);
    const auto [ptr, ec] = std::from_chars(raw, end, value);
    if (ec != std::errc{} || ptr != end || value == 0 || value > 65535UL)
        return kPackageDepthDefault;
    return static_cast<std::uint16_t>(value);
}
std::string Evaluator::package_depth_exceeded_message(std::uint16_t frame_id) const {
    std::string name;
    if (frame_id == 0)
        name = "<root>";
    else if (frame_id == 1)
        name = "<std>";
    else if (frame_id < package_slots_.size() && !package_slots_[frame_id].name.empty())
        name = package_slots_[frame_id].name;
    else
        name = "package";
    return std::format("package-depth-exceeded: package {} at depth {} (limit {}); hint: "
                       "set AURA_PACKAGE_DEPTH_LIMIT to raise it",
                       name, eval_ctx().package_depth, package_depth_limit_);
}
std::string Evaluator::package_table_full_message(std::string_view name) {
    return std::format("package-table-full: package {} (limit {} packages per process)",
                       name.empty() ? std::string_view{"package"} : name, kPackageTableCap - 2);
}
std::uint16_t Evaluator::package_frame_of_closure(std::uint64_t closure_id) const noexcept {
    const auto cid = static_cast<ClosureId>(closure_id);
    const auto shard_index = closures_shard_index(cid);
    std::shared_lock<std::shared_mutex> lock(closures_shards_[shard_index].mu);
    const auto found = closures_shards_[shard_index].map.find(cid);
    if (found == closures_shards_[shard_index].map.end() ||
        !found->second.lifetime_valid_for_views())
        return 0;
    return found->second.package_frame;
}
std::string Evaluator::frozen_package_of_binding(std::string_view name) {
    if (name.empty() || package_slots_.size() <= 2)
        return {};
    auto bound = top_env().lookup_binding(name);
    if (!bound)
        return {};
    types::EvalValue value = *bound;
    if (types::is_cell(value)) {
        const auto cell = types::as_cell_id(value);
        if (cell >= cells().size())
            return {};
        value = cells()[cell];
    }
    if (!types::is_closure(value))
        return {};
    const std::uint16_t owner = package_frame_of_closure(types::as_closure_id(value));
    if (owner < 2 || owner >= package_slots_.size())
        return {};
    return package_slots_[owner].name;
}
std::string Evaluator::take_effect_deny_message(std::uint16_t req_bits, std::string_view op) {
    if (g_package_deny[0] != '\0') {
        std::string message(g_package_deny);
        g_package_deny[0] = '\0';
        return message;
    }
    // Issue #6257: multi-bit requirements (e.g. agent:* -> Mutate | MacroSelfEvo)
    // must report the bit(s) actually missing for this tenant, not a bit that is
    // already granted (such as Mutate under --preset dev).
    std::uint16_t missing_bits = req_bits;
    if (req_bits != 0 && (req_bits & (req_bits - 1)) != 0) {
        auto& reg = ::aura::core::capability::g_capability_registry();
        std::scoped_lock lk(reg.mtx);
        const auto granted =
            static_cast<std::uint16_t>(reg.effects_effective_for(capability_tenant_id_));
        const auto diff = static_cast<std::uint16_t>(req_bits & ~granted);
        if (diff != 0)
            missing_bits = diff;
    }
    return aura::compiler::security::format_deny_reason(missing_bits, capability_tenant_id_, op);
}
// Issue #2076: unified Agent-readable deny reason formatter.
// Shape: "effect-denied: <EffectName> not granted tenant=<id> op=<op>"
// Stable string literal so Agents can parse / grep / dashboard.
static const char* effect_name_str(std::uint16_t effect_bits) noexcept {
    if (effect_bits & aura::compiler::security::kEffectMutate)
        return "mutate";
    if (effect_bits & aura::compiler::security::kEffectFfi)
        return "ffi";
    if (effect_bits & aura::compiler::security::kEffectNetwork)
        return "network";
    if (effect_bits & aura::compiler::security::kEffectExec)
        return "exec";
    if (effect_bits & aura::compiler::security::kEffectRender)
        return "render";
    if (effect_bits & aura::compiler::security::kEffectWrite)
        return "write";
    if (effect_bits & aura::compiler::security::kEffectRead)
        return "read";
    if (effect_bits & aura::compiler::security::kEffectMacroSelfEvo)
        return "macro-self-evo";
    if (effect_bits & aura::compiler::security::kEffectTenantAdmin)
        return "tenant-admin";
    if (effect_bits & aura::compiler::security::kEffectSyscall)
        return "syscall";
    return "unknown";
}
// format_deny_reason is header-inline in security_capabilities.h (#2076).
// Do NOT reopen `namespace aura::compiler::security` here while inside
// `namespace aura::compiler` — that creates the bogus nested path
// aura::compiler::aura::compiler::security (module ODR / link break).
// Issue #2076: production default Restricted sandbox + env override.
// Reads AURA_SANDBOX env var:
//   "off"        → set_effect_sandbox_mode(0) (legacy Off behavior)
//   "strict"     → set_effect_sandbox_mode(2)
//   "restricted" / unset / other → set_effect_sandbox_mode(1) (default Restricted)
//
// Call this early in main() / service startup so production deploys
// default to Restricted (the open-by-default gap closed by #2076).
// Dev/test fixtures call set_effect_sandbox_mode(0) explicitly to
// restore Off behavior.
void Evaluator::apply_env_sandbox() noexcept {
    // Issue #2053: full production security bundle (sandbox + audit + WAL).
    // Relative security:: is correct inside namespace aura::compiler.
    security::apply_production_security_defaults();
    // Mirror process-wide mode onto this Evaluator (sandbox_mode_, Strict link).
    const auto mode = static_cast<std::uint8_t>(
        ::aura::core::capability::g_capability_registry().sandbox_mode.load());
    set_effect_sandbox_mode(mode);
    // Issue #2150: if production enabled WAL (env path OR forced multi-tenant
    // / Strict default dir), attach this Evaluator's ring + replay SecurityEvent.
    if (::aura::core::audit_wal::g_mutation_audit_wal().is_enabled()) {
        auto dir = ::aura::core::audit_wal::g_mutation_audit_wal().directory();
        if (dir.empty()) {
            // Fallback: re-resolve from env / default (same as force policy).
            dir = ::aura::core::audit_wal::resolve_mutation_audit_wal_dir();
        }
        if (!dir.empty())
            (void)enable_mutation_audit_wal(dir);
    }
}
// Issue #1566: multi-tenant workspace isolation bridge.
// Issue #2659: ONLY the Evaluator-local principal is set — the process-global
// WorkspaceIsolationPolicy::current is no longer written, so multiple
// Evaluators / concurrent fibers in one process no longer race on a
// single "current tenant" (see #2659 audit). Cross-grant table remains
// process-global (shared policy).
void Evaluator::set_tenant_principal(std::uint64_t tenant_id, std::string_view /*name*/,
                                     bool allow_cross) noexcept {
    // Issue #3010: production same-tenant self-grant of the isolation
    // bypass flag requires TenantAdmin / wildcard / capability. Soft/Off
    // (sandbox_mode_ == 0 && effect_sandbox_mode() == 0) short-circuits
    // before any privilege lookup (AC3: zero extra cost).
    bool stored = false;
    if (allow_cross) {
        const bool force_bind = sandbox_mode_ != 0 || effect_sandbox_mode() != 0;
        if (force_bind) {
            // Issue #3411: drop the standalone has_capability(kCapWildcard)
            // arm. kCapWildcard持卡不算 TA per #3144 — effects_for strip
            // removes TA+MSE from a wildcard-only holder.
            // Issue #3995: hold mtx across TA check + flag store (TOCTOU vs
            // concurrent revoke). kCapCapability maps to TenantAdmin bits.
            auto& reg = ::aura::core::capability::g_capability_registry();
            std::scoped_lock<std::mutex> lock(reg.mtx);
            const auto caller_mid = typed_audit::join_audit_and_se_mid(0);
            const bool privileged =
                !reg.holds_wildcard_only_locked(capability_tenant_id_) &&
                ::aura::core::capability::has_effect(
                    reg.effects_effective_for_locked(capability_tenant_id_, caller_mid),
                    ::aura::core::capability::Effect::TenantAdmin);
            if (!privileged) {
                using ::aura::core::security_event::SecurityEventKind;
                using ::aura::core::security_event_wal::emit_security_event_durable;
                using ::aura::core::workspace_isolation::g_tenant_isolation_metrics;
                const auto epoch = ::aura::core::current_mutation_epoch();
                const auto mid = production_deny_se_mid(); // #3801: epoch=0 → mid=0
                const auto fid =
                    static_cast<std::int64_t>(::aura::core::capability::effect_fiber_id_or(
                        static_cast<std::uint32_t>(aura_fiber_current_id())));
                g_tenant_isolation_metrics().allow_cross_tenant_deny_total.fetch_add(
                    1, std::memory_order_relaxed);
                bump_capability_denial();
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant_id, mid, epoch,
                                            /*effect_bits=*/0, "set-tenant-principal",
                                            "allow-cross-needs-tenant-admin",
                                            /*denied=*/true, fid);
                capability_tenant_id_ = tenant_id;
                // Issue #4279: the principal changed even though the
                // allow-cross flag was refused. Quota TLS follows it.
                bind_quota_tls_to_principal(force_bind, tenant_id);
                return; // refuse the flag — leave allow_cross_tenant_ unchanged
            }
            capability_tenant_id_ = tenant_id;
            allow_cross_tenant_ = true;
            stored = true;
        }
    }
    if (!stored) {
        capability_tenant_id_ = tenant_id;
        allow_cross_tenant_ = allow_cross;
    }
    // Issue #3630: per-Evaluator principal authority is the multi-tenant
    // detection point. A SECOND distinct non-zero principal under
    // Restricted/Strict without AURA_MULTI_TENANT means the deployment is
    // multi-tenant-undeclared: record it (counter + one posture SE) and
    // arm the dark fences idempotently in capture -> fiber -> env order
    // (#2705 / #2937 / #3365 — monotonic, never un-armed mid-process).
    // AURA_MT_AUTODETECT=0 keeps legacy behavior (dark but observable via
    // query:security-posture). Soft/Off never records (zero-cost, AC4).
    if (tenant_id != 0 && !::aura::core::provenance::multi_tenant_env_active() &&
        (sandbox_mode_ != 0 || effect_sandbox_mode() != 0)) {
        const auto prev = ::aura::core::provenance::g_last_seen_nonzero_principal().exchange(
            tenant_id, std::memory_order_acq_rel);
        if (prev != 0 && prev != tenant_id) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            using ::aura::core::workspace_isolation::g_tenant_isolation_metrics;
            g_tenant_isolation_metrics().undeclared_multi_tenant_detected_total.fetch_add(
                1, std::memory_order_relaxed);
            if (::aura::core::provenance::g_undeclared_mt_se_emitted().exchange(
                    1, std::memory_order_acq_rel) == 0) {
                const auto epoch = ::aura::core::current_mutation_epoch();
                const auto mid = production_deny_se_mid(); // #3801: epoch=0 → mid=0
                const auto fid =
                    static_cast<std::int64_t>(::aura::core::capability::effect_fiber_id_or(
                        static_cast<std::uint32_t>(aura_fiber_current_id())));
                emit_security_event_durable(SecurityEventKind::PostureObserve, tenant_id, mid,
                                            epoch, /*effect_bits=*/0, "set-tenant-principal",
                                            "undeclared-multi-tenant-armed", /*denied=*/false, fid);
            }
            if (!::aura::core::provenance::mt_autodetect_disabled()) {
                // Arm order (issue fix shape): capture -> fiber -> env flag.
                ::aura::core::provenance::set_hard_capture_tenant(true);
                ::aura::core::capability::g_capability_registry().set_hard_fiber_isolation(true);
                ::aura::core::provenance::set_multi_tenant_env_active(true);
                ::aura::core::provenance::g_undeclared_mt_armed_flag().store(
                    1, std::memory_order_release);
                ::aura::core::resource_quota::refresh_quota_per_tenant_cache();
            }
        }
    }
    // Issue #4279: in-process consume/check reads current_quota_tenant().
    // A principal switch that leaves the previous bucket (or tenant 0)
    // charges the wrong ResourceQuota map. Restricted/Strict + per-tenant
    // map only. Soft/Off and a dark map skip (zero extra).
    bind_quota_tls_to_principal(sandbox_mode_ != 0 || effect_sandbox_mode() != 0, tenant_id);
}
// Issue #2055: RAII TenantScope — snapshot principal at fiber entry so a
// stolen / resumed fiber cannot silently keep another tenant's principal.
// Issue #2659: snapshot/restore the Evaluator-local fields only — no
// process-global writes (multi-Evaluator race).
Evaluator::TenantScope::TenantScope(Evaluator& ev, std::uint64_t tenant_id, std::string_view name,
                                    bool allow_cross) noexcept
    : ev_(&ev)
    , alive_(ev.tenant_scope_alive_)
    , prev_tenant_(ev.capability_tenant_id())
    , prev_allow_cross_(ev.allow_cross_tenant_)
    , scope_tenant_(tenant_id)
    , scope_mid_(aura::serve::current_fiber_session_mid())
    , fiber_id_(static_cast<std::uint32_t>(aura_fiber_current_id()))
    , active_(true) {
    // Issue #3458: bind the cascade-revoke key at enter — the principal
    // being entered (scope_tenant_) and the session mid live at enter
    // (fiber session mid if a boundary stamped one, else the current
    // Mutation epoch). The epoch may bump inside the scope
    // (M_live != M_enter); release must key M_enter, not M_live.
    if (scope_mid_ == 0)
        scope_mid_ = ::aura::core::current_mutation_epoch();
    // Issue #4279: snapshot before set_tenant_principal rebinds quota TLS.
    prev_quota_tenant_ = ::aura::core::resource_quota::current_quota_tenant();
    ev.set_tenant_principal(tenant_id, name, allow_cross);
}
Evaluator::TenantScope::~TenantScope() noexcept {
    release();
}
void Evaluator::TenantScope::release() noexcept {
    if (!active_ || !ev_)
        return;
    if (alive_ && !alive_->load(std::memory_order_acquire)) {
        active_ = false;
        return;
    }
    // Issue #3458: cascade-revoke SessionBound grants bound to the SCOPE
    // principal (scope_tenant_) keyed at the mid captured at enter
    // (scope_mid_) — not (prev_tenant_, live epoch). Issue #3142 froze the
    // wrong tuple as AC1: it missed grants issued for the entered tenant
    // and keyed the live Mutation epoch (which may have bumped inside the
    // scope), leaving the scope tenant's Mutate sticky past scope exit
    // and risking collateral revoke of the previous principal's
    // unrelated session grants. fiber_id_ captured at ctor.
    // Issue #3207: Restricted/Strict always take registry mtx and restore
    // principal under that same lock so a concurrent Evaluator cannot
    // consume a grant after this scope's principal is visible again.
    // Soft/Off + capability_live_session_grants == 0: zero-cost (no lock).
    // Use _locked sibling — std::mutex is non-recursive (nested lock_guard
    // on the public wrapper deadlocked the live-residual path).
    using namespace ::aura::core::capability;
    auto& reg = g_capability_registry();
    auto& met = g_capability_effect_metrics();
    const auto mode = reg.sandbox_mode.load(std::memory_order_acquire);
    const bool production =
        mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict;
    const bool have_live = met.capability_live_session_grants.load(std::memory_order_relaxed) != 0;
    if (scope_mid_ != 0 && (production || have_live)) {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        (void)reg.revoke_session_grants_for_locked(scope_tenant_, scope_mid_, fiber_id_,
                                                   "scope-dtor-cascade");
        // Issue #4430: retire this principal's write-side strings for the
        // same mid. Unfiltered retire stays on outermost exit and fiber
        // join. Soft/Off records no session rows, so this is a no-op there.
        // Does not take the registry mutex.
        ev_->retire_session_string_caps_for_principal(scope_mid_, scope_tenant_);
        // Restore prior principal under the same lock (#3207 happens-before).
        ev_->set_capability_tenant_id(prev_tenant_);
        ev_->allow_cross_tenant_ = prev_allow_cross_;
        // Issue #4279: release does not call set_tenant_principal, so the
        // quota TLS bound at enter would otherwise stick. Restore the
        // enter snapshot. Soft/Off and a dark map no-op.
        bind_quota_tls_to_principal(production, prev_quota_tenant_);
        active_ = false;
        return;
    }
    // Restore prior principal (name empty → keep id only).
    // Issue #2659: Evaluator-local only — no global write.
    ev_->set_capability_tenant_id(prev_tenant_);
    ev_->allow_cross_tenant_ = prev_allow_cross_;
    // Issue #4279: same quota-TLS restore as the locked path.
    bind_quota_tls_to_principal(production, prev_quota_tenant_);
    active_ = false;
}
void Evaluator::grant_cross_tenant_access(std::uint64_t from_tenant, std::uint64_t to_tenant,
                                          std::uint16_t effect_bits) noexcept {
    using namespace ::aura::core::workspace_isolation;
    // Issue #3086: fence moved into WorkspaceIsolationPolicy::grant_cross_tenant
    // (the SSOT method). Evaluator wrapper is now a thin stamp+call —
    // no second policy, no double-count of deny metrics.
    // Issue #3145 AC2: forward this Evaluator's `capability_tenant_id_`
    // (the per-Evaluator principal restored by TenantScope) as the explicit
    // caller principal to the SSOT helper. The SSOT helper
    // `try_grant_cross_tenant_privileged` previously resolved the caller
    // via the process-global `default_tenant`, which is almost always 0
    // under multi-Evaluator production. The helper takes the registry mtx
    // and reads `effects_for_locked(caller_principal)` so a concurrent
    // revoke of TenantAdmin from another Evaluator / fiber cannot race
    // past the fence (TOCTOU closure — #3126). Soft/Off stays zero-cost
    // (the SSOT helper short-circuits before any lock or principal load).
    g_workspace_isolation().grant_cross_tenant(from_tenant, to_tenant, effect_bits,
                                               capability_tenant_id_);
}
bool Evaluator::check_workspace_isolation(std::uint64_t target_tenant, std::uint64_t ref_tenant,
                                          std::uint16_t required_effects,
                                          std::string_view op) noexcept {
    // Issue #1566: workspace isolation bridge. Use explicit `using`
    // declarations with `::aura::core::` (absolute path) because we're
    // inside namespace `aura::compiler` and `aura::core::` would
    // otherwise resolve as nested (`aura::compiler::aura::core::`)
    // which doesn't exist.
    using ::aura::core::capability::EffectSandboxMode;
    using ::aura::core::capability::g_capability_registry;
    using ::aura::core::sandbox::is_strict;
    using ::aura::core::workspace_isolation::check_boundary;
    using ::aura::core::workspace_isolation::g_workspace_isolation;
    using ::aura::core::workspace_isolation::IsolationRefProvenance;
    const auto target = target_tenant != 0 ? target_tenant : capability_tenant_id_;
    const auto mode = effect_sandbox_mode();
    const bool strict = mode == 2 || is_strict() || g_workspace_isolation().strict_sandbox_linked;
    // Issue #2385: Restricted (mode 1 or registry Restricted) must deny
    // side-effects when principal is unset — production default footgun.
    const bool restricted =
        mode == 1 || g_capability_registry().sandbox_mode == EffectSandboxMode::Restricted;
    IsolationRefProvenance prov{};
    prov.tenant_id = ref_tenant;
    // Issue #2659: caller_principal + allow_cross_tenant come from this
    // Evaluator (per-instance) — the process-global `current` is no
    // longer read by check_boundary_ex. Multi-Evaluator co-location no
    // longer races on a single principal.
    const bool ok =
        check_boundary(capability_tenant_id_, target, &prov, allow_cross_tenant_, required_effects,
                       strict, op, restricted, []() noexcept { return production_deny_se_mid(); });
    if (!ok) {
        bump_capability_denial();
        // Issue #3669: stamp the Agent-visible error with the SAME reason
        // the IsolationDeny SE carries (single source:
        // isolation_deny_reason) so resolve_stamped does not invent a
        // second string (AC6 no dual-track).
        char iso_reason_buf[64];
        last_mutate_error_ = std::string(op) + ": " +
                             g_workspace_isolation().isolation_deny_reason(
                                 capability_tenant_id_, ref_tenant, iso_reason_buf);
        // Issue #2388: IsolationDeny SecurityEvent + WAL dual-written from
        // WorkspaceIsolationPolicy::record_audit (single path — AC2 no
        // double-count). Reasons (unset-principal / unstamped-ref /
        // ref-tenant) stamped there; mid = TypedMid-then-epoch (#3801/#2156).
        // Keep TypedMutationAudit only.
        using ::aura::core::security_event::kIsolationAuditMidIssue;
        using ::aura::core::security_event::kSecurityAuditFoldIssue;
        (void)kIsolationAuditMidIssue;
        (void)kSecurityAuditFoldIssue;
        const auto fiber = static_cast<std::int64_t>(aura_fiber_current_id());
        const auto epoch = ::aura::core::current_mutation_epoch();
        const auto mid = production_deny_se_mid(); // #3801: epoch=0 → mid=0
        // Issue #4052: Typed correlated row epoch = Mutation epoch.
        typed_audit::capture_security_correlated_audit(mid, op, epoch, /*denied=*/true,
                                                       /*target_node=*/0, fiber,
                                                       capability_tenant_id()); // Issue #3903
    }
    return ok;
}
bool Evaluator::tenant_stamps_observable() const noexcept {
    // Issue #4747: exactly the readers' gate — inrange_slot_tenant_allows (the
    // pair/vector cross-tenant face) and the string/hash gates all return before
    // reading a stamp unless the effect sandbox is on the production face. If
    // this is false the stamp arrays are write-only, so the mint path skips the
    // write (see note_inrange_pair_mint).
    const auto mode = effect_sandbox_mode();
    return mode != 0 || ::aura::core::sandbox::is_strict() ||
           ::aura::core::provenance::multi_tenant_env_active();
}
bool Evaluator::inrange_slot_tenant_allows(std::size_t idx, bool vector_heap,
                                           std::uint16_t required_effects,
                                           std::string_view op) noexcept {
    // Issue #4298: same production face as the #4057 g_pair_slots arm.
    // Soft/Off returns before either per-evaluator stamp array is read.
    const auto mode = effect_sandbox_mode();
    const bool prod = mode != 0 && (mode == 2 || ::aura::core::sandbox::is_strict() ||
                                    ::aura::core::provenance::multi_tenant_env_active());
    if (!prod)
        return true;
    const auto& stamps = vector_heap ? vector_slot_tenants_ : pair_slot_tenants_;
    // 0 (or a short array) is a slot that never went through cons/list/vector
    // mint. Those internal pairs stay on the historical in-range path so a
    // non-zero tenant can still car its own unstamped lists. A real mint
    // stores tenant+1, so a tenant-0 cons is owner 0 and refuses a non-zero
    // caller — the same fail-closed shape as an unstamped g_pair_slots entry.
    // Issue #4656: rec == 0 (or a short array) means 'this slot never went
    // through cons/list/vector mint — owner unknown', not 'historical
    // internal pair'. On the production face an unknown owner fails closed
    // for every non-kernel principal; tenant 0 is the kernel principal and
    // keeps the documented single-tenant posture. A real mint stores
    // tenant+1, so rec == 0 can only mean 'unstamped', never tenant 0.
    const auto rec = (idx < stamps.size()) ? stamps.get(idx) : std::uint64_t{0};
    if (rec == 0) {
        if (capability_tenant_id_ == 0)
            return true;
        // Ride the existing IsolationDeny path: ref_tenant 0 selects the
        // unstamped-ref reason (one record_audit, no new metric key).
        (void)check_workspace_isolation(capability_tenant_id_, /*ref_tenant=*/0, required_effects,
                                        op);
        return false;
    }
    const auto owner = rec - 1;
    if (owner == capability_tenant_id_)
        return true;
    (void)check_workspace_isolation(capability_tenant_id_, owner, required_effects, op);
    return false;
}
bool Evaluator::inrange_string_tenant_allows(std::size_t idx, std::uint16_t required_effects,
                                             std::string_view op) noexcept {
    // Issue #4428: same production face and encoding as the #4298 pair mint.
    // Soft/Off returns before string_slot_tenants_ is read. A short array or
    // a 0 record is a slot that never went through push_string_heap / the
    // user string constructors; those stay on the historical fill path.
    // A real intern stores tenant+1, so a tenant-0 string refuses a non-zero
    // caller. Mismatch audits and leaves the bytes to the caller.
    const auto mode = effect_sandbox_mode();
    const bool prod = mode != 0 && (mode == 2 || ::aura::core::sandbox::is_strict() ||
                                    ::aura::core::provenance::multi_tenant_env_active());
    if (!prod)
        return true;
    if (idx >= string_slot_tenants_.size())
        return true;
    const std::uint64_t rec = string_slot_tenants_.get(idx);
    if (rec == 0)
        return true;
    const auto owner = rec - 1;
    if (owner == capability_tenant_id_)
        return true;
    (void)check_workspace_isolation(capability_tenant_id_, owner, required_effects, op);
    return false;
}
bool Evaluator::tw_closure_tenant_allows(ClosureId id, std::uint16_t required_effects,
                                         std::string_view op) noexcept {
    // Issue #4428: closure:free! on a closure value. Same face as the string
    // mint. The int-id path stays in aura_free_closure_checked. Soft/Off
    // returns before the stamp vector is read. 0 = never stamped (allow).
    // The mutex is dropped before the audit so record_audit cannot re-enter
    // a closures shard under it.
    const auto mode = effect_sandbox_mode();
    const bool prod = mode != 0 && (mode == 2 || ::aura::core::sandbox::is_strict() ||
                                    ::aura::core::provenance::multi_tenant_env_active());
    if (!prod)
        return true;
    std::uint64_t rec = 0;
    {
        std::scoped_lock<std::mutex> lk(closure_slot_tenants_mu_);
        if (auto it = closure_slot_tenants_.find(id); it != closure_slot_tenants_.end())
            rec = it->second;
    }
    if (rec == 0)
        return true;
    const auto owner = rec - 1;
    if (owner == capability_tenant_id_)
        return true;
    (void)check_workspace_isolation(capability_tenant_id_, owner, required_effects, op);
    return false;
}
// Issue #3802 / #4399: arm predicate shared with check_tenant_host_path.
// Strict, or Restricted + (hard-capture or AURA_MULTI_TENANT). Soft/Off
// and single-tenant Restricted stay false. Mode ladder is the one the
// gate already used — extracted so a passthrough-vs-active caller cannot
// drift from the deny decision.
bool Evaluator::host_path_policy_active() const noexcept {
    using ::aura::compiler::security::tenant_host_path_policy_active;
    using ::aura::core::capability::EffectSandboxMode;
    using ::aura::core::capability::g_capability_registry;
    using ::aura::core::provenance::hard_capture_tenant_active;
    using ::aura::core::provenance::multi_tenant_env_active;
    using ::aura::core::sandbox::is_strict;
    std::uint8_t mode = effect_sandbox_mode();
    if (mode != 2 && is_strict())
        mode = 2;
    if (mode != 2 && g_capability_registry().sandbox_mode == EffectSandboxMode::Strict)
        mode = 2;
    if (mode == 0 && g_capability_registry().sandbox_mode == EffectSandboxMode::Restricted)
        mode = 1;
    const bool mt = hard_capture_tenant_active() || multi_tenant_env_active();
    return tenant_host_path_policy_active(mode, mt);
}
// Issue #3802: host FS path-prefix isolation for EXEMPT_2ARG write-file /
// sys-* under Restricted+MT / Strict. Soft/Off / single-tenant Restricted
// passthrough (AC2). Cross-tenant / escape → IsolationDeny SE reason
// tenant-path-escape + zero write (AC1). EXEMPT_2ARG inventory unchanged (AC3).
bool Evaluator::check_tenant_host_path(std::string_view path, std::string& out_resolved,
                                       std::string_view op) noexcept {
    using ::aura::compiler::security::kEffectWrite;
    using ::aura::compiler::security::kTenantPathEscapeReason;
    using ::aura::compiler::security::resolve_tenant_host_path;
    using ::aura::compiler::security::tenant_host_root_for;
    using ::aura::compiler::security::tenant_path_has_symlink_component;
    using ::aura::compiler::security::TenantHostPathVerdict;
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    out_resolved.clear();
    const bool active = host_path_policy_active();
    auto result = resolve_tenant_host_path(path, capability_tenant_id_, active);
    // Issue #4380: O_NOFOLLOW guards only the FINAL path component — refuse
    // symlink components BELOW the tenant root (fail-closed, no follow) so
    // a pre-placed `e -> /etc` cannot turn relative `e/passwd` into a host
    // read/write; the deny joins the same IsolationDeny row below.
    if (result.verdict == TenantHostPathVerdict::Resolved &&
        tenant_path_has_symlink_component(result.resolved,
                                          tenant_host_root_for(capability_tenant_id_))) {
        result.verdict = TenantHostPathVerdict::Deny;
    }
    if (result.verdict == TenantHostPathVerdict::Passthrough) {
        out_resolved.assign(path.begin(), path.end());
        return true;
    }
    if (result.verdict == TenantHostPathVerdict::Resolved) {
        out_resolved = result.resolved;
        return true;
    }
    // Deny — auditable IsolationDeny SE, zero write.
    bump_capability_denial();
    last_mutate_error_ = std::string(op) + ": " + kTenantPathEscapeReason;
    const auto epoch = ::aura::core::current_mutation_epoch();
    const auto mid = production_deny_se_mid();
    const auto fiber = static_cast<std::int64_t>(aura_fiber_current_id());
    emit_security_event_durable(SecurityEventKind::IsolationDeny, capability_tenant_id_, mid, epoch,
                                static_cast<std::uint16_t>(kEffectWrite), op,
                                kTenantPathEscapeReason, /*denied=*/true, fiber);
    // Issue #3994 / #3903: Typed correlate tenant matches the IsolationDeny
    // SE (capability_tenant_id_). Default 0 omitted the filter axis.
    // Issue #4052: Typed correlated row epoch = Mutation epoch.
    typed_audit::capture_security_correlated_audit(mid, op, epoch, /*denied=*/true,
                                                   /*target_node=*/0, fiber, capability_tenant_id_);
    return false;
}
// Issue #5212: same IsolationDeny row as the lexical fence above. Kept as
// its own function so an openat2 / mkdirat refusal (the lstat/open race)
// audits without moving the tokens the #4380 gate body cites.
void Evaluator::note_tenant_path_escape(std::string_view op_name) noexcept {
    using ::aura::compiler::security::kEffectWrite;
    using ::aura::compiler::security::kTenantPathEscapeReason;
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    bump_capability_denial();
    last_mutate_error_ = std::string(op_name) + ": " + kTenantPathEscapeReason;
    const auto epoch = ::aura::core::current_mutation_epoch();
    const auto mid = production_deny_se_mid();
    const auto fiber = static_cast<std::int64_t>(aura_fiber_current_id());
    emit_security_event_durable(SecurityEventKind::IsolationDeny, capability_tenant_id_, mid, epoch,
                                static_cast<std::uint16_t>(kEffectWrite), op_name,
                                kTenantPathEscapeReason,
                                /*denied=*/true, fiber);
    typed_audit::capture_security_correlated_audit(mid, op_name, epoch, /*denied=*/true,
                                                   /*target_node=*/0, fiber, capability_tenant_id_);
}
int Evaluator::open_tenant_host_fd(std::string_view resolved, int flags, unsigned mode,
                                   std::string_view op_name) noexcept {
    using ::aura::compiler::security::open_tenant_root_dirfd;
    using ::aura::compiler::security::open_under_tenant_root;
    using ::aura::compiler::security::tenant_fd_errno_is_escape;
    using ::aura::compiler::security::tenant_host_root_for;
    using ::aura::compiler::security::tenant_rel_under_root;
    const auto root = tenant_host_root_for(capability_tenant_id_);
    std::string rel;
    if (!tenant_rel_under_root(resolved, root, rel)) {
        note_tenant_path_escape(op_name);
        errno = EPERM;
        return -1;
    }
    const int root_fd = open_tenant_root_dirfd(root, /*create=*/false);
    if (root_fd < 0) {
        const int err = errno;
        if (tenant_fd_errno_is_escape(err))
            note_tenant_path_escape(op_name);
        errno = err;
        return -1;
    }
    const int fd = open_under_tenant_root(root_fd, rel, flags, static_cast<mode_t>(mode));
    const int err = errno;
    ::close(root_fd);
    if (fd < 0 && tenant_fd_errno_is_escape(err))
        note_tenant_path_escape(op_name);
    errno = err;
    return fd;
}
int Evaluator::mkdir_tenant_host(std::string_view resolved, std::string_view op_name) noexcept {
    using ::aura::compiler::security::mkdir_under_tenant_root;
    using ::aura::compiler::security::open_tenant_root_dirfd;
    using ::aura::compiler::security::tenant_fd_errno_is_escape;
    using ::aura::compiler::security::tenant_host_root_for;
    using ::aura::compiler::security::tenant_rel_under_root;
    const auto root = tenant_host_root_for(capability_tenant_id_);
    std::string rel;
    if (!tenant_rel_under_root(resolved, root, rel)) {
        note_tenant_path_escape(op_name);
        errno = EPERM;
        return -1;
    }
    const int root_fd = open_tenant_root_dirfd(root, /*create=*/true);
    if (root_fd < 0) {
        const int err = errno;
        if (tenant_fd_errno_is_escape(err))
            note_tenant_path_escape(op_name);
        errno = err;
        return -1;
    }
    const int rc = mkdir_under_tenant_root(root_fd, rel, 0755);
    const int err = errno;
    ::close(root_fd);
    if (rc != 0 && tenant_fd_errno_is_escape(err))
        note_tenant_path_escape(op_name);
    errno = err;
    return rc;
}
int Evaluator::unlink_tenant_host(std::string_view resolved, std::string_view op_name) noexcept {
    using ::aura::compiler::security::open_tenant_root_dirfd;
    using ::aura::compiler::security::tenant_fd_errno_is_escape;
    using ::aura::compiler::security::tenant_host_root_for;
    using ::aura::compiler::security::tenant_rel_under_root;
    using ::aura::compiler::security::unlink_under_tenant_root;
    const auto root = tenant_host_root_for(capability_tenant_id_);
    std::string rel;
    if (!tenant_rel_under_root(resolved, root, rel)) {
        note_tenant_path_escape(op_name);
        errno = EPERM;
        return -1;
    }
    const int root_fd = open_tenant_root_dirfd(root, /*create=*/false);
    if (root_fd < 0) {
        const int err = errno;
        if (tenant_fd_errno_is_escape(err))
            note_tenant_path_escape(op_name);
        errno = err;
        return -1;
    }
    const int rc = unlink_under_tenant_root(root_fd, rel);
    const int err = errno;
    ::close(root_fd);
    if (rc < 0 && tenant_fd_errno_is_escape(err))
        note_tenant_path_escape(op_name);
    errno = err;
    return rc;
}
// Issue #4233: exec-face tenant FS jail for shell / command-output — mirror
// check_tenant_host_path (#3802) under the same policy predicate (no second
// capability model). Soft/Off / single-tenant Restricted passthrough (AC2
// parity). Active + absolute / ".." / expansion-escape command tokens →
// IsolationDeny SE (reason tenant-path-escape), zero exec; allow carries
// out_jail_root = tenant root for the post-fork child chdir (relative-only
// contract). The deny joins mid+tenant+fiber+epoch like every other
// IsolationDeny row; the exec face stamps kEffectExec.
bool Evaluator::check_tenant_exec_jail(std::string_view cmd, std::string& out_jail_root,
                                       std::string_view op) noexcept {
    using ::aura::compiler::security::kEffectExec;
    using ::aura::compiler::security::kTenantPathEscapeReason;
    using ::aura::compiler::security::resolve_tenant_host_path;
    using ::aura::compiler::security::tenant_exec_cmd_escapes_root;
    using ::aura::compiler::security::tenant_host_path_policy_active;
    using ::aura::compiler::security::TenantHostPathVerdict;
    using ::aura::core::capability::EffectSandboxMode;
    using ::aura::core::capability::g_capability_registry;
    using ::aura::core::provenance::hard_capture_tenant_active;
    using ::aura::core::provenance::multi_tenant_env_active;
    using ::aura::core::sandbox::is_strict;
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    out_jail_root.clear();
    std::uint8_t mode = effect_sandbox_mode();
    if (mode != 2 && is_strict())
        mode = 2;
    if (mode != 2 && g_capability_registry().sandbox_mode == EffectSandboxMode::Strict)
        mode = 2;
    if (mode == 0 && g_capability_registry().sandbox_mode == EffectSandboxMode::Restricted)
        mode = 1;
    const bool mt = hard_capture_tenant_active() || multi_tenant_env_active();
    if (!tenant_host_path_policy_active(mode, mt))
        return true; // Soft/Off / single-tenant Restricted — exec passthrough.
    // Deny body mirrors check_tenant_host_path (#3802) with the exec effect
    // face; the Typed correlate row stamps the caller tenant (#3994 shape).
    const auto deny = [&]() {
        bump_capability_denial();
        last_mutate_error_ = std::string(op) + ": " + kTenantPathEscapeReason;
        const auto epoch = ::aura::core::current_mutation_epoch();
        const auto mid = production_deny_se_mid();
        const auto fiber = static_cast<std::int64_t>(aura_fiber_current_id());
        emit_security_event_durable(SecurityEventKind::IsolationDeny, capability_tenant_id_, mid,
                                    epoch, static_cast<std::uint16_t>(kEffectExec), op,
                                    kTenantPathEscapeReason, /*denied=*/true, fiber);
        typed_audit::capture_security_correlated_audit(mid, op, epoch, /*denied=*/true,
                                                       /*target_node=*/0, fiber,
                                                       capability_tenant_id_);
    };
    // Jail root for the child chdir; "." resolves to the tenant root.
    const auto root = resolve_tenant_host_path(".", capability_tenant_id_, /*policy_active=*/true);
    if (root.verdict != TenantHostPathVerdict::Resolved) {
        deny(); // tenant 0 / no root — fail closed like the write face.
        return false;
    }
    if (tenant_exec_cmd_escapes_root(cmd)) {
        deny();
        return false;
    }
    // Issue #4413: chdir is not a filesystem jail. A scanner-clean command
    // can build a host path after exec. Refuse the exec on this same
    // IsolationDeny row when Landlock or the stat notifier is unavailable,
    // or the tenant root's final component is a symlink / not a directory.
    // ENOENT stays an allow — the child chdir fails before exec (#4233 AC3).
    using ::aura::compiler::security::tenant_exec_fs_jail_preflight;
    using ::aura::compiler::security::TenantExecFsJailPreflight;
    if (tenant_exec_fs_jail_preflight(root.resolved.c_str()) == TenantExecFsJailPreflight::Deny) {
        deny();
        return false;
    }
    out_jail_root = root.resolved;
    return true;
}
// Issue #4382: http-* scheme jail for http-get / http-post — mirrors
// check_tenant_exec_jail under the same #3802 policy predicate (no
// second capability model). Soft/Off / single-tenant Restricted
// passthrough (AC2 parity). Active + non-http(s) scheme (file://,
// ftp://, …) → IsolationDeny SE (reason tenant-path-escape, kEffectNetwork
// face, Typed correlate), zero perform / zero exec. Redirects onto
// refused schemes are additionally blocked inside libcurl
// (CURLOPT_REDIR_PROTOCOLS) and the curl CLI (--proto-redir) — this gate
// denies the entry before any perform.
bool Evaluator::check_tenant_http_scheme(std::string_view url, std::string_view op) noexcept {
    using ::aura::compiler::security::kEffectNetwork;
    using ::aura::compiler::security::kTenantPathEscapeReason;
    using ::aura::compiler::security::tenant_host_path_policy_active;
    using ::aura::compiler::security::tenant_http_url_scheme_allowed;
    using ::aura::core::capability::EffectSandboxMode;
    using ::aura::core::capability::g_capability_registry;
    using ::aura::core::provenance::hard_capture_tenant_active;
    using ::aura::core::provenance::multi_tenant_env_active;
    using ::aura::core::sandbox::is_strict;
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    std::uint8_t mode = effect_sandbox_mode();
    if (mode != 2 && is_strict())
        mode = 2;
    if (mode != 2 && g_capability_registry().sandbox_mode == EffectSandboxMode::Strict)
        mode = 2;
    if (mode == 0 && g_capability_registry().sandbox_mode == EffectSandboxMode::Restricted)
        mode = 1;
    const bool mt = hard_capture_tenant_active() || multi_tenant_env_active();
    if (!tenant_host_path_policy_active(mode, mt))
        return true; // Soft/Off / single-tenant Restricted — scheme passthrough.
    if (tenant_http_url_scheme_allowed(url))
        return true;
    // Deny — auditable IsolationDeny SE, zero perform / zero exec. The
    // Typed correlate row stamps the caller tenant (#3994 shape).
    bump_capability_denial();
    last_mutate_error_ = std::string(op) + ": " + kTenantPathEscapeReason;
    const auto epoch = ::aura::core::current_mutation_epoch();
    const auto mid = production_deny_se_mid();
    const auto fiber = static_cast<std::int64_t>(aura_fiber_current_id());
    emit_security_event_durable(SecurityEventKind::IsolationDeny, capability_tenant_id_, mid, epoch,
                                static_cast<std::uint16_t>(kEffectNetwork), op,
                                kTenantPathEscapeReason, /*denied=*/true, fiber);
    typed_audit::capture_security_correlated_audit(mid, op, epoch, /*denied=*/true,
                                                   /*target_node=*/0, fiber, capability_tenant_id_);
    return false;
}
namespace {
    // Issue #4165: Agent-band base for the fibers minted when production
    // Agent entry runs fiberless. Registry fiber ids are small pool
    // indices, so the 0x4165 band cannot collide with a live fiber; 16 bits
    // of mint sequence wrap only after 65536 fiberless production claims
    // in one process (a dead predecessor's refs are already stale by then).
    // Issue #4235: the sequence is shared by the per-Agent mint table and
    // the per-Evaluator fallback — every mint (per-Agent or fallback) is a
    // unique draw, so two Agents can never observe one id.
    inline constexpr std::uint32_t kAgentFiberStampBand = 0x4165'0000u;
    inline constexpr std::uint32_t kAgentFiberStampBandMask = 0x0000'FFFFu;
    // Issue #4688: disjoint band for table-full overflow mints. An id here
    // can never equal an in-table Agent's 0x4165xxxx stamp, so the hard
    // InvalidFiber equality check denies instead of admitting a foreign
    // schema-2. Overflow draws share the per-process mint sequence.
    inline constexpr std::uint32_t kAgentFiberOverflowBand = 0x4166'0000u;
    std::atomic<std::uint32_t> g_agent_fiber_stamp_seq{0};
} // namespace
// Issue #4165 + #4235: Agent-scoped fiber resolution — see the
// evaluator.ixx declaration for the contract. Order: #2151
// effect_fiber_id_or override > live aura_fiber_current_id(); still 0
// under the production face → mint in the Agent band. Issue #4235: the
// mint is per-Agent — keyed on the #1419 agent fingerprint via the
// evaluator's agent_mint_slots_ table — so two Agents sharing ONE
// Evaluator fiberless resolve distinct ids (the #4165 per-Evaluator
// single slot made same-tenant cross-Agent held refs pass InvalidFiber
// against each other: A's export resolved fresh under B). Fingerprint 0
// (no #1419 identity installed — the Evaluator's single implicit agent)
// keeps #4165's per-Evaluator mint. Soft / Off keep the legacy 0 stamp
// (no new soft face). Mints draw from the shared per-process sequence:
// each claim burns one unique id, two Agents can never observe one mint.
// Issue #4688: a 33rd (and every later) identified Agent on a full table
// must not observe the shared per-Evaluator id — that made two overflow
// Agents compare equal and admitted the other Agent's live schema-2 as
// Fresh. The overflow arm mints a fresh disjoint-band id per resolve
// (fail-closed: own re-resolve denies too), never agent_fiber_id_.
std::uint32_t Evaluator::agent_scoped_fiber_id() const noexcept {
    const auto resolved = ::aura::core::capability::effect_fiber_id_or(
        static_cast<std::uint32_t>(aura_fiber_current_id()));
    if (resolved != 0)
        return resolved;
    if (!typed_audit::production_defaults_active())
        return 0;
    // Issue #4235: per-Agent mint keyed on the #1419 agent fingerprint
    // (the per-Agent principal SSOT inside one Evaluator). Slot word:
    // high 32 bits = fingerprint key, low 32 bits = the minted Agent-band
    // id; one lock-free CAS per (Evaluator, fingerprint) claim — no lock,
    // torn-state-free (single word). Acquire hit-scan / acq_rel claim: a
    // transient miss under contention can only mint a second id for the
    // SAME fingerprint — fail-closed (an extra own-id deny), never a
    // shared mint across Agents.
    const auto fp = current_agent_fingerprint();
    const auto key32 = static_cast<std::uint32_t>(fp & 0xFFFF'FFFFull);
    if (key32 != 0) {
        const auto start = static_cast<std::size_t>((fp * 0x9E37'79B9'7F4A'7C15ull) >> 59);
        // Hit scan: an identified Agent keeps its mint for the Evaluator
        // lifetime, so its own held exports stay fresh on re-resolve.
        for (std::size_t p = 0; p < kAgentMintSlotCount; ++p) {
            const auto w = agent_mint_slots_[(start + p) & (kAgentMintSlotCount - 1)].load(
                std::memory_order_acquire);
            if ((w >> ::aura::scale::kBits32) == key32)
                return static_cast<std::uint32_t>(w & 0xFFFF'FFFFull);
        }
        // Miss: burn one mint from the shared #4165 sequence (unique per
        // claim), then CAS-claim the first free slot; re-check the winner
        // before probing on (twin claim between scan and CAS).
        const auto mint = kAgentFiberStampBand +
                          (g_agent_fiber_stamp_seq.fetch_add(1, std::memory_order_relaxed) &
                           kAgentFiberStampBandMask);
        const auto claim = (static_cast<std::uint64_t>(key32) << 32) | mint;
        for (std::size_t p = 0; p < kAgentMintSlotCount; ++p) {
            const auto i = (start + p) & (kAgentMintSlotCount - 1);
            auto w = agent_mint_slots_[i].load(std::memory_order_relaxed);
            if ((w >> 32) == 0 &&
                agent_mint_slots_[i].compare_exchange_strong(w, claim, std::memory_order_acq_rel,
                                                             std::memory_order_relaxed))
                return mint;
            if ((w >> 32) == key32)
                return static_cast<std::uint32_t>(w & 0xFFFF'FFFFull);
        }
        // Issue #4688: table full (32 identified Agents on one Evaluator —
        // beyond the one-fiber-per-Agent deploy contract). Do NOT fall
        // through to the shared per-Evaluator agent_fiber_id_: two
        // overflow Agents observed ONE id, so the equality check
        // (current_fiber != 0 && stamped != current_fiber) was false and
        // the other Agent's live schema-2 resolved Fresh. Mint a fresh id
        // from the disjoint overflow band instead — every draw is unique
        // on the shared sequence, so it can never compare equal to another
        // Agent's stamp (all in-table mints stay 0x4165xxxx). No free slot
        // remains to keep this Agent's id stable, so its own held refs
        // also deny InvalidFiber: fail-closed refusal, never a shared
        // stamp. The 16-bit sequence bounds uniqueness at 65536 overflow
        // draws (the same envelope as the in-table band).
        return kAgentFiberOverflowBand +
               (g_agent_fiber_stamp_seq.fetch_add(1, std::memory_order_relaxed) &
                kAgentFiberStampBandMask);
    }
    if (agent_fiber_id_ == 0)
        agent_fiber_id_ = kAgentFiberStampBand +
                          (g_agent_fiber_stamp_seq.fetch_add(1, std::memory_order_relaxed) &
                           kAgentFiberStampBandMask);
    return agent_fiber_id_;
}
void Evaluator::stamp_ref_tenant(ast::FlatAST::StableNodeRef& ref) const noexcept {
    // Issue #2056: full stamp (tenant + fiber) — alias of stamp_stable_ref.
    stamp_stable_ref(ref);
}
// Issue #2056: mandate tenant_id + fiber provenance on every StableNodeRef
// handed to Agent / user code. Central create/rebind helper.
void Evaluator::stamp_stable_ref(ast::FlatAST::StableNodeRef& ref) const noexcept {
    // Issue #4165: Agent-scoped resolution — production fiberless entry
    // mints a stable per-Evaluator non-zero fiber (Agent band) so exports
    // never carry fiber 0 and same-tenant cross-Agent resolves hit the
    // existing hard InvalidFiber face.
    const auto fiber = agent_scoped_fiber_id();
    // Issue #2687 / #2759: bump local capture counter — sole production
    // multi-tenant path (per-Evaluator authority via capability_tenant_id_).
    // Distinct from maybe_stamp_stable_ref_isolation_tenant which bumps
    // g_isolation_capture_stamp_global_fallback_total_atomic when it uses
    // the process-global g_isolation_capture_tenant atomic (Soft only under
    // hard-close; #2705 refuses that write path).
    ::aura::core::provenance::g_isolation_capture_stamp_local_total_atomic().fetch_add(
        1, std::memory_order_relaxed);
    ::aura::core::provenance::stamp_stable_ref_fields(ref, capability_tenant_id_, fiber);
    // Issue #3415: record stamp slot under Restricted/Strict so occupancy
    // NodeId cannot overwrite a foreign owner. Soft/Off: skip (zero extra).
    // Issue #3641: under the consult regime (Strict, or Restricted+MT —
    // same predicate as require_effect_for_node_id) the note refuses to
    // evict a foreign node's occupancy or flip a foreign owner's tenant to
    // the caller. Soft / single-tenant Restricted keep the legacy free
    // note (#2056 / #3629 AC4).
    if (sandbox_mode_ || effect_sandbox_mode() != 0) {
        const auto mode_n = effect_sandbox_mode();
        const bool strict_n = mode_n == 2 || ::aura::core::sandbox::is_strict();
        const bool restricted_n = mode_n == 1;
        const bool mt_n = ::aura::core::provenance::hard_capture_tenant_active() ||
                          ::aura::core::provenance::multi_tenant_env_active();
        const bool refuse = strict_n || (restricted_n && mt_n);
        ::aura::core::provenance::note_stamped_node(static_cast<std::uint32_t>(ref.id),
                                                    capability_tenant_id_,
                                                    /*refuse_foreign_owner=*/refuse);
    }
}
// Issue #3000 / #3037 / #3121: production query:*-stable must not export a
// pre-mutate generation when the last outermost restamp hit
// AURA_RESTAMP_BUDGET_NODES. Soft / sandbox=off / unlatched: observe
// only (stamp proceeds). Quiet path: last-exceeded false → one relaxed load,
// no new atomics. Peek eager bit *before* make_ref_layout so
// lazy-align cannot hide lag.
// Issue #3426: held overflow still fail-closes the whole set (skip eager).
// Issue #3487: latch ORs the hard face on the already-torn path (one extra
// relaxed load after quiet return) so a later Soft flip cannot green-export.
// Issue #3037: do not treat lazy-align (node_gen_==generation_) as
// eager restamp. Over-budget marks generation torn; only nodes
// restamp_all actually wrote may export. Peek eager bit *before*
// make_ref_layout so is_valid cannot hide lag.
bool Evaluator::allow_query_stable_ref_export(ast::NodeId id) const noexcept {
    auto* ws = workspace_flat_;
    if (!ws || id == ast::NULL_NODE)
        return true;
    // Issue #4162: free/ghost orphan slots (node_gen_ == 0 after
    // rollback's free_orphan_nodes_from) never export as fresh stable
    // refs — the tombstone NodeId would be stamped epoch-fresh into
    // schema-2 QueryResults and every later mutate resolve fails
    // stale-ref. Same live-node face as query_result_is_fresh_with_refs
    // (#1299/#1300 read side).
    if (ws->is_free_slot(id))
        return false;
    const bool ov = aura::ast::restamp_hot_cone_held_overflow();
    if (!ov)
        if (ws->node_eagerly_restamped(id))
            return true;
    if (!ov && !ws->nested_authority_gap() && !ws->restamp_last_budget_exceeded() &&
        !ws->restamp_over_budget_torn())
        return true;
    if (typed_audit::should_hard_reject_soft_sibling() ||
        aura::serve::aura_runtime_multi_worker_production_latched() != 0) {
        ::aura::core::provenance::record_query_stable_ref_restamp_lag_prevented();
        ::aura::core::provenance::record_query_stable_ref_restamp_torn_reject();
        return false;
    }
    ::aura::core::provenance::record_query_stable_ref_restamp_lag_soft_observe();
    ::aura::core::provenance::record_query_stable_ref_restamp_torn_soft_observe();
    return true;
}
// Issue #3100: shared restamp-status probe (the issue body's
// 'shared restamp-status probe used by query:*-stable'). Returns
// true under production_defaults_active + last restamp over budget
// for this workspace/evaluator. Soft/Off/sandbox=off returns false
// (metric/soft observe allowed per AC2). Reuses the existing
// restamp_last_budget_exceeded_ flag maintained by
// unified_restamp_after_boundary + ast_impl.cpp
// restamp_eager_after_boundary_locked (already set when the budget
// is exceeded). One cheap production_defaults load + one flag load
// on quiet path (under-budget → false early); over-budget path is a
// single positive load + early-return. Exposed for query:*-stable
// sites that previously bypassed allow_query_stable_ref_export
// (e.g., internal restamp consumers reading the gate directly).
// Issue #3386 — the `hard` gate also consults
// aura_runtime_multi_worker_production_latched() (the process latch
// is independent of production_defaults_active() — the latter is
// flip-able mid-process; the latch is sticky post-Ready). Also OR in
// restamp_over_budget_torn() — after #3259/#3287, outermost over-budget
// runs hot-cone eager restamp; restamp_last_budget_exceeded() may be
// cleared but the residual over-budget bit may still be set on nodes
// outside the cone, so the shared probe must observe the same face
// as allow_query_stable_ref_export (which already ORs the bit).
bool Evaluator::query_stable_hard_reject_torn() const noexcept {
    const bool hard = typed_audit::should_hard_reject_soft_sibling() ||
                      aura::serve::aura_runtime_multi_worker_production_latched() != 0;
    if (!hard)
        return false;
    auto* ws = workspace_flat_;
    if (!ws)
        return false;
    return ws->restamp_last_budget_exceeded() || ws->nested_authority_gap() ||
           ws->restamp_over_budget_torn();
}
// Issue #2960: query Agent export — remake brace-init residuals, stamp tenant+fiber,
// count stamped / unstamped_prevented (target 0 residual under production).
// Issue #3000: production restamp-lag reject (null ref; do not stamp-green).
void Evaluator::stamp_query_stable_ref_export(ast::FlatAST::StableNodeRef& ref) const noexcept {
    if (workspace_flat_ && ref.id != ast::NULL_NODE) {
        // Issue #3230 / Issue #3487: consult torn/budget *before* make_ref_layout so
        // lazy-align cannot hide a pre-mutate gen. Soft/unlatched allow proceeds;
        // latch==1 keeps the hard restamp-lag face.
        // Issue #3259 / #3312: hot-cone eager bit is accepted by allow
        // (outermost over-budget cone and nested-touched cone). Lagging
        // remainder still nulls (never green a pre-mutate gen).
        if (!allow_query_stable_ref_export(ref.id)) {
            ref = {};
            return;
        }
        const auto we = workspace_flat_->wrap_epoch();
        const auto ce = workspace_flat_->workspace_cow_epoch();
        const bool hard = aura::compiler::typed_audit::production_defaults_active();
        // Issue #4314: production v2 writes wrap and cow even when they
        // are 0. A captured 0 is the first cycle, not a missing layout.
        // Mismatch leaves the captured gen so ensure_valid_or_refresh
        // returns stale-ref. Do not occupancy-remake onto the live node.
        if (hard && (ref.wrap_epoch != we || ref.cow_epoch_at_capture != ce))
            return;
        // Soft brace-init {id, gen} still fills wrap/cow when the workspace
        // has moved and the captured fields are 0.
        const bool layout_missing = !hard && ((we != 0 && ref.wrap_epoch == 0) ||
                                              (ce != 0 && ref.cow_epoch_at_capture == 0));
        if (layout_missing) {
            const auto id = ref.id;
            ref = workspace_flat_->make_ref_layout(id, false);
            // Issue #3230: layout gen is post-mutate authority. Do not
            // paint a pre-mutate gen onto a remade layout.
            ::aura::core::provenance::record_query_stable_ref_unstamped_prevented();
        }
    }
    if (ref.id == ast::NULL_NODE)
        return;
    // Issue #4438: an inbound unpacked v2 leaves mutation_id_at_capture at 0.
    // Layout exports set it from next_mutation_id_ and still stamp. Under
    // production, a tenant-0 unpacked ref consults occupancy before the
    // stamp wash. A captured non-zero fiber is restored so ensure still
    // sees the exporter's mint.
    {
        const bool hard_export = aura::compiler::typed_audit::production_defaults_active();
        const auto captured_fiber = ref.fiber_id;
        if (hard_export && ref.tenant_id == 0 && ref.mutation_id_at_capture == 0) {
            if (!const_cast<Evaluator*>(this)->restamp_read_ref(ref, "query-stable-export")) {
                ref = {};
                return;
            }
        }
        stamp_stable_ref(ref);
        if (hard_export && captured_fiber != 0)
            ref.fiber_id = captured_fiber;
    }
    ::aura::core::provenance::record_query_stable_ref_stamped();
    // Issue #3327: last-export StableNodeRef is Agent-held memory for the
    // next over-budget hot-cone (production restamp consults this set).
    aura::ast::note_restamp_hot_cone_held_node(static_cast<std::uint32_t>(ref.id));
}
ast::FlatAST::StableNodeRef Evaluator::make_stamped_ref(ast::NodeId id) const noexcept {
    // Issue #2759: layout-only capture then Evaluator stamp (sole production
    // authority). Avoid make_ref → maybe_stamp under hard-close, which would
    // false-count evaluator_miss while still overwriting via stamp_stable_ref.
    ast::FlatAST::StableNodeRef ref{};
    if (workspace_flat_) {
        // Issue #4164: the production authority must not paint workspace
        // generation_ onto free/ghost slots — make_ref_layout returns the
        // NULL_NODE layout for a dead id on production faces; Soft keeps the
        // legacy paint. Nothing to stamp for a refused layout.
        ref = workspace_flat_->make_ref_layout(
            id, aura::compiler::typed_audit::production_defaults_active());
        if (ref.id == ast::NULL_NODE)
            return ref;
    } else
        ref.id = id;
    stamp_stable_ref(ref);
    return ref;
}
ast::FlatAST::StableNodeRef
Evaluator::make_stamped_safe_ref(ast::NodeId id, std::uint32_t workspace_id,
                                 std::uint32_t fiber_id) const noexcept {
    // Issue #2759: same layout-only + stamp path as make_stamped_ref.
    ast::FlatAST::StableNodeRef ref{};
    // Issue #4165: explicit caller fiber wins; otherwise Agent-scoped
    // resolution (#2151 override > live fiber > production per-Evaluator
    // mint) so fiberless production query exports stamp non-zero too.
    const auto fiber = fiber_id != 0 ? fiber_id : agent_scoped_fiber_id();
    if (workspace_flat_) {
        // Issue #4164: thread the production face — free slots must not be
        // layout-stamped epoch-fresh on the agent-safe capture face either.
        ref = workspace_flat_->make_safe_ref_layout(
            id, workspace_id, fiber, aura::compiler::typed_audit::production_defaults_active());
    } else {
        ref.id = id;
        ref.fiber_id = fiber;
    }
    // Issue #4164: refused layout (free slot under production) — nothing to
    // stamp; the NULL_NODE id propagates so callers fail closed.
    if (ref.id == ast::NULL_NODE)
        return ref;
    stamp_stable_ref(ref);
    return ref;
}
// Issue #2224 / #2404: sole public outbound helper — every StableNodeRef
// handed to Agent / user code MUST go through export_ref / export_ref_safe
// so the tenant + fiber stamp is guaranteed AND validate_or_refresh runs
// before return (Agent export contract). Parity with #2152 dispatch
// required_effects: side effects are non-bypassable; isolation should match.
ast::FlatAST::StableNodeRef Evaluator::export_ref(ast::NodeId id) const noexcept {
    // Issue #3198 / Issue #3487: Agent export must not bypass the torn/budget
    // gate (latch OR production_defaults on the already-torn path).
    if (!allow_query_stable_ref_export(id))
        return {};
    // const surface kept for #2224 call sites; finalize mutates only the
    // returned ref + process-wide atomics (via non-const ensure helper).
    return const_cast<Evaluator*>(this)->finalize_agent_export(make_stamped_ref(id));
}
ast::FlatAST::StableNodeRef Evaluator::export_ref_safe(ast::NodeId id, std::uint32_t workspace_id,
                                                       std::uint32_t fiber_id) const noexcept {
    // Issue #3198 / Issue #3487: same gate as export_ref (query:*-stable / ensure-ref).
    if (!allow_query_stable_ref_export(id))
        return {};
    return const_cast<Evaluator*>(this)->finalize_agent_export(
        make_stamped_safe_ref(id, workspace_id, fiber_id));
}
// Issue #2404: stamp is already applied; run ensure_valid_or_refresh and
// classify export metrics (valid soft / refresh / stale-reject).
ast::FlatAST::StableNodeRef
Evaluator::finalize_agent_export(ast::FlatAST::StableNodeRef ref) noexcept {
    using aura::core::provenance::hard_capture_tenant_active;
    using aura::core::provenance::record_stable_ref_export_refresh;
    using aura::core::provenance::record_stable_ref_export_stale_reject;
    using aura::core::provenance::record_stable_ref_export_valid;
    using aura::core::provenance::record_stable_ref_tenant_stamp_zero_rejected;
    using aura::core::provenance::stable_ref_export_hard_reject;
    auto* ws = workspace_flat_;
    if (!ws || ref.id == aura::ast::NULL_NODE) {
        record_stable_ref_export_stale_reject();
        if (stable_ref_export_hard_reject())
            return {};
        return ref;
    }
    // Issue #4112: occupancy consult BEFORE the stamp wash (dual-track vs
    // restamp_read_ref). The Agent export/handoff track (agent-reply /
    // agent-send packed (id . gen), orch bare-id
    // aura_orch_agent_send_handoff) reaches this finalize with the caller
    // already washed into ref.tenant_id by stamp_stable_ref, while the
    // #3415 occupancy ring still holds the original owner —
    // resolve_stamped Stage-1 then false-allows the washed handle
    // (same-tenant). Mirror restamp_read_ref (#3772) exactly: consult
    // regime Strict | (Restricted+MT); exact stamp, hygiene borrow,
    // collision borrow. Foreign / unstamped occupancy → IsolationDeny
    // through the shared check_workspace_isolation face (fiber + epoch-mid
    // joinable SE, no new query key) and {} BEFORE any stamp write — the
    // field stamp aligns with refuse_foreign_owner (no caller overwrite).
    // Agent delivery sees NULL id → export_held_ref nullopt → handoff_ref
    // bumps the existing stable_ref_handoff_reject_total. Soft/Off:
    // consult off — zero extra (legacy wash contract intact).
    {
        const auto mode = effect_sandbox_mode();
        const bool strict = mode == 2 || ::aura::core::sandbox::is_strict();
        const bool restricted = mode == 1;
        const bool mt = ::aura::core::provenance::hard_capture_tenant_active() ||
                        ::aura::core::provenance::multi_tenant_env_active();
        if (strict || (restricted && mt)) {
            const auto caller = static_cast<std::uint64_t>(capability_tenant_id_);
            std::uint64_t existing = ::aura::core::provenance::existing_stamp_for_node(
                static_cast<std::uint32_t>(ref.id));
            if (existing == 0) {
                const auto& hs = ::aura::core::provenance::g_provenance_tracker().last_hygiene;
                if (hs.tenant_id != 0 && hs.node_id == static_cast<std::uint32_t>(ref.id))
                    existing = hs.tenant_id;
            }
            if (existing == 0) {
                const auto occ = ::aura::core::provenance::occupying_stamp_for_node(
                    static_cast<std::uint32_t>(ref.id));
                if (occ.node_id != 0 && occ.node_id != static_cast<std::uint32_t>(ref.id))
                    existing = occ.tenant_id; // #3641/#4039 collision borrow — deny below
            }
            if (existing != caller) {
                // Foreign (or unstamped) occupancy — refuse wash + export.
                (void)check_workspace_isolation(caller, existing, /*required=*/0, "agent-export");
                last_mutate_error_ = std::string("agent-export: isolation-deny: ref-tenant=") +
                                     std::to_string(existing);
                return {};
            }
        }
    }
    // Issue #3204: production layout-only / mailbox re-export must pass
    // Evaluator stamp (sole production authority #2759) before Agent
    // delivery. Quiet: tenant already non-zero → skip. Soft/Off: no
    // stamp (existing tenant_id==0 contract; zero extra beyond one
    // acquire/env read when tenant_id==0).
    if (ref.tenant_id == 0 && stable_ref_export_hard_reject()) {
        stamp_stable_ref(ref);
        if (ref.tenant_id == 0 && (capability_tenant_id_ != 0 || hard_capture_tenant_active())) {
            record_stable_ref_export_stale_reject();
            record_stable_ref_tenant_stamp_zero_rejected();
            return {};
        }
    }
    // AC3: already-valid → no restamp work beyond lock-free validate in
    // ensure_valid_or_refresh / validate_or_refresh (refresh_if_stale early-outs).
    const bool already_valid = ref.is_valid_in(*ws);
    auto view = ensure_valid_or_refresh(ref, /*auto_refresh=*/true);
    if (!view) {
        record_stable_ref_export_stale_reject();
        if (stable_ref_export_hard_reject())
            return {};
        return ref; // soft: return unrefreshable stamped handle for Agent error path
    }
    if (already_valid)
        record_stable_ref_export_valid();
    else
        record_stable_ref_export_refresh();
    return ref;
}
std::optional<ast::FlatAST::StableNodeRef>
Evaluator::export_held_ref(ast::FlatAST::StableNodeRef ref) noexcept {
    // Issue #3198 / Issue #3487: Agent re-export must not bypass the torn/budget gate.
    if (!allow_query_stable_ref_export(ref.id))
        return std::nullopt;
    // Re-export long-held handle (mailbox / cross-fiber). finalize_agent_export
    // owns export metrics; callers get nullopt on unrefreshable.
    auto out = finalize_agent_export(std::move(ref));
    auto* ws = workspace_flat_;
    if (!ws || out.id == aura::ast::NULL_NODE || !out.is_valid_in(*ws))
        return std::nullopt;
    return out;
}
// Issue #2632: single internal handoff helper for cross-fiber / mailbox /
// orch result packaging. Wraps export_held_ref and bumps a dedicated
// stable_ref_handoff_reject_total counter so we can distinguish handoff
// rejections from query-time rejections (export-stale-reject). Callers
// that hand a StableNodeRef across a fiber / mailbox / orch boundary
// MUST call this rather than touching the raw export_held_ref path:
// the helper ensures the dedicated counter increments and the
// stamp-stale trace carries a "handoff" tag for the dashboard.
std::optional<ast::FlatAST::StableNodeRef>
Evaluator::handoff_ref(ast::FlatAST::StableNodeRef ref) noexcept {
    auto out = export_held_ref(std::move(ref));
    if (!out) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics()))
            m->stable_ref_handoff_reject_total.fetch_add(1, std::memory_order_relaxed);
    }
    return out;
}
// Issue #2224: shared resolve entry — query / mutate / ast-walk paths
// must call resolve_stamped before touching the slot. Order of checks:
//   1. workspace_flat_ present? (no → nullopt)
//   2. isolation check: ref.tenant_id against current principal; under
//      Strict / Restricted + cross-tenant ref → deny (last_mutate_error_
//      populated with "isolation-deny: ref-tenant=N"; metrics:
//      tenant_boundary_violation_prevented_total /
//      cross_tenant_provenance_deny_total bumped inside
//      check_workspace_isolation).
//   2.5 occupancy belt (#4113): under the same Strict | (Restricted+MT)
//      regime, the #3415 occupancy ring is re-checked for ref.id so a
//      residual stamp wash (tenant=caller, occupancy=foreign) cannot
//      false-allow via Stage-1's ref.tenant_id-only consult; deny uses
//      the same face/metrics, verdict honored for allowed cross-grants.
//   3. FlatAST validity: get_safe(ref) (gen + COW epoch check inside
//      FlatAST) — stale / free-slot / cross-tenant ref → nullopt with
//      reason "resolve-stamped: stale-ref" so callers can tell apart
//      isolation deny from gen-mismatch.
//   4. optional required_effects flow (per #2152 dispatch parity: when
//      ref carries tenant we still allow req_effects=0 for pure reads,
//      but query:mutate-style paths pass nonzero to ensure capability
//      gate is consulted — out of scope for #2224 AC2-AC4, wired
//      here for the next audit's coverage).
std::optional<ast::NodeView> Evaluator::resolve_stamped(const ast::FlatAST::StableNodeRef& ref,
                                                        std::uint16_t required_effects,
                                                        std::string_view op) noexcept {
    if (!workspace_flat_) {
        last_mutate_error_ = std::string(op) + ": no workspace";
        return std::nullopt;
    }
    // Stage 1: isolation. ref.tenant_id == 0 (legacy / unstamped) is
    // allowed only when isolation is off OR principal is unset (tenant
    // 0 + sandbox off → legacy permissive, see AC4 / #2056). Under
    // Strict / Restricted with isolation on, tenant 0 is denied.
    if (!check_workspace_isolation(/*target=*/ref.tenant_id, /*ref_tenant=*/ref.tenant_id,
                                   required_effects, op)) {
        // last_mutate_error_ already set by check_workspace_isolation for the
        // unset-principal path. Augment with ref context for Agent-readable
        // trail. Issue #3365: distinguish unstamped-ref (ref.tenant_id == 0
        // under Strict/Restricted+MT) from the existing ref-tenant=N path.
        // New reason string is additive — no old reason string change
        // (existing `unset-principal` / `ref-tenant=N` stay intact).
        if (last_mutate_error_.empty()) {
            last_mutate_error_ = (ref.tenant_id == 0)
                                     ? std::string(op) + ": isolation-deny: unstamped-ref"
                                     : std::string(op) + ": isolation-deny: ref-tenant=" +
                                           std::to_string(ref.tenant_id);
        }
        return std::nullopt;
    }
    // Issue #4113: occupancy belt for the Agent export stamp wash
    // (defense-in-depth, dual-track vs restamp_read_ref). Stage 1 above
    // consults ref.tenant_id only; any residual wash site that sets
    // ref.tenant_id = caller while the #3415 occupancy ring still holds a
    // foreign owner would false-allow here (same-tenant). Mirror
    // finalize_agent_export (#4112) / restamp_read_ref (#3772): consult
    // regime Strict | (Restricted+MT); exact stamp, hygiene borrow,
    // collision borrow. Non-zero foreign occupancy denies through the
    // same check_workspace_isolation face (IsolationDeny SE,
    // cross_tenant_provenance_deny_total bumped inside; no new query
    // key). The verdict is honored — an allowed cross-grant target passes
    // unchanged (check_boundary SSOT). Soft/Off: consult off — zero extra
    // (legacy wash contract intact).
    {
        const auto mode = effect_sandbox_mode();
        const bool strict = mode == 2 || ::aura::core::sandbox::is_strict();
        const bool restricted = mode == 1;
        const bool mt = ::aura::core::provenance::hard_capture_tenant_active() ||
                        ::aura::core::provenance::multi_tenant_env_active();
        if (strict || (restricted && mt)) {
            const auto caller = static_cast<std::uint64_t>(capability_tenant_id_);
            std::uint64_t existing = ::aura::core::provenance::existing_stamp_for_node(
                static_cast<std::uint32_t>(ref.id));
            if (existing == 0) {
                const auto& hs = ::aura::core::provenance::g_provenance_tracker().last_hygiene;
                if (hs.tenant_id != 0 && hs.node_id == static_cast<std::uint32_t>(ref.id))
                    existing = hs.tenant_id;
            }
            if (existing == 0) {
                const auto occ = ::aura::core::provenance::occupying_stamp_for_node(
                    static_cast<std::uint32_t>(ref.id));
                if (occ.node_id != 0 && occ.node_id != static_cast<std::uint32_t>(ref.id))
                    existing = occ.tenant_id; // #3641/#4039 collision borrow — deny below
            }
            if (existing != 0 && existing != caller) {
                // Foreign occupancy behind a caller-stamped ref — the
                // wash belt denies with the shared isolation face
                // (required=0: the tenant boundary is the contract here;
                // effects were already adjudicated by Stage 1). Honoring
                // the verdict keeps allowed cross-grant targets intact.
                if (!check_workspace_isolation(caller, existing, /*required=*/0, op)) {
                    // Deterministic Agent-readable trail (restamp_read_ref
                    // parity); the SE face already fired inside the check.
                    last_mutate_error_ = std::string(op) +
                                         ": isolation-deny: ref-tenant=" + std::to_string(existing);
                    return std::nullopt;
                }
            }
        }
    }
    // Stage 2: FlatAST validity (gen + COW + workspace_id match).
    // get_safe already returns nullopt for stale / out-of-bounds / free
    // slots; distinguish from isolation deny with a clear reason.
    auto opt = workspace_flat_->get_safe(ref);
    if (!opt.has_value()) {
        last_mutate_error_ = std::string(op) + ": stale-ref id=" + std::to_string(ref.id) +
                             " gen=" + std::to_string(ref.gen);
        return std::nullopt;
    }
    last_mutate_error_.clear();
    return opt;
}
// Issue #3772: read-side re-entry for layout-only EDSL refs (see
// evaluator.ixx declaration). Consult regime mirrors
// require_effect_for_node_id (#3415/#3629/#3641): foreign occupancy
// denies via the shared check_workspace_isolation face (IsolationDeny
// SE, fiber + epoch-mid joinable); unstamped denies for #3365 parity
// with the C++ authority; same-tenant restamps ref.tenant_id.
// Soft/Off: consult off -> allow with the ref untouched (zero-cost
// legacy observe; the caller keeps its raw is_valid/get_safe path).
bool Evaluator::restamp_read_ref(ast::FlatAST::StableNodeRef& ref, std::string_view op) noexcept {
    if (!workspace_flat_)
        return false;
    const auto mode = effect_sandbox_mode();
    const bool strict = mode == 2 || ::aura::core::sandbox::is_strict();
    const bool restricted = mode == 1;
    const bool mt = ::aura::core::provenance::hard_capture_tenant_active() ||
                    ::aura::core::provenance::multi_tenant_env_active();
    if (!(strict || (restricted && mt)))
        return true; // Soft/Off — legacy direct observe path
    const auto caller = static_cast<std::uint64_t>(capability_tenant_id_);
    auto existing =
        ::aura::core::provenance::existing_stamp_for_node(static_cast<std::uint32_t>(ref.id));
    if (existing == 0) {
        const auto& hs = ::aura::core::provenance::g_provenance_tracker().last_hygiene;
        if (hs.tenant_id != 0 && hs.node_id == static_cast<std::uint32_t>(ref.id))
            existing = hs.tenant_id;
    }
    if (existing == 0) {
        const auto occ =
            ::aura::core::provenance::occupying_stamp_for_node(static_cast<std::uint32_t>(ref.id));
        if (occ.node_id != 0 && occ.node_id != static_cast<std::uint32_t>(ref.id))
            existing = occ.tenant_id; // #3641 same-slot collision borrow
    }
    if (existing != caller) {
        // Foreign occupancy or unstamped under the consult regime — deny
        // the read (IsolationDeny SE via the shared check; fiber + epoch
        // mid joinable, #2156).
        (void)check_workspace_isolation(caller, existing, /*required=*/0, op);
        last_mutate_error_ =
            std::string(op) + ": isolation-deny: ref-tenant=" + std::to_string(existing);
        return false;
    }
    ref.tenant_id = existing;
    return true;
}
bool Evaluator::env_is_workspace_root(const Env* e) const noexcept {
    // Issue #5532: the bit is set when the env is registered (top_, a
    // loaded module, a require-inject target). A call frame is not, so
    // a param bind does not walk modules_.
    return e != nullptr && e->workspace_root();
}
void Evaluator::mark_workspace_cell(std::size_t ci) {
    // Issue #5740: stable-block bitmap; no alloc_storage_lock_ needed. The
    // concurrent store reads the bit lock-free and seals its own value.
    cell_workspace_root_.set(ci);
}
bool Evaluator::vector_is_workspace_reachable(std::size_t idx) const noexcept {
    std::scoped_lock lock(alloc_storage_lock_);
    return idx < vector_workspace_reachable_.size() && vector_workspace_reachable_[idx] != 0;
}
bool Evaluator::pair_is_workspace_reachable(std::size_t idx) const noexcept {
    return pair_workspace_reachable_.get(idx);
}
void Evaluator::note_workspace_binding(const types::EvalValue& v) {
    if (types::is_cell(v)) {
        const auto ci = static_cast<std::size_t>(types::as_cell_id(v));
        mark_workspace_cell(ci);
        types::EvalValue inner = types::make_void();
        bool have = false;
        {
            std::scoped_lock lock(alloc_storage_lock_);
            if (ci < cells_.size()) {
                inner = cells_[ci];
                have = true;
            }
        }
        if (have)
            seal_workspace_value(inner);
        return;
    }
    seal_workspace_value(v);
}
void Evaluator::seal_workspace_env(Env* env) {
    if (env == nullptr)
        return;
    std::vector<types::EvalValue> vals;
    {
        auto guard = env->lock_bindings_shared();
        for (const auto& b : env->bindings())
            vals.push_back(b.second);
        for (const auto& b : env->bindings_symid())
            vals.push_back(b.second);
        for (const auto& v : env->export_views()) {
            if (!v.table || v.table->detached.load(std::memory_order_acquire))
                continue;
            for (const auto& e : v.table->entries)
                vals.push_back(e.value);
        }
    }
    // Issue #5374: ONE walk for the whole binding set. The per-value walk
    // repeated the captured-env-frame walk for every binding (a module
    // export set of 4 000 names → 4 000 frame walks → O(n²)).
    seal_workspace_values(vals);
}
void Evaluator::seal_workspace_value(const types::EvalValue& root) {
    seal_workspace_values(std::span<const types::EvalValue>(&root, 1));
}
// Issue #5374: seal a batch of published values with a SHARED frontier.
// The marks are per value (hash table / vector / pair / cell), so sealing
// the batch in one walk marks exactly the same values as sealing them one
// by one — but the captured-env-frame walk happens once per frame instead
// of once per binding.
void Evaluator::seal_workspace_values(std::span<const types::EvalValue> roots) {
    if (roots.empty())
        return;
    // Issue #5714: publishing any value into workspace/mutate promotes it out
    // of any active request arena first so it survives arena exit.
    if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
        aura::req_arena::current_frame() != nullptr) {
        for (const auto& r : roots) {
            // Issue #5736: the same test-only switch as the vector-set path, so
            // the AURA_GC_VERIFY checker has a reproducible positive case even
            // when the value is published through the workspace sealer.
            if (!gc_verify_inject_miss())
                arena_promote_value(r, "mutate");
        }
    }
    // Issue #6020: skip values already sealed into the workspace. The
    // workspace bits are cleared by mint/mutation, so a set root is already
    // deeply sealed; hashes/pairs/vectors/cells can short-circuit without
    // allocating the worker/seen containers below.
    std::vector<types::EvalValue> work;
    work.reserve(roots.size());
    for (const auto& r : roots) {
        if (types::is_hash(r)) {
            if (aura_hash_is_workspace_reachable(types::as_hash_idx(r)) != 0)
                continue;
        } else if (types::is_pair(r)) {
            if (pair_workspace_reachable_.get(types::as_pair_idx(r)))
                continue;
        } else if (types::is_vector(r)) {
            if (vector_is_workspace_reachable(types::as_vector_idx(r)))
                continue;
        } else if (types::is_cell(r)) {
            if (cell_workspace_root_.get(types::as_cell_id(r)))
                continue;
        } else if (!types::is_closure(r)) {
            continue;
        }
        work.push_back(r);
    }
    if (work.empty())
        return;
    std::vector<std::uint8_t> seen_pair;
    std::vector<std::uint8_t> seen_vec;
    std::vector<std::uint8_t> seen_cell;
    std::unordered_set<std::uint64_t> seen_hash;
    std::unordered_set<std::uint64_t> seen_closure;
    std::unordered_set<std::uint32_t> seen_frame;
    auto consider_frame = [&](auto&& self, EnvId id, int hops) -> void {
        if (hops > ::aura::scale::kBits32 || id == NULL_ENV_ID || !is_valid_env_id(id))
            return;
        if (!seen_frame.insert(static_cast<std::uint32_t>(id)).second)
            return;
        std::vector<types::EvalValue> bound;
        EnvId parent = NULL_ENV_ID;
        {
            std::shared_lock<std::shared_mutex> lk(env_frame_shard_mu(env_frame_shard_index(id)));
            if (!is_valid_env_id(id))
                return;
            const EnvFrame& fr = env_frames_[id];
            bound.reserve(fr.bindings_.size() + fr.bindings_symid_.size());
            for (const auto& b : fr.bindings_)
                bound.push_back(b.second);
            for (const auto& b : fr.bindings_symid_)
                bound.push_back(b.second);
            parent = fr.parent_id;
        }
        for (const auto& b : bound)
            work.push_back(b);
        self(self, parent, hops + 1);
    };
    for (std::size_t i = 0; i < work.size(); ++i) {
        const auto v = work[i];
        if (types::is_hash(v)) {
            const auto hidx = types::as_hash_idx(v);
            if (aura_hash_is_workspace_reachable(hidx) != 0)
                continue;
            if (!seen_hash.insert(hidx).second)
                continue;
            aura_hash_mark_workspace_reachable(hidx);
            std::vector<types::EvalValue> vals;
            {
                std::scoped_lock hlock(hash_tables_mutex());
                if (hidx < g_hash_tables.size() && g_hash_tables[hidx] != nullptr) {
                    auto* ht = g_hash_tables[hidx];
                    const auto* meta = ht->metadata();
                    const auto* values = ht->values();
                    vals.reserve(static_cast<std::size_t>(ht->size));
                    for (std::uint64_t s = 0; s < ht->capacity; ++s) {
                        if (aura::compiler::hash::hash_slot_is_live(meta[s]))
                            vals.push_back(types::EvalValue(values[s]));
                    }
                }
            }
            for (const auto& child : vals)
                work.push_back(child);
            continue;
        }
        if (types::is_pair(v)) {
            const auto idx = types::as_pair_idx(v);
            types::EvalValue car = types::make_void();
            types::EvalValue cdr = types::make_void();
            bool have = false;
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (seen_pair.size() <= idx)
                    seen_pair.resize(idx + 1, 0);
                if (seen_pair[idx] != 0)
                    continue;
                seen_pair[idx] = 1;
                // Issue #5190 follow-up: a pair still marked
                // workspace-reachable was already sealed when it was marked
                // (mint clears the bit; set-car!/set-cdr! seal the value they
                // publish), so its subtree holds no unsealed value. Re-walking
                // it made every top-level set! of an accumulating list
                // O(list length), i.e. a closure-capture loop O(n^2): #5057's
                // 1.2M live closures never reached arena exhaustion and
                // build-test sat in the 900s subprocess timeout.
                if (pair_workspace_reachable_.get(idx))
                    continue;
                pair_workspace_reachable_.set(idx);
                if (idx < pairs_.size()) {
                    car = pairs_.load_car(PairSlotId::from_size(idx));
                    cdr = pairs_.load_cdr(PairSlotId::from_size(idx));
                    have = true;
                }
            }
            if (have) {
                work.push_back(car);
                work.push_back(cdr);
            }
            continue;
        }
        if (types::is_vector(v)) {
            const auto idx = types::as_vector_idx(v);
            std::vector<types::EvalValue> elems;
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (seen_vec.size() <= idx)
                    seen_vec.resize(idx + 1, 0);
                if (seen_vec[idx] != 0)
                    continue;
                seen_vec[idx] = 1;
                // Issue #5190 follow-up: same frontier rule as the pair case
                // above — mint clears the bit and vector-set! seals the value
                // it publishes, so an already-marked vector's elements need no
                // second visit.
                if (vector_workspace_reachable_.size() > idx &&
                    vector_workspace_reachable_[idx] != 0)
                    continue;
                if (vector_workspace_reachable_.size() <= idx)
                    vector_workspace_reachable_.resize(idx + 1, 0);
                vector_workspace_reachable_[idx] = 1;
                if (idx < vector_heap_.size())
                    elems.assign(vector_slot(VectorSlotId::from_size(idx)).begin(),
                                 vector_slot(VectorSlotId::from_size(idx)).end());
            }
            for (const auto& el : elems)
                work.push_back(el);
            continue;
        }
        if (types::is_cell(v)) {
            const auto ci = static_cast<std::size_t>(types::as_cell_id(v));
            if (cell_workspace_root_.get(ci))
                continue;
            types::EvalValue inner = types::make_void();
            bool have = false;
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (seen_cell.size() <= ci)
                    seen_cell.resize(ci + 1, 0);
                if (seen_cell[ci] != 0)
                    continue;
                seen_cell[ci] = 1;
                cell_workspace_root_.set(ci);
                if (ci < cells_.size()) {
                    inner = cells_[ci];
                    have = true;
                }
            }
            if (have)
                work.push_back(inner);
            continue;
        }
        if (types::is_closure(v)) {
            const auto cid = types::as_closure_id(v);
            if (!seen_closure.insert(cid).second)
                continue;
            EnvId env_id = NULL_ENV_ID;
            {
                auto& sh = closures_shards_[closures_shard_index(cid)];
                std::shared_lock<std::shared_mutex> rl(sh.mu);
                auto it = sh.map.find(cid);
                if (it != sh.map.end())
                    env_id = it->second.env_id;
            }
            consider_frame(consider_frame, env_id, 0);
        }
    }
}
} // namespace aura::compiler
// apply_aura_sandbox_env / apply_production_security_defaults:
// header-inline in security_defaults.hh (included via security_capabilities.h).
