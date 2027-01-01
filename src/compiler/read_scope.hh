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
#include <cerrno>
#include <climits>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <iterator>

namespace aura::compiler::security {

struct ReadScope {
    std::vector<std::filesystem::path> roots; // weakly_canonical, absolute
    std::vector<std::string> root_strings;
    std::vector<int> root_fds; // O_PATH|O_DIRECTORY on each canonical root; -1 if unopened
    std::string label;         // as the user/config named them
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

inline void close_read_scope_fds(ReadScope& scope) noexcept {
    for (const int root_fd : scope.root_fds) {
        if (root_fd >= 0)
            ::close(root_fd);
    }
    scope.root_fds.clear();
}

inline void refresh_read_scope_cwd_root(ReadScope& scope) noexcept;
[[nodiscard]] inline int read_scope_open_directory(const char* path) noexcept;
inline int& read_scope_cwd_root_fd() noexcept;

inline void set_read_scope(const std::vector<std::string>& specs) {
    auto& scope = read_scope_storage();
    close_read_scope_fds(scope);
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
        scope.root_fds.push_back(read_scope_open_directory(root_str.c_str()));
        scope.root_strings.push_back(std::move(root_str));
        scope.roots.push_back(std::move(root));
        if (!scope.label.empty())
            scope.label += ", ";
        scope.label += spec;
    }
    refresh_read_scope_cwd_root(scope);
}

inline void clear_read_scope() noexcept {
    auto& scope = read_scope_storage();
    read_scope_cwd_root_fd() = -1;
    close_read_scope_fds(scope);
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


#ifdef SYS_openat2
inline constexpr long kReadScopeSysOpenat2 = SYS_openat2;
#else
inline constexpr long kReadScopeSysOpenat2 = 437;
#endif
inline constexpr std::uint64_t kReadScopeResolveNoMagiclinks = 0x02;
inline constexpr std::uint64_t kReadScopeResolveBeneath = 0x08;

struct ReadScopeOpenHow {
    std::uint64_t flags = 0;
    std::uint64_t mode = 0;
    std::uint64_t resolve = 0;
};

// Root fd such that the cwd recorded by set_read_scope is that root or a
// descendant of it. -1 when cwd is outside every root. The Aura process does
// not change its cwd after startup (exec children chdir only after fork), so
// a relative lookup that stays beneath cwd also stays beneath this root.
inline int& read_scope_cwd_root_fd() noexcept {
    static int root_fd = -1;
    return root_fd;
}

inline void refresh_read_scope_cwd_root(ReadScope& scope) noexcept {
    read_scope_cwd_root_fd() = -1;
    std::array<char, PATH_MAX> cwd{};
    if (::realpath(".", cwd.data()) == nullptr)
        return;
    const std::string_view cwd_view(cwd.data());
    for (std::size_t index = 0; index < scope.root_fds.size(); ++index) {
        if (scope.root_fds[index] < 0)
            continue;
        if (canonical_str_in_roots(cwd_view, std::vector<std::string>{scope.root_strings[index]})) {
            read_scope_cwd_root_fd() = scope.root_fds[index];
            return;
        }
    }
}

[[nodiscard]] inline bool read_scope_has_dotdot(std::string_view path) noexcept {
    std::size_t index = 0;
    while (index < path.size()) {
        while (index < path.size() && path[index] == '/')
            ++index;
        const std::size_t start = index;
        while (index < path.size() && path[index] != '/')
            ++index;
        if (index - start == 2 && path[start] == '.' && path[start + 1] == '.')
            return true;
    }
    return false;
}

[[nodiscard]] inline bool read_scope_copy_cstr(std::string_view path,
                                               std::array<char, PATH_MAX>& out) noexcept {
    if (path.empty() || path.size() >= out.size() || path.find('\0') != std::string_view::npos)
        return false;
    std::memcpy(out.data(), path.data(), path.size());
    *std::next(out.begin(), static_cast<std::ptrdiff_t>(path.size())) = '\0';
    return true;
}

// Returns a directory fd and a path relative to it when an openat2
// RESOLVE_BENEATH lookup can prove the path stays inside a root.
// dirfd AT_FDCWD means "relative to cwd, and cwd is beneath a root".
struct ReadScopeLookup {
    int dirfd = AT_FDCWD;
    const char* rel = nullptr;
};

[[nodiscard]] inline bool read_scope_lookup_for(std::string_view path,
                                                std::array<char, PATH_MAX>& cpath,
                                                ReadScopeLookup& out) noexcept {
    const auto& scope = read_scope_storage();
    if (scope.root_fds.empty() || read_scope_has_dotdot(path))
        return false;
    if (!read_scope_copy_cstr(path, cpath))
        return false;
    if (path.front() != '/') {
        if (read_scope_cwd_root_fd() < 0)
            return false;
        out.dirfd = AT_FDCWD;
        out.rel = cpath.data();
        return true;
    }
    for (std::size_t index = 0; index < scope.root_fds.size(); ++index) {
        const int root_fd = scope.root_fds[index];
        if (root_fd < 0)
            continue;
        const auto& root = scope.root_strings[index];
        const char* rel = nullptr;
        if (path == root) {
            rel = ".";
        } else if (root == "/") {
            rel = std::string_view(cpath.data(), path.size()).substr(1).data();
        } else if (path.size() > root.size() && path.starts_with(root) &&
                   path[root.size()] == '/') {
            rel = std::string_view(cpath.data(), path.size()).substr(root.size() + 1).data();
        } else {
            continue;
        }
        if (*rel == '\0')
            rel = ".";
        out.dirfd = root_fd;
        out.rel = rel;
        return true;
    }
    return false;
}

static_assert(sizeof(ReadScopeOpenHow) == 24, "openat2 how must match the kernel ABI");

// Call the kernel directly: older libc sysroots (e.g. conda) declare neither
// the openat2 wrapper nor struct open_how, and the syscall number is already
// resolved above (SYS_openat2 or the asm-generic 437).
[[nodiscard]] inline long read_scope_call_openat2(int dirfd, const char* rel,
                                                  const ReadScopeOpenHow* how) noexcept {
    // Typed alias of the libc syscall entry point: the libc declaration is a
    // C vararg function, which cppcoreguidelines-pro-type-vararg rejects, and
    // older libc sysroots (e.g. conda) have no openat2 wrapper to call instead.
    using ReadScopeSyscallFn =
        long (*)(long, long, const char*, const ReadScopeOpenHow*, unsigned long) noexcept;
    const auto raw_syscall = reinterpret_cast<ReadScopeSyscallFn>(&::syscall);
    return raw_syscall(kReadScopeSysOpenat2, dirfd, rel, how,
                       static_cast<unsigned long>(sizeof(ReadScopeOpenHow)));
}

[[nodiscard]] inline int read_scope_open_directory(const char* path) noexcept {
    ReadScopeOpenHow how{};
    how.flags = static_cast<std::uint64_t>(O_PATH | O_DIRECTORY | O_CLOEXEC);
    return static_cast<int>(read_scope_call_openat2(AT_FDCWD, path, &how));
}

[[nodiscard]] inline int read_scope_openat2(int dirfd, const char* rel, int flags) noexcept {
    ReadScopeOpenHow how{};
    how.flags = static_cast<std::uint64_t>(flags);
    how.resolve = kReadScopeResolveBeneath | kReadScopeResolveNoMagiclinks;
    return static_cast<int>(read_scope_call_openat2(dirfd, rel, &how));
}

// true: proven inside a root. nullopt: undecided, use the realpath check.
[[nodiscard]] inline std::optional<bool> read_scope_fast_allow(std::string_view path) noexcept {
    std::array<char, PATH_MAX> cpath{};
    ReadScopeLookup look;
    if (!read_scope_lookup_for(path, cpath, look))
        return std::nullopt;
    const int opened = read_scope_openat2(look.dirfd, look.rel, O_PATH | O_CLOEXEC);
    if (opened < 0)
        return std::nullopt;
    ::close(opened);
    return true;
}

// Open a scoped read through openat2 when the lookup is proven beneath a root.
// Returns -1 when the caller must use the previous check-then-open path.
[[nodiscard]] inline int read_scope_try_open_checked(std::string_view path, int flags) noexcept {
    std::array<char, PATH_MAX> cpath{};
    ReadScopeLookup look;
    if (!read_scope_lookup_for(path, cpath, look))
        return -1;
    return read_scope_openat2(look.dirfd, look.rel, flags);
}

// True when a single relative component is a present non-symlink in a cwd
// beneath a root. One component cannot be redirected by an intermediate symlink.
[[nodiscard]] inline bool read_scope_single_component_present(std::string_view path) noexcept {
    if (path.empty() || path.find('/') != std::string_view::npos || read_scope_cwd_root_fd() < 0)
        return false;
    std::array<char, PATH_MAX> cpath{};
    if (!read_scope_copy_cstr(path, cpath))
        return false;
    struct stat info{};
    return ::lstat(cpath.data(), &info) == 0 && !S_ISLNK(info.st_mode);
}

[[nodiscard]] inline int read_scope_open_scoped(bool host_policy_active,
                                                std::string_view resolved) noexcept {
    if (host_policy_active || !read_scope_active())
        return -1;
    return read_scope_try_open_checked(resolved, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
}

[[nodiscard]] inline bool path_in_read_scope(std::string_view path) noexcept {
    const auto& scope = read_scope_storage();
    if (scope.root_strings.empty())
        return true;
    if (auto fast = read_scope_fast_allow(path))
        return *fast;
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
