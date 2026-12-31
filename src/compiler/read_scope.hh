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

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace aura::compiler::security {

struct ReadScope {
    std::vector<std::filesystem::path> roots; // weakly_canonical, absolute
    std::string label;                        // as the user/config named them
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
    scope.label.clear();
    for (const auto& spec : specs) {
        if (spec.empty())
            continue;
        auto root = read_scope_canonical(spec);
        if (root.empty())
            continue;
        scope.roots.push_back(std::move(root));
        if (!scope.label.empty())
            scope.label += ", ";
        scope.label += spec;
    }
}

inline void clear_read_scope() noexcept {
    auto& scope = read_scope_storage();
    scope.roots.clear();
    scope.label.clear();
}

[[nodiscard]] inline bool path_in_read_scope(std::string_view path) noexcept {
    const auto& scope = read_scope_storage();
    if (scope.roots.empty())
        return true;
    try {
        const auto target = read_scope_canonical(std::filesystem::path(std::string(path)));
        if (target.empty())
            return false;
        for (const auto& root : scope.roots) {
            const auto relative = target.lexically_relative(root);
            if (relative.empty())
                continue;
            const auto first = *relative.begin();
            if (first == ".." || relative.is_absolute())
                continue;
            return true;
        }
    } catch (...) {
        return false;
    }
    return false;
}

[[nodiscard]] inline std::string read_scope_deny_reason(std::string_view operation,
                                                        std::string_view path) {
    return std::format("effect-denied: read-path not granted for {} (readable: {}) op={}", path,
                       read_scope_label(), operation);
}

} // namespace aura::compiler::security

#endif // AURA_COMPILER_READ_SCOPE_HH
