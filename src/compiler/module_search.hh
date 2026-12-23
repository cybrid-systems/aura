#include "core/scale_constants.hh"
// Shared (require "…") search path — one rule for the runtime and the LSP.
//
// #5258: the language server resolved a required module only next to the
// requiring file and under the aura.toml root. A program that ran fine with
// AURA_PATH (the release launcher appends it) reported "unbound variable" in
// the editor, and nothing in std/ was reachable. Both callers use resolve()
// so the editor and `aura main.aura` agree. Shipped std/ wins over a package
// that contains the same path. A locked package is next, then the requiring
// file, the working directory, and AURA_PATH.
#ifndef AURA_COMPILER_MODULE_SEARCH_HH
#define AURA_COMPILER_MODULE_SEARCH_HH

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "compiler/package_roots.hh"
#include "compiler/std_retired.hh"
#include "core/ownership.hh"
#include "core/runtime_config.hh"

#include <iostream>
#include <print>

namespace aura::module_search {

// One candidate path, with or without the .aura extension. Issue #3266
// (moved here from evaluator_module_loader.cpp by #5258): realpath first (no
// stat-then-realpath TOCTOU), then lstat the canonical path — a symlink to a
// regular file is accepted, a directory or a vanished target is not.
inline std::optional<std::string> try_load(const std::string& full) {
    // Issue #3266: realpath first, then lstat the canonical path.
    for (const std::string& candidate : {full, full + ".aura"}) {
        const aura::core::unique_c_ptr<char> real{::realpath(candidate.c_str(), nullptr)};
        // #3266 coverage pin matches the text "if (!real)".
        if (!real)
            continue;
        std::string out(real.get());
        struct stat lst;
        if (::lstat(out.c_str(), &lst) != 0 || !S_ISREG(lst.st_mode))
            continue;
        return out;
    }
    return std::nullopt;
}

// "a:b::c" -> {a, b, c}; an empty entry (leading/trailing/double colon) is
// skipped, as the runtime does.
inline std::vector<std::string> split_path_list(const char* value) {
    std::vector<std::string> out;
    if (value == nullptr)
        return out;
    std::string_view rest(value);
    while (!rest.empty()) {
        const auto colon = rest.find(':');
        const auto dir = rest.substr(0, colon);
        if (!dir.empty())
            out.emplace_back(dir);
        if (colon == std::string_view::npos)
            break;
        rest.remove_prefix(colon + 1);
    }
    return out;
}

// Directory holding the running executable ("" when /proc is unavailable).
// A copied or installed bin/aura finds its own lib/ here; AURA_PATH stays
// first.
inline const std::string& executable_dir() {
    static const std::string dir = [] {
        std::array<char, ::aura::scale::kFourK> buffer{};
        const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
        if (length <= 0)
            return std::string{};
        const std::string executable(buffer.data(), static_cast<std::size_t>(length));
        const auto slash = executable.rfind('/');
        return slash == std::string::npos ? std::string{} : executable.substr(0, slash);
    }();
    return dir;
}

// One buffer. An operator+ chain allocates a temporary per piece.
inline std::string joined(std::string_view left, std::string_view middle, std::string_view right) {
    std::string full;
    full.reserve(left.size() + middle.size() + right.size());
    full.append(left);
    full.append(middle);
    full.append(right);
    return full;
}

// The library that ships with this binary. Packages and the project tree
// are not consulted: a dependency that contains std/list cannot shadow it.
inline std::optional<std::string> search_shipped_std(const std::string& path) {
    if (const char* runtime = ::aura::config::raw(::aura::config::Key::AURA_RUNTIME_DIR);
        runtime != nullptr && *runtime != '\0') {
        if (auto hit = try_load(std::string(runtime) + "/lib/" + path))
            return hit;
    }
    if (const auto& exe = executable_dir(); !exe.empty()) {
        for (const char* rel : {"/lib/", "/../lib/"}) {
            if (auto hit = try_load(joined(exe, rel, path)))
                return hit;
        }
    }
    if (auto hit = try_load("../lib/" + path))
        return hit;
    if (auto hit = try_load("./lib/" + path))
        return hit;
    return std::nullopt;
}

// Resolve `path` the way the runtime does. `base_dir` is the directory the
// requiring file lives in ("" when it has none). Returns a canonical path.
// Order: shipped std/, then a locked package, then the requiring file, the
// working directory, AURA_PATH, and the executable's lib/.
inline std::optional<std::string> resolve(const std::string& path, std::string_view base_dir) {
    if (!path.empty() && path.front() == '/')
        return try_load(path);

    const bool std_spec = path == "std" || path.starts_with("std/");
    if (std_spec) {
        // Issue #5710: a forwarded std name loads the module that holds it now.
        if (const auto forwarded = std_forward_spec(path))
            return search_shipped_std(*forwarded);
        if (auto hit = search_shipped_std(path))
            return hit;
    } else {
        // #5696: "name/mod" is the package named in aura.lock (vendor, then cache).
        const aura::pkg::LocateResult located =
            aura::pkg::locate_package_file(path, std::string(base_dir));
        if (located.kind == aura::pkg::LocateKind::Refuse) {
            std::println(std::cerr, "{}", located.error);
            return std::nullopt;
        }
        if (located.kind == aura::pkg::LocateKind::Found) {
            if (auto hit = try_load(located.path))
                return hit;
        }
    }

    // #4918: "./x" and "../x" are relative to the requiring file.
    if ((path.starts_with("./") || path.starts_with("../")) && !base_dir.empty()) {
        if (auto hit = try_load(std::string(base_dir) + "/" + path))
            return hit;
    }

    if (const aura::core::unique_c_ptr<char> cwd{::getcwd(nullptr, 0)}; cwd != nullptr) {
        const std::string dir(cwd.get());
        if (auto hit = try_load(dir + "/" + path))
            return hit;
    }

    for (const auto& dir : split_path_list(::aura::config::raw(::aura::config::Key::AURA_PATH))) {
        if (auto hit = try_load(joined(dir, "/", path)))
            return hit;
    }

    // #4824: executable-relative stdlib discovery, then the historical
    // cwd-relative build/ → lib/ probes.
    if (const auto& exe = executable_dir(); !exe.empty()) {
        for (const char* rel : {"/lib/", "/../lib/"}) {
            if (auto hit = try_load(joined(exe, rel, path)))
                return hit;
        }
    }
    if (auto hit = try_load("../lib/" + path))
        return hit;
    if (auto hit = try_load("./lib/" + path))
        return hit;
    return std::nullopt;
}

// #5261: the std/ module names a completion list offers. Both faces use this
// one scan -- the REPL's Tab completion and the language server's require
// completion -- so a module the editor suggests is a module the REPL knows.
// The rule is the REPL's: lib/std next to the cwd, then the runtime's lib/std;
// the first directory with any modules wins.
inline std::vector<std::pair<std::string, std::string>> std_module_files() {
    std::vector<std::pair<std::string, std::string>> out;
    std::vector<std::filesystem::path> dirs{std::filesystem::path("lib/std")};
    if (const char* runtime = ::aura::config::raw(::aura::config::Key::AURA_RUNTIME_DIR);
        runtime != nullptr && *runtime != '\0')
        dirs.emplace_back(std::filesystem::path(runtime) / "lib" / "std");
    for (const auto& dir : dirs) {
        std::error_code dir_error;
        if (!std::filesystem::is_directory(dir, dir_error))
            continue;
        for (const auto& entry : std::filesystem::directory_iterator(dir, dir_error)) {
            if (!entry.is_regular_file(dir_error))
                continue;
            const auto name = entry.path().filename().string();
            if (name.ends_with(".aura"))
                out.emplace_back("std/" + name.substr(0, name.size() - 5), entry.path().string());
        }
        if (!out.empty())
            break;
    }
    std::ranges::sort(out, {}, [](const auto& entry) { return entry.first; });
    const auto same_stem = [](const auto& left, const auto& right) {
        return left.first == right.first;
    };
    out.erase(std::unique(out.begin(), out.end(), same_stem), out.end());
    return out;
}

} // namespace aura::module_search

#endif // AURA_COMPILER_MODULE_SEARCH_HH
