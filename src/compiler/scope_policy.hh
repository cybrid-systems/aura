// scope_policy.hh — Issue #6248/#6249: target-scoped network/exec grants and
// agent secret-file boundary. Process-global, set at startup before forms run.
#ifndef AURA_COMPILER_SCOPE_POLICY_HH
#define AURA_COMPILER_SCOPE_POLICY_HH

#include "compiler/read_scope.hh"
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace aura::compiler::security {

struct ScopePolicy {
    bool net_scoped = false;
    std::vector<std::string> net_hosts;
    bool exec_scoped = false;
    std::vector<std::string> exec_cmds;
    bool ffi_scoped = false;
    std::vector<std::string> ffi_libs;
};

inline ScopePolicy& scope_policy_storage() noexcept {
    static ScopePolicy policy;
    return policy;
}

inline void reset_scope_policies() noexcept {
    auto& policy = scope_policy_storage();
    policy.net_scoped = false;
    policy.net_hosts.clear();
    policy.exec_scoped = false;
    policy.exec_cmds.clear();
    policy.ffi_scoped = false;
    policy.ffi_libs.clear();
}

inline void add_net_scope(std::string_view pattern) {
    auto& policy = scope_policy_storage();
    if (pattern.empty() || pattern == "*") {
        policy.net_scoped = false;
        policy.net_hosts.clear();
        return;
    }
    policy.net_scoped = true;
    policy.net_hosts.emplace_back(pattern);
}

inline void add_exec_scope(std::string_view pattern) {
    auto& policy = scope_policy_storage();
    if (pattern.empty() || pattern == "*") {
        policy.exec_scoped = false;
        policy.exec_cmds.clear();
        return;
    }
    policy.exec_scoped = true;
    policy.exec_cmds.emplace_back(pattern);
}

inline void add_ffi_scope(std::string_view pattern) {
    auto& policy = scope_policy_storage();
    if (pattern.empty() || pattern == "*") {
        policy.ffi_scoped = false;
        policy.ffi_libs.clear();
        return;
    }
    policy.ffi_scoped = true;
    policy.ffi_libs.emplace_back(pattern);
}

inline std::string lower_ascii(std::string_view text) {
    std::string result(text);
    for (char& character : result)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    return result;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
inline bool ipv4_in_cidr(std::string_view host_text, std::string_view pattern) {
    const auto slash = pattern.find('/');
    if (slash == std::string_view::npos)
        return false;
    unsigned long address = 0;
    int octets = 0;
    std::size_t pos = 0;
    while (pos < slash) {
        unsigned long octet = 0;
        bool any = false;
        while (pos < slash && pattern[pos] >= '0' && pattern[pos] <= '9') {
            octet = octet * 10 + static_cast<unsigned long>(pattern[pos] - '0');
            ++pos;
            any = true;
        }
        if (!any || octet > 255)
            return false;
        address = address * 256ul + octet;
        ++octets;
        if (pos < slash) {
            if (pattern[pos] != '.')
                return false;
            ++pos;
        }
    }
    if (octets != 4 || pos != slash)
        return false;
    unsigned long target = 0;
    int target_octets = 0;
    std::size_t target_pos = 0;
    while (target_pos < host_text.size()) {
        unsigned long octet = 0;
        bool any = false;
        while (target_pos < host_text.size() && host_text[target_pos] >= '0' &&
               host_text[target_pos] <= '9') {
            octet = octet * 10 + static_cast<unsigned long>(host_text[target_pos] - '0');
            ++target_pos;
            any = true;
        }
        if (!any || octet > 255)
            return false;
        target = target * 256ul + octet;
        ++target_octets;
        if (target_pos < host_text.size()) {
            if (host_text[target_pos] != '.')
                return false;
            ++target_pos;
        }
    }
    if (target_octets != 4)
        return false;
    const auto bits = std::strtoul(std::string(pattern.substr(slash + 1)).c_str(), nullptr, 10);
    if (bits == 0)
        return true;
    if (bits > 32)
        return false;
    const std::uint64_t mask =
        bits == 32 ? 0xFFFFFFFFull : (0xFFFFFFFFull << (32 - bits)) & 0xFFFFFFFFull;
    return (static_cast<std::uint64_t>(address) & mask) ==
           (static_cast<std::uint64_t>(target) & mask);
}

inline bool host_in_net_scope(std::string_view host) {
    const auto& policy = scope_policy_storage();
    if (!policy.net_scoped || policy.net_hosts.empty())
        return true;
    std::string lowered = lower_ascii(host);
    if (lowered.size() >= 2 && lowered.front() == '[' && lowered.back() == ']')
        lowered = lowered.substr(1, lowered.size() - 2);
    for (const auto& raw : policy.net_hosts) {
        std::string pattern = lower_ascii(raw);
        if (pattern.empty())
            continue;
        if (pattern.starts_with("*."))
            pattern.erase(0, 1); // "*.x" -> ".x"
        if (pattern == lowered)
            return true;
        if (pattern.front() == '.' && lowered.size() > pattern.size() &&
            lowered.compare(lowered.size() - pattern.size(), pattern.size(), pattern) == 0)
            return true;
        if (ipv4_in_cidr(lowered, pattern))
            return true;
    }
    return false;
}

inline std::string_view first_command_word(std::string_view command) {
    while (!command.empty() && (command.front() == ' ' || command.front() == '\t'))
        command.remove_prefix(1);
    const auto end = command.find_first_of(" \t\r\n");
    if (end == std::string_view::npos)
        return command;
    return command.substr(0, end);
}

inline bool command_has_shell_meta(std::string_view command) noexcept {
    for (const char chr : command) {
        switch (chr) {
            case ';':
            case '&':
            case '|':
            case '$':
            case '`':
            case '(':
            case ')':
            case '<':
            case '>':
            case '\n':
            case '\r':
            case '\\':
            case '\0':
                return true;
            default:
                break;
        }
    }
    return false;
}

inline bool command_in_exec_scope(std::string_view command) {
    const auto& policy = scope_policy_storage();
    if (!policy.exec_scoped || policy.exec_cmds.empty())
        return true;
    if (command_has_shell_meta(command))
        return false;
    const auto word = first_command_word(command);
    if (word.empty())
        return false;
    const auto slash = word.find_last_of('/');
    const auto base = word.substr(slash == std::string_view::npos ? 0 : slash + 1);
    for (const auto& pattern : policy.exec_cmds) {
        if (pattern.empty())
            continue;
        if (pattern == word)
            return true;
        if (pattern.find('/') == std::string::npos && pattern == base)
            return true;
    }
    return false;
}

inline bool lib_in_ffi_scope(std::string_view library) {
    const auto& policy = scope_policy_storage();
    if (!policy.ffi_scoped || policy.ffi_libs.empty())
        return true;
    if (library.empty())
        return false;
    const auto lib_slash = library.find_last_of('/');
    const auto lib_base = library.substr(lib_slash == std::string_view::npos ? 0 : lib_slash + 1);
    const auto lib_norm = std::filesystem::path(std::string(library)).lexically_normal();
    const auto lib_canon = read_scope_canonical(std::filesystem::path(std::string(library)));
    for (const auto& pattern : policy.ffi_libs) {
        if (pattern.empty())
            continue;
        if (pattern == library)
            return true;
        if (pattern.find('/') == std::string::npos) {
            if (pattern == lib_base)
                return true;
            continue;
        }
        const auto pat_norm = std::filesystem::path(pattern).lexically_normal();
        if (!pat_norm.empty() && pat_norm == lib_norm)
            return true;
        if (!lib_canon.empty()) {
            const auto pat_canon = read_scope_canonical(std::filesystem::path(pattern));
            if (!pat_canon.empty() && pat_canon == lib_canon)
                return true;
        }
    }
    return false;
}

inline std::filesystem::path secret_store_dir() {
    if (const char* env = std::getenv("AURA_SECRET_STORE"); env != nullptr && *env != '\0')
        return read_scope_canonical(env);
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0')
        return read_scope_canonical(std::filesystem::path(home) / ".aura" / "secrets");
    return {};
}

inline bool path_in_secret_store(std::string_view path) {
    const auto dir = secret_store_dir();
    if (dir.empty())
        return false;
    try {
        const auto target = read_scope_canonical(std::filesystem::path(std::string(path)));
        if (target.empty())
            return false;
        const auto relative = target.lexically_relative(dir);
        if (relative.empty())
            return false;
        const auto first = *relative.begin();
        return first != ".." && !relative.is_absolute();
    } catch (...) {
        return false;
    }
}

} // namespace aura::compiler::security

#endif // AURA_COMPILER_SCOPE_POLICY_HH
