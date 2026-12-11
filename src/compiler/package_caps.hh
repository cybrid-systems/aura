// package_caps.hh — per-package capability declaration (#5700).
//
// A package names the capabilities it needs. The loader stamps each module
// with that package. require_effect then admits only the intersection of
// the application grant and the declaration. This header does not parse the
// manifest schema: unknown capability strings stay valid there and grant
// nothing here.

#ifndef AURA_COMPILER_PACKAGE_CAPS_HH
#define AURA_COMPILER_PACKAGE_CAPS_HH

#include "security_capabilities.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace aura::compiler::pkgcap {

inline constexpr std::uint8_t kKindRoot = 0;
inline constexpr std::uint8_t kKindStd = 1;
inline constexpr std::uint8_t kKindNamed = 2;

// Bits a package may declare. Render, tenant-admin, and syscall stay
// process grants and are not intersected.
inline constexpr std::uint16_t kPackageCapMask = static_cast<std::uint16_t>(
    static_cast<unsigned>(security::kEffectRead) | static_cast<unsigned>(security::kEffectWrite) |
    static_cast<unsigned>(security::kEffectExec) | static_cast<unsigned>(security::kEffectMutate) |
    static_cast<unsigned>(security::kEffectNetwork) | static_cast<unsigned>(security::kEffectFfi) |
    static_cast<unsigned>(security::kEffectMacroSelfEvo));

// Declaration order used by `aura pkg audit` and `aura pkg lint`.
struct CapabilityName {
    std::uint16_t bit;
    const char* name;
};

inline constexpr CapabilityName kCapabilityOrder[] = {
    {security::kEffectNetwork, "network"},
    {security::kEffectRead, "io-read"},
    {security::kEffectWrite, "io-write"},
    {security::kEffectExec, "exec"},
    {security::kEffectFfi, "ffi"},
    {security::kEffectMutate, "mutate"},
    {security::kEffectMacroSelfEvo, "self-evo"},
};

// One declaration token. An unknown string grants nothing.
[[nodiscard]] inline std::uint16_t capability_bit(std::string_view token) noexcept {
    for (const CapabilityName& item : kCapabilityOrder) {
        if (token == item.name)
            return item.bit;
    }
    return 0;
}

// Comma-separated names, or "(none)" when no package bit is set.
[[nodiscard]] inline std::string format_capability_bits(std::uint16_t bits) {
    if (bits == 0)
        return "(none)";
    std::string out;
    for (const CapabilityName& item : kCapabilityOrder) {
        if ((bits & item.bit) == 0)
            continue;
        if (!out.empty())
            out += ", ";
        out += item.name;
    }
    if (out.empty())
        return "(none)";
    return out;
}

// First declared-capability name in the deny order, or "unknown".
[[nodiscard]] inline const char* first_package_cap_name(std::uint16_t bits) noexcept {
    if ((bits & security::kEffectMutate) != 0)
        return "mutate";
    if ((bits & security::kEffectFfi) != 0)
        return "ffi";
    if ((bits & security::kEffectNetwork) != 0)
        return "network";
    if ((bits & security::kEffectExec) != 0)
        return "exec";
    if ((bits & security::kEffectWrite) != 0)
        return "io-write";
    if ((bits & security::kEffectRead) != 0)
        return "io-read";
    if ((bits & security::kEffectMacroSelfEvo) != 0)
        return "self-evo";
    return "unknown";
}

struct ModulePackage {
    std::uint8_t kind = kKindRoot;
    std::string name;
    std::uint16_t declared = 0;
    bool needs_allow_native = false;
    std::string directory;
};

struct AuditRow {
    std::string name;
    std::uint16_t declared = 0;
    bool needs_allow_native = false;
    bool allow_native = false;
};

struct PresetGrant {
    std::uint16_t bits = security::kEffectRead;
    bool ok = true;
    std::string error;
};

// Nearest aura.toml. AURA_PKG_PROJECT is root even when that file has
// [package]. /lib/std/ is std. A toml without [package] is root.
[[nodiscard]] ModulePackage classify_loaded_module(std::string_view resolved_path,
                                                   std::string_view project_dir);

// Issue #5823: the [package] name in <project_dir>/aura.toml, or "" when
// the file is missing or has no [package] table (or no name).
[[nodiscard]] std::string declared_package_name(std::string_view project_dir);

// Application aura.toml [allow-native] <name> = true. Missing file is false.
[[nodiscard]] bool application_allows_native(std::string_view project_dir,
                                             std::string_view package_dir,
                                             std::string_view package_name);

// Path dependencies, vendor/*/aura.toml, and aura.lock path+ sources.
// Does not fetch and does not write the lock.
[[nodiscard]] std::vector<AuditRow> audit_packages(std::string_view project_dir);

[[nodiscard]] std::string format_audit(const std::vector<AuditRow>& rows, std::uint16_t grant);

// dev/ci grant mutate|read|write; --grant adds the same tokens as aura run.
// An empty preset is the restricted default (io-read). Sandbox off grants
// every package capability. prod accepts only network, ffi and mutate:rebind
// (the latter is a process grant and adds no package bit).
[[nodiscard]] PresetGrant grant_from_preset(std::string_view preset, std::string_view grants,
                                            bool sandbox_off);

// Top-level `preset = "..."` in the project aura.toml, before any table.
[[nodiscard]] std::string project_preset(std::string_view project_dir);

} // namespace aura::compiler::pkgcap

#endif
