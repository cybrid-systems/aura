#include "core/scale_constants.hh"
// runtime_paths.h — Issue #906: resolve runtime.c / stdlib with AURA_* env.
#ifndef AURA_COMPILER_RUNTIME_PATHS_H
#define AURA_COMPILER_RUNTIME_PATHS_H

#include "core/runtime_config.hh"
#include <array>
#include <cstdlib>
#include <cstddef>
#include <filesystem>
#include <system_error>
#include <string>
#include <string_view>
#include <unistd.h>

namespace aura::compiler::paths {

inline constexpr const char* kRuntimeRel = "lib/runtime.c";
inline constexpr const char* kStdlibRel = "lib/std/";
inline constexpr const char* kInstallRuntime = "/usr/local/share/aura/runtime.c";

[[nodiscard]] inline bool readable(const std::string& path) noexcept {
    return ::access(path.c_str(), R_OK) == 0;
}

// Resolve path to runtime.c: AURA_RUNTIME_DIR, CWD relatives, install path.
[[nodiscard]] inline std::string resolve_runtime_c() {
    if (const char* dir = ::aura::config::raw(::aura::config::Key::AURA_RUNTIME_DIR)) {
        std::string base = dir;
        while (!base.empty() && (base.back() == '/' || base.back() == '\\'))
            base.pop_back();
        if (readable(base + "/runtime.c"))
            return base + "/runtime.c";
        if (readable(base + "/lib/runtime.c"))
            return base + "/lib/runtime.c";
        if (readable(base))
            return base; // may already be a file path
    }
    for (const char* rel : {kRuntimeRel, "../lib/runtime.c", kInstallRuntime}) {
        if (readable(rel))
            return rel;
    }
    return kRuntimeRel; // default for error messages
}

[[nodiscard]] inline std::string resolve_self_executable(const char* argv0);

// Resolve stdlib root directory (trailing slash).
//
// Issue #5670: the release launcher exports AURA_PATH=<prefix>/lib, the
// same module search root the interpreter uses. An installed nightly has
// no ./lib/std relative to cwd, so ignoring AURA_PATH made the AOT
// prelude drop every std module. Each path entry is a module root; use
// the first one whose std/ directory exists.
[[nodiscard]] inline std::string resolve_stdlib_root() {
    if (const char* dir = ::aura::config::raw(::aura::config::Key::AURA_STDLIB_DIR)) {
        std::string base = dir;
        if (!base.empty() && base.back() != '/')
            base.push_back('/');
        return base;
    }
    if (const char* path = ::aura::config::raw(::aura::config::Key::AURA_PATH)) {
        std::string_view rest(path);
        while (!rest.empty()) {
            const auto sep = rest.find(':');
            std::string_view entry = rest.substr(0, sep);
            rest = sep == std::string_view::npos ? std::string_view{} : rest.substr(sep + 1);
            std::string base(entry);
            while (!base.empty() && base.back() == '/')
                base.pop_back();
            if (base.empty())
                continue;
            if (readable(base + "/std/INDEX.aura") || readable(base + "/std"))
                return base + "/std/";
            // An entry that already points at the std directory.
            if (base.size() >= 4 && base.compare(base.size() - 4, 4, "/std") == 0 &&
                (readable(base) || readable(base + "/INDEX.aura")))
                return base + "/";
        }
    }
    // Issue #5678 follow-up: a source checkout runs aura from build/ and
    // tests from tests/cross_mode; neither sees ./lib/std. Use the runtime
    // root when the test/launcher environment names it, then the binary's
    // own tree.
    if (const char* dir = ::aura::config::raw(::aura::config::Key::AURA_RUNTIME_DIR)) {
        std::string base = dir;
        while (!base.empty() && base.back() == '/')
            base.pop_back();
        if (!base.empty() &&
            (readable(base + "/lib/std/INDEX.aura") || readable(base + "/lib/std")))
            return base + "/lib/std/";
    }
    if (const std::string self = resolve_self_executable(nullptr); !self.empty()) {
        std::error_code error;
        const auto exe_dir = std::filesystem::path(self).parent_path();
        for (const auto& candidate : {exe_dir / ".." / "lib" / "std", exe_dir / "lib" / "std",
                                      exe_dir / ".." / ".." / "lib" / "std"}) {
            if (std::filesystem::is_directory(candidate, error) && !error)
                return candidate.string() + "/";
        }
    }
    if (readable("lib/std") || readable("lib/std/INDEX.aura"))
        return kStdlibRel;
    if (readable("../lib/std") || readable("../lib/std/INDEX.aura"))
        return "../lib/std/";
    return kStdlibRel;
}

// Issue #2772: absolute path of the running aura (or host) binary for
// denseness multi-process re-exec. Prefer /proc/self/exe (Linux), then
// realpath(argv0), then argv0 / AURA_BIN as last resorts.
// Issue #5087: the release launcher execs rt/ld.so, so /proc/self/exe is
// the bundled loader and re-execing it does not run an Aura program. The
// launcher exports itself as AURA_SELF (and AURA_BIN). Prefer that
// executable. A direct exec of libexec/aura, or a dev build, still
// returns /proc/self/exe.
[[nodiscard]] inline bool executable_file(const char* path) noexcept {
    return path != nullptr && path[0] != '\0' && ::access(path, X_OK) == 0;
}

[[nodiscard]] inline std::string resolve_self_executable(const char* argv0 = nullptr) {
    if (const char* self = ::aura::config::raw(::aura::config::Key::AURA_SELF);
        executable_file(self))
        return std::string(self);
#if defined(__linux__)
    {
        std::array<char, ::aura::scale::kFourK> buf{};
        const ssize_t length = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
        if (length > 0) {
            buf[static_cast<std::size_t>(length)] = '\0';
            std::string path(buf.data());
            const auto slash = path.find_last_of('/');
            const std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
            if (base != "ld.so")
                return path;
            if (const char* bin = ::aura::config::raw(::aura::config::Key::AURA_BIN);
                executable_file(bin))
                return std::string(bin);
            if (argv0 && argv0[0] != '\0') {
                std::error_code error_code;
                if (const auto resolved_path = std::filesystem::canonical(argv0, error_code);
                    !error_code)
                    return resolved_path.string();
                return std::string(argv0);
            }
            return path;
        }
    }
#endif
    if (argv0 && argv0[0] != '\0') {
        // #4936: std::filesystem::canonical is realpath(3) without the
        // malloc'd result buffer.
        std::error_code ec;
        if (const auto rp = std::filesystem::canonical(argv0, ec); !ec)
            return rp.string();
        return std::string(argv0);
    }
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_BIN); e && e[0] != '\0')
        return std::string(e);
    return {};
}

// Issue #2772: seed process environ AURA_BIN when unset so (getenv
// "AURA_BIN") and child (shell …) inherit the absolute binary path.
// Non-exported shell vars never reach getenv; runners that only assign
// AURA_BIN=… without export hit exit 127 on multi-process denseness.
// Returns the value now in the environment (empty if unresolved).
inline std::string ensure_aura_bin_environ(const char* argv0 = nullptr) {
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_BIN); e && e[0] != '\0')
        return std::string(e);
    const std::string self = resolve_self_executable(argv0);
    if (!self.empty()) {
        ::setenv("AURA_BIN", self.c_str(), /*overwrite=*/0);
        // Issue #5245: refresh the shared snapshot so in-process readers see
        // the seeded path as they did when they called getenv themselves.
        ::aura::config::reload();
    }
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_BIN); e && e[0] != '\0')
        return std::string(e);
    return self;
}

} // namespace aura::compiler::paths

#endif
