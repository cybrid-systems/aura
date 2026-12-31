// security_capabilities.h — capability names for Issue #676 sandbox model.

#ifndef AURA_COMPILER_SECURITY_CAPABILITIES_H
#define AURA_COMPILER_SECURITY_CAPABILITIES_H

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

extern "C" std::uint64_t aura_fiber_current_id();

namespace aura::compiler::security {

inline constexpr const char* kCapWildcard = "*";
// Issue #1416: sandbox capability for kPrimSecSandboxed tier dispatch gate.
inline constexpr const char* kCapSandbox = "sandbox";
inline constexpr const char* kCapMutate = "mutate";
inline constexpr const char* kCapIo = "io";
inline constexpr const char* kCapIoRead = "io-read";
inline constexpr const char* kCapIoWrite = "io-write";
inline constexpr const char* kCapExec = "exec";

// Issues #1187/#1192 Phase 1: first-class capability effect names
// (bound to provenance / sandbox enforcement in follow-up peels).
inline constexpr const char* kCapFfi = "ffi";
inline constexpr const char* kCapNetwork = "network";
inline constexpr const char* kCapRender = "render";
inline constexpr const char* kCapTenantAdmin = "tenant-admin";

// Issue #1232 Phase 1: agent / self-evolution capability gates.
// Issue #2489: self-evo / synthesize / strategy promoted into the Effect
// matrix (→ MacroSelfEvo) so has_capability / grant_epoch / fiber bind share
// one authority with Mutate / FFI.
inline constexpr const char* kCapSelfEvo = "self-evo";
inline constexpr const char* kCapSynthesize = "synthesize";
inline constexpr const char* kCapStrategy = "strategy";
// Issue #2023: macro expansion self-evolution policy gate (depth/passes).
inline constexpr const char* kCapMacroSelfEvo = "macro-self-evo";

// Issue #3141: kCapWildcard write-fence — production caller holding
// kCapWildcard but NOT explicit TenantAdmin cannot write privilege-bearing
// cap names ("self-evo"/"synthesize"/"strategy"/"tenant-admin"/"capability"/
// "agent"/"workspace"/"fiber") via string-path grant_capability. Closes
// privilege escalation via wildcard → full Effect mask → check passes →
// grant succeeds. Counter lives in src/core/capability_model.hh
// (`capability_wildcard_write_fence_deny_total`); query surface wired via
// `aura::core::capability::capability_wildcard_write_fence_deny_total_v_read()`.

// Issue #3144: kCapWildcard持卡但不显式 TenantAdmin → effects_for() 查询 path
// strip TenantAdmin + MacroSelfEvo bits (caller cannot pass
// require_effect(TenantAdmin); 独立于 #3141 grant_capability 字符串 path
// 的查询 path)。 Closes privilege escalation via wildcard → full Effect mask →
// check passes. Soft/Off zero-cost (no strip; wildcard contract preserved).
// Counter lives in src/core/capability_model.hh
// (`wildcard_strip_tenant_admin_effect_total`); query surface wired via
// `aura::core::capability::wildcard_strip_tenant_admin_effect_total_v_read()`.

// Issues #1293/#1294/#1295 Phase 1: compile / fiber / workspace / exception
// control capability gates (retrofit scaffold for systematic coverage).
inline constexpr const char* kCapCompile = "compile";
inline constexpr const char* kCapCompileStats = "compile-stats";
inline constexpr const char* kCapCompileDirty = "compile-dirty";
inline constexpr const char* kCapCompileDeopt = "compile-deopt";
inline constexpr const char* kCapFiber = "fiber";
inline constexpr const char* kCapWorkspace = "workspace";
inline constexpr const char* kCapExceptionControl = "exception-control";
inline constexpr const char* kCapMacro = "macro";
inline constexpr const char* kCapQuery = "query";

// Issues #1325–#1330 Phase 1: architecture reduction + cap retrofit scaffold.
// Full Phase 5 gates all remaining ~50 primitives; these names land early so
// Phases 1–4 can wire deny_* helpers incrementally.
// Issue #2489: capability / agent / sys-read / sys-write / sys-open promoted
// into the Effect matrix (→ TenantAdmin / Syscall|Read / Syscall|Write).
inline constexpr const char* kCapCapability = "capability"; // cap:grant / cap:revoke → TenantAdmin
inline constexpr const char* kCapAgent = "agent";           // agent:tick bridge → TenantAdmin
inline constexpr const char* kCapSysRead = "sys-read";      // raw sys-read binding → Syscall|Read
inline constexpr const char* kCapSysWrite = "sys-write";    // raw sys-write binding → Syscall|Write
inline constexpr const char* kCapSysOpen = "sys-open";      // raw sys-open binding → Syscall|Write
inline constexpr const char* kCapSyscall = "syscall";       // high-risk arbitrary syscall → Syscall

// Effect bit tags (mirror aura.core.capability_model Effect enum).
inline constexpr std::uint16_t kEffectNone = 0;
inline constexpr std::uint16_t kEffectRead = 1 << 0;
inline constexpr std::uint16_t kEffectWrite = 1 << 1;
inline constexpr std::uint16_t kEffectExec = 1 << 2;
inline constexpr std::uint16_t kEffectMutate = 1 << 3;
inline constexpr std::uint16_t kEffectNetwork = 1 << 4;
inline constexpr std::uint16_t kEffectFfi = 1 << 5;
inline constexpr std::uint16_t kEffectRender = 1 << 6;
inline constexpr std::uint16_t kEffectMacroSelfEvo = 1 << 7; // Issue #2023
// Issue #2387: previously string-only sensitive caps in the Effect matrix.
inline constexpr std::uint16_t kEffectTenantAdmin = 1 << 8;
inline constexpr std::uint16_t kEffectSyscall = 1 << 9;

// Issue #2076: unified Agent-readable deny reason formatter.
// Shape: "effect-denied: <EffectName> not granted tenant=<id> op=<op>"
// Stable string literal so Agents can parse / grep / dashboard.
// Inline in the header so test TUs (and the mutate deny path in
// evaluator_primitives_mutate.cpp) can call it without a separate
// linker symbol — header-only avoids the libaura_test_objects link
// dependency on the evaluator module.
inline std::string format_deny_reason(std::uint16_t effect_bits, std::uint64_t tenant_id,
                                      std::string_view op) {
    auto name = [effect_bits]() -> const char* {
        if (effect_bits & kEffectMutate)
            return "mutate";
        if (effect_bits & kEffectFfi)
            return "ffi";
        if (effect_bits & kEffectNetwork)
            return "network";
        if (effect_bits & kEffectExec)
            return "exec";
        if (effect_bits & kEffectRender)
            return "render";
        if (effect_bits & kEffectWrite)
            return "write";
        if (effect_bits & kEffectRead)
            return "read";
        if (effect_bits & kEffectMacroSelfEvo)
            return "macro-self-evo";
        if (effect_bits & kEffectTenantAdmin)
            return "tenant-admin";
        if (effect_bits & kEffectSyscall)
            return "syscall";
        return "unknown";
    };
    return std::format("effect-denied: {} not granted tenant={} op={}", name(), tenant_id, op);
}

// Issue #4876: user-facing text for a macro expansion refusal. The hygiene
// limit reason "capability-deny" (sentinel 7, #3304) is an internal code
// agents key on; the Diagnostic a user (or a `try`/`catch`) sees carries
// the actionable explanation instead. Every other reason is unchanged.
inline constexpr std::string_view kMacroSelfEvoDenyMessage =
    "effect-denied: macro-self-evo not granted; user macros need MacroSelfEvo "
    "(aura soft does not grant it; run with --preset dev, --preset ci or --grant macro)";
inline std::string macro_limit_user_reason(const char* why, std::string_view fallback) {
    std::string_view reason_text = fallback;
    if (why != nullptr && *why != '\0')
        reason_text = why;
    if (reason_text == "capability-deny")
        return std::string(kMacroSelfEvoDenyMessage);
    return std::string(reason_text);
}

// Issue #2076 / #2053: production defaults — declarations only.
// Definitions are header-inline in security_defaults.hh (include that
// header at call sites: main, tests, evaluator_security). Keeping
// definitions out of this light header avoids pulling WAL/audit into
// every security_capabilities consumer.
void apply_aura_sandbox_env(bool ignore_sandbox_off = false) noexcept;
void apply_production_security_defaults(bool ignore_sandbox_off = false) noexcept;

// Issue #2053 stamp for query surfaces / Agent discovery.
inline constexpr int kProductionSecurityDefaultsIssue = 2053;

// Issue #2182: production LinearEnforceMode::Strict under
// apply_production_security_defaults (Soft when AURA_SANDBOX=off).
inline constexpr int kLinearEnforceProductionDefaultsIssue = 2182;

// Issue #2185: production reject_apply_on_provenance_miss under
// apply_production_security_defaults (soft when AURA_SANDBOX=off).
// Issue #2221: production require_blame_complete_on_commit under
// apply_production_security_defaults (observe-only when AURA_SANDBOX=off).
inline constexpr int kCoercionProvenanceRejectProductionIssue = 2185;

// Issue #2057: side-effect primitives inherit capability enforcement by
// construction. See security_side_effect.hh +
// scripts/coverage/modules/side_effect_security.py. Rule: new
// mutate/ffi/render/exec/file-write prims MUST use add_mutate, require_effect,
// PrimMeta.required_effects, or documented security_exempt.
inline constexpr int kSideEffectInheritIssue = 2057;

// Issue #1163/#1164/#1165/#2485/#2487: refuse process-memory / device-memory
// paths for any user-supplied path open/read/load primitive (read-file,
// write-file, load, sys-open, …). Empty path is denied. /proc/*/mem and
// well-known absolute sensitive prefixes are denied.
// Header-inline so file / io / eval TUs share one policy without link deps.
[[nodiscard]] inline bool path_is_denied(std::string_view path) noexcept {
    if (path.empty())
        return true;
    static constexpr const char* kDenied[] = {
        "/proc/self/mem", "/proc/self/mem/", "/dev/mem", "/dev/kmem", "/proc/kcore",
    };
    for (auto* d : kDenied) {
        if (path == d || path.starts_with(std::string(d) + "/"))
            return true;
    }
    if (path.starts_with("/proc/") &&
        (path.ends_with("/mem") || path.find("/mem/") != std::string_view::npos))
        return true;
    return false;
}

// Issue #2487: sys-open path TOCTOU + sensitive-path hardening stamp.
inline constexpr int kSysOpenPathHardenIssue = 2487;

// Panic-checkpoint restore reinstalls the runtime's saved workspace
// through set-code. That stack is the undo, not a caller install.
// Non-zero only on that call. User set-code, deserialize, gc, and
// ast:restore stay on the Mutate choke (Issue #4400).
inline int& panic_checkpoint_reinstall_depth() noexcept {
    static thread_local int depth = 0;
    return depth;
}

} // namespace aura::compiler::security

#endif // AURA_COMPILER_SECURITY_CAPABILITIES_H