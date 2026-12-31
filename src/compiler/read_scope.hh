// read_scope.hh — Issue #6240: path-scoped Read for production/default
// Restricted runs and explicit `--grant read:DIR/`.
//
// When a scope is set, host read primitives (read-file, load, file-exists?,
// directory-list, file-size, file-copy source) must resolve at or under one
// of its roots. Paths are resolved first (weakly_canonical), so `..` escapes
// and symlinks pointing outside the root are refused. No scope = Read applies
// to every path (dev / ci / bare read grant). Set once at startup, before any
// form runs; read-only afterwards.

#ifndef AURA_COMPILER_READ_SCOPE_HH
#define AURA_COMPILER_READ_SCOPE_HH

#include <array>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace aura::compiler::security {

struct ReadScope {
    std::vector<std::filesystem::path> roots; // weakly_canonical, absolute
    std::vector<std::string> root_strings;
    std::string label; // as the user/config named them
};

inline ReadScope& read_scope_storage() noexcept {
    static ReadScope scope;
    return scope;
}

[[nodiscard]] inline bool read_scope_active() noexcept {
    return !read_scope_storage().roots.empty();
}

[[nodiscard]] inline const std::string& read_scope_label() noexcept {
    return read_scope_storage().label;
}

[[nodiscard]] inline std::filesystem::path
read_scope_canonical(const std::filesystem::path& input_path) {
    std::error_code error;
    const auto absolute_path = std::filesystem::absolute(input_path, error);
    if (error)
        return {};
    const auto canonical_path = std::filesystem::weakly_canonical(absolute_path, error);
    if (error)
        return absolute_path.lexically_normal();
    return canonical_path.lexically_normal();
}

inline void set_read_scope(const std::vector<std::string>& specs) {
    auto& scope = read_scope_storage();
    scope.roots.clear();
    scope.root_strings.clear();
    scope.label.clear();
    for (const auto& spec : specs) {
        if (spec.empty())
            continue;
        auto root = read_scope_canonical(spec);
        if (root.empty())
            continue;
        std::string root_str = root.string();
        while (root_str.size() > 1 && root_str.back() == '/')
            root_str.pop_back();
        scope.root_strings.push_back(std::move(root_str));
        scope.roots.push_back(std::move(root));
        if (!scope.label.empty())
            scope.label += ", ";
        scope.label += spec;
    }
}

inline void clear_read_scope() noexcept {
    auto& scope = read_scope_storage();
    scope.roots.clear();
    scope.root_strings.clear();
    scope.label.clear();
}

[[nodiscard]] inline bool canonical_str_in_roots(std::string_view target,
                                                 const std::vector<std::string>& roots) noexcept {
    for (const auto& root : roots) {
        if (target == root)
            return true;
        if (root == "/")
            return !target.empty() && target.front() == '/';
        if (target.size() > root.size() && target.starts_with(root) && target[root.size()] == '/')
            return true;
    }
    return false;
}

[[nodiscard]] inline bool path_in_read_scope(std::string_view path) noexcept {
    const auto& scope = read_scope_storage();
    if (scope.root_strings.empty())
        return true;
    try {
        std::string path_str(path);
        std::array<char, PATH_MAX> resolved_buf{};
        if (::realpath(path_str.c_str(), resolved_buf.data()) != nullptr) {
            return canonical_str_in_roots(resolved_buf.data(), scope.root_strings);
        }
        const auto target = read_scope_canonical(std::filesystem::path(std::move(path_str)));
        if (target.empty())
            return false;
        return canonical_str_in_roots(target.string(), scope.root_strings);
    } catch (...) {
        return false;
    }
}

[[nodiscard]] inline std::string read_scope_deny_reason(std::string_view operation,
                                                        std::string_view path) {
    return std::format("effect-denied: read-path not granted for {} (readable: {}) op={}", path,
                       read_scope_label(), operation);
}

} // namespace aura::compiler::security

#endif // AURA_COMPILER_READ_SCOPE_HH
