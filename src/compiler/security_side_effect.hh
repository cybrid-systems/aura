// security_side_effect.hh — Issue #2057 / #2152: side-effect primitives
// inherit capability / isolation enforcement by construction + dispatch.
//
// ## Rule (for contributors + Agents)
// Any new primitive that performs a real side effect (mutate / FFI /
// network / exec / file write / render / agent self-mod) MUST either:
//   1. Register via add_mutate (mutate:* family) — already enforced, OR
//   2. Call Evaluator::require_effect / require_effect_on_ref at entry, OR
//   3. Set PrimMeta.required_effects so invoke_prim_with_telemetry enforces
//      require_effect automatically (effect_enforced_in_body=false), OR
//   4. Mark PrimMeta.security_exempt=true with a documented reason
//      (comment token SECURITY_EXEMPT: <reason>).
//
// PrimMeta fields (evaluator.ixx, Issue #2057):
//   - required_effects       : Effect bits (kEffectMutate / Ffi / …)
//   - effect_enforced_in_body: true when body/wrapper already checks
//   - security_exempt        : documented exempt (no side effect)
//
// Issue #2152: Primitives::add auto-stamps required_effects from the name
// when unset (infer_required_effects_from_name). Dispatch never skips a
// non-zero required_effects under Restricted/Strict unless body-enforced
// or security_exempt. Last line of defense against novel prim names that
// forget PrimMeta / add_mutate.
//
// Issue #2706: require_effect / require_effect_on_ref are the SOLE public
// side-effect gates. Evaluator::check_and_record_effect is private (security
// TU only). Do NOT call check_and_record_effect from primitives — the
// check_sole_require_effect_2706 linter fails the gate on bare calls.
//
// Gate: scripts/coverage/modules/side_effect_security.py +
// scripts/coverage/modules/sole_require_effect.py (./build.py gate)
// fails if a new effectful name is registered without coverage markers or
// if production TUs call check_and_record_effect directly.
//
// Do NOT open nested namespace aura::compiler::security inside module
// partitions of aura.compiler.evaluator (wrong mangling).

#ifndef AURA_COMPILER_SECURITY_SIDE_EFFECT_HH
#define AURA_COMPILER_SECURITY_SIDE_EFFECT_HH

#include "security_capabilities.h"

#include <cstdint>
#include <string_view>

namespace aura::compiler {

inline constexpr int kSideEffectInheritIssue = 2057;
// Issue #2152: dispatch-level non-bypassable required_effects.
inline constexpr int kDispatchRequiredEffectsIssue = 2152;

// Infer default Effect bits from a primitive name prefix (gate + helpers).
// Issue #2136: tui:*, terminal-present*, c-render-*, c-present-batch are Render.
[[nodiscard]] inline std::uint16_t
infer_required_effects_from_name(std::string_view name) noexcept {
    using namespace security;
    if (name.starts_with("mutate:") || name.starts_with("mutate-"))
        return kEffectMutate;
    // Issue #3725: c-* (c-load / c-func / …) are not ffi:-prefixed.
    // std/ffi's one-shot require_effect used to leave them ungated.
    // Issue #5699: ext:load / ext:func share the std/ffi grant with c-*.
    if (name.starts_with("ffi:") || name.starts_with("ffi-") || name.starts_with("c-") ||
        name.starts_with("ext:"))
        return kEffectFfi;
    // Issue #2625/#2626: render3d/tui/terminal present surface removed.
    // Residual render: / render- names (if any) still map to Render effect.
    if (name.starts_with("render:") || name.starts_with("render-"))
        return kEffectRender;
    if (name.starts_with("tcp-") || name.starts_with("http:") || name.starts_with("http-") ||
        name.starts_with("net:") || name.starts_with("network:") || name == "wait-fd")
        return kEffectNetwork;
    // Issue #4575: write-file's body checks Write only. Dispatch must
    // not also demand Exec, or --allow write cannot lift it while shell
    // (Exec) stays denied. file:write / sys-* / git-* stay Write|Exec.
    if (name == "write-file" || name == "make-directory") // #4917
        return kEffectWrite;
    if (name.starts_with("file:write") || name.starts_with("sys-write") ||
        name.starts_with("sys-open") || name.starts_with("git-"))
        return static_cast<std::uint16_t>(kEffectWrite | kEffectExec);
    if (name.starts_with("exec:") || name.starts_with("exec-") || name.starts_with("syscall") ||
        name.starts_with("sys-exec"))
        return kEffectExec;
    // Issue #2627: auto-evolve-* removed; agent: remains the self-evo surface.
    // Issue #3596: self-mod / agent surfaces demand Mutate | MacroSelfEvo —
    // the same family `effect_for_cap_name` maps to MacroSelfEvo / TenantAdmin
    // (#2489). Mutate-only infer let a Restricted principal holding a plain
    // mutate grant run agent:/synthesize:/strategy: prims with no MSE gate at
    // dispatch (expand sites were already closed by #3378; dispatch name-infer
    // was the residual). Soft / Off: dispatch require_effect stays a no-op.
    if (name == "agent:principal")
        return 0;
    if (name.starts_with("agent:") || name.starts_with("synthesize:") ||
        name.starts_with("strategy:"))
        return static_cast<std::uint16_t>(kEffectMutate | kEffectMacroSelfEvo);
    // Issue #3720: heap-mutate names are not mutate: prefixed, so the
    // dispatch auto-stamp skipped require_effect. Interpreter (hash-set!)
    // / (hash-remove!) / (vector-set!) and their IR/JIT lowerings write
    // process-global tables with zero Mutate grant under Restricted+MT.
    // Hash-ref (read) stays kEffectNone.
    // Issue #4874: vector-fill! is the same in-place vector write as
    // vector-set! (evaluator_primitives_vector.cpp). It was not in this list,
    // so dispatch inferred kEffectNone and the body's inrange tenant consult
    // (which only checks ownership) let a Restricted principal rewrite every
    // slot with no Mutate grant. Sibling of #3720 / #4036.
    if (name == "hash-set!" || name == "hash-remove!" || name == "vector-set!" ||
        name == "vector-fill!")
        return kEffectMutate;
    // Issue #4036: sibling mutators resolved to kEffectNone and skipped the
    // dispatch choke entirely — zero-cap write. set-car!/set-cdr! reach the
    // process-global g_pair_slots (cross-Evaluator) in the idx >= pairs_
    // else-branch; string-fill! overwrites the string-heap slot in place;
    // closure:free! freed any in-range JIT closure id (process-global id
    // space, cross-tenant free). Same choke, same grant model: infer stamps
    // Mutate at add(); dispatch require_effect enforces on every call. Do
    // NOT also body-check (double-consume of single-use, same note as c-*
    // below). Soft/Off: require_effect is a no-op.
    if (name == "set-car!" || name == "set-cdr!" || name == "string-fill!" ||
        name == "mw:closure-free")
        return kEffectMutate;
    // Issue #3725: std/ffi installs c-* after a one-shot require_effect;
    // c-load/c-func bodies did not re-enter the choke, so revoke /
    // single-use / session-exit left native dlopen/dlsym live. Infer
    // stamps required_effects at add() so telemetry require_effect
    // runs on every call. Registration stays (no uninstall race).
    // Soft/Off: require_effect is a no-op. Do not also body-check
    // (would double-consume single-use). Sibling host writes:
    if (name == "shell" || name.starts_with("command-"))
        return kEffectExec;
    // Issue #4919 / #5445: a file copy / delete / rename is a filesystem
    // write, not an exec (same as write-file, #4575): `--allow write` lifts it.
    if (name == "file-copy" || name == "file-delete" || name == "file-rename" ||
        name == "file-write")
        return kEffectWrite;
    // Issue #4452: (aot:reload path) dlopens a caller path. Sibling
    // aot:set/get-region-mask and aot:set/get-module-version do not, so
    // the aot: prefix stays kEffectNone. Exact name stamps kEffectFfi at
    // add() (same choke as c-load). Dispatch require_effect is the gate.
    // Do not also body-check (single-use double-consume). Soft/Off:
    // require_effect is a no-op. The C reload API stays host-callable.
    // Issue #5561: aot:freeze-host spawns cc and writes a .so on a caller
    // path. Same choke. Sibling aot: stats stay kEffectNone.
    if (name == "aot:reload" || name == "aot:freeze-host")
        return kEffectFfi;
    return kEffectNone;
}

// Name looks like a side-effect primitive (for static gate + tests).
[[nodiscard]] inline bool is_side_effect_prim_name(std::string_view name) noexcept {
    return infer_required_effects_from_name(name) != security::kEffectNone;
}

// Issue #2152: effective Effect bits for dispatch / registration.
// Prefer explicit PrimMeta.required_effects; when zero and not exempt,
// fall back to name inference so prefix-matched prims cannot skip the gate.
// security_exempt → 0 (no enforce). effect_enforced_in_body is ignored here
// (caller still skips require_effect when body already checks).
[[nodiscard]] inline std::uint16_t effective_required_effects(std::string_view name,
                                                              std::uint16_t meta_required_effects,
                                                              bool security_exempt) noexcept {
    if (security_exempt)
        return security::kEffectNone;
    if (meta_required_effects != 0)
        return meta_required_effects;
    return infer_required_effects_from_name(name);
}

// Agent-searchable pattern token (also used by the static gate).
inline constexpr const char* kSideEffectPrimPatternToken = "AURA_SIDE_EFFECT_PRIM";
// Issue #2152: documented exempt reason token (gate requires this on allowlist).
inline constexpr const char* kSecurityExemptReasonToken = "SECURITY_EXEMPT:";

} // namespace aura::compiler

// Macro doc token for Agent / gate grep (does not expand to code by itself).
// Search for AURA_SIDE_EFFECT_PRIM in source when reviewing new effectful prims.
#define AURA_SIDE_EFFECT_PRIM_DOC                                                                  \
    "Issue #2057/#2152: side-effect prims must use add_mutate / require_effect / "                 \
    "PrimMeta.required_effects or document security_exempt (SECURITY_EXEMPT: reason). "            \
    "Dispatch auto-stamps + enforces name-inferred effects. See security_side_effect.hh."

#endif // AURA_COMPILER_SECURITY_SIDE_EFFECT_HH
