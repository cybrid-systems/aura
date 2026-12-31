// package_caps.cpp — line scan of package capability declarations (#5700).
//
// Deliberately not the manifest parser. Unknown names such as "fs" stay
// schema-valid and grant no bit here.

#include "compiler/package_caps.hh"

#include "security_capabilities.h"
#include "scope_policy.hh"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace aura::compiler::pkgcap {
namespace {

    namespace fs = std::filesystem;

    struct TomlCaps {
        bool has_package = false;
        std::string name;
        std::uint16_t declared = 0;
        bool needs_allow_native = false;
    };

    [[nodiscard]] std::string_view trim(std::string_view text) noexcept {
        while (!text.empty() &&
               (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
            text.remove_prefix(1);
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
            text.remove_suffix(1);
        return text;
    }

    [[nodiscard]] bool read_text(const fs::path& path, std::string& out) {
        std::ifstream input(path);
        if (!input)
            return false;
        out.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        return static_cast<bool>(input) || input.eof();
    }

    [[nodiscard]] std::string canonical_dir(const fs::path& path) {
        std::error_code error;
        const fs::path canonical = fs::weakly_canonical(path, error);
        if (error)
            return path.lexically_normal().string();
        return canonical.string();
    }

    void note_capability(TomlCaps& caps, std::string_view token) {
        caps.declared = static_cast<std::uint16_t>(caps.declared | capability_bit(token));
        if (token == "ffi")
            caps.needs_allow_native = true;
    }

    void collect_quotes(std::string_view line, TomlCaps& caps) {
        std::size_t cursor = 0;
        while (cursor < line.size()) {
            const auto open = line.find('"', cursor);
            if (open == std::string_view::npos)
                return;
            const auto close = line.find('"', open + 1);
            if (close == std::string_view::npos)
                return;
            note_capability(caps, line.substr(open + 1, close - open - 1));
            cursor = close + 1;
        }
    }

    [[nodiscard]] bool header_is(std::string_view line, std::string_view name) noexcept {
        return line == name;
    }

    [[nodiscard]] TomlCaps scan_caps(const std::string& text) {
        TomlCaps caps;
        bool in_package = false;
        bool in_capabilities = false;
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            const auto eol = text.find('\n', cursor);
            const auto end = eol == std::string::npos ? text.size() : eol;
            const std::string_view line = trim(std::string_view(text).substr(cursor, end - cursor));
            cursor = eol == std::string::npos ? text.size() : eol + 1;
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() == '[') {
                in_capabilities = false;
                in_package = header_is(line, "[package]");
                if (in_package)
                    caps.has_package = true;
                if (header_is(line, "[native]") || line.starts_with("[native."))
                    caps.needs_allow_native = true;
                continue;
            }
            if (!in_package && !in_capabilities)
                continue;
            if (in_capabilities) {
                collect_quotes(line, caps);
                if (line.find(']') != std::string_view::npos)
                    in_capabilities = false;
                continue;
            }
            const auto equals = line.find('=');
            if (equals == std::string_view::npos)
                continue;
            const std::string_view key = trim(line.substr(0, equals));
            const std::string_view value = trim(line.substr(equals + 1));
            if (key == "name") {
                const auto open = value.find('"');
                const auto close =
                    open == std::string_view::npos ? open : value.find('"', open + 1);
                if (close != std::string_view::npos)
                    caps.name.assign(value.substr(open + 1, close - open - 1));
                continue;
            }
            if (key == "capabilities") {
                collect_quotes(value, caps);
                if (value.find('[') != std::string_view::npos &&
                    value.find(']') == std::string_view::npos)
                    in_capabilities = true;
            }
        }
        return caps;
    }

    [[nodiscard]] bool allow_named(const std::string& text, std::string_view package) {
        bool in_table = false;
        bool granted = false;
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            const auto eol = text.find('\n', cursor);
            const auto end = eol == std::string::npos ? text.size() : eol;
            const std::string_view line = trim(std::string_view(text).substr(cursor, end - cursor));
            cursor = eol == std::string::npos ? text.size() : eol + 1;
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() == '[') {
                in_table = header_is(line, "[allow-native]");
                continue;
            }
            if (!in_table)
                continue;
            const auto equals = line.find('=');
            if (equals == std::string_view::npos)
                continue;
            const std::string_view key = trim(line.substr(0, equals));
            const std::string_view value = trim(line.substr(equals + 1));
            if (key == package && value == "true")
                granted = true;
            else if (key == package && value == "false")
                granted = false;
        }
        return granted;
    }

    [[nodiscard]] bool key_boundary(std::string_view text, std::size_t pos,
                                    std::size_t length) noexcept {
        const auto end = pos + length;
        const bool left = pos == 0 || !((text[pos - 1] >= 'a' && text[pos - 1] <= 'z') ||
                                        (text[pos - 1] >= 'A' && text[pos - 1] <= 'Z') ||
                                        (text[pos - 1] >= '0' && text[pos - 1] <= '9') ||
                                        text[pos - 1] == '_' || text[pos - 1] == '-');
        const bool right =
            end >= text.size() ||
            !((text[end] >= 'a' && text[end] <= 'z') || (text[end] >= 'A' && text[end] <= 'Z') ||
              (text[end] >= '0' && text[end] <= '9') || text[end] == '_' || text[end] == '-');
        return left && right;
    }

    struct QuotedPath {
        bool found = false;
        std::string path;
    };

    [[nodiscard]] QuotedPath path_dependency(std::string_view line) {
        QuotedPath out;
        const auto equals = line.find('=');
        if (equals == std::string_view::npos)
            return out;
        const auto path_at = line.find("path", equals + 1);
        if (path_at == std::string_view::npos || !key_boundary(line, path_at, 4))
            return out;
        const auto value_eq = line.find('=', path_at + 4);
        if (value_eq == std::string_view::npos)
            return out;
        const auto open = line.find('"', value_eq + 1);
        if (open == std::string_view::npos)
            return out;
        const auto close = line.find('"', open + 1);
        if (close == std::string_view::npos)
            return out;
        out.found = true;
        out.path.assign(line.substr(open + 1, close - open - 1));
        return out;
    }

    void add_directory(std::vector<fs::path>& dirs, const fs::path& dir) {
        std::error_code error;
        if (!fs::is_regular_file(dir / "aura.toml", error))
            return;
        const std::string canonical = canonical_dir(dir);
        for (const fs::path& have : dirs) {
            if (canonical_dir(have) == canonical)
                return;
        }
        dirs.push_back(dir);
    }

    void collect_dependency_dirs(const fs::path& project, const std::string& text,
                                 std::vector<fs::path>& dirs) {
        bool in_deps = false;
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            const auto eol = text.find('\n', cursor);
            const auto end = eol == std::string::npos ? text.size() : eol;
            const std::string_view line = trim(std::string_view(text).substr(cursor, end - cursor));
            cursor = eol == std::string::npos ? text.size() : eol + 1;
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() == '[') {
                in_deps = header_is(line, "[dependencies]");
                continue;
            }
            if (!in_deps)
                continue;
            const QuotedPath dep = path_dependency(line);
            if (!dep.found || dep.path.empty())
                continue;
            add_directory(dirs, project / dep.path);
        }
    }

    void collect_vendor_dirs(const fs::path& project, std::vector<fs::path>& dirs) {
        std::error_code error;
        const fs::path vendor = project / "vendor";
        if (!fs::is_directory(vendor, error))
            return;
        fs::directory_iterator entry(vendor, error);
        const fs::directory_iterator end;
        while (!error && entry != end) {
            if (entry->is_directory(error))
                add_directory(dirs, entry->path());
            entry.increment(error);
        }
    }

    void collect_lock_dirs(const fs::path& project, std::vector<fs::path>& dirs) {
        std::string text;
        if (!read_text(project / "aura.lock", text))
            return;
        std::string current_name;
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            const auto eol = text.find('\n', cursor);
            const auto end = eol == std::string::npos ? text.size() : eol;
            const std::string_view line = trim(std::string_view(text).substr(cursor, end - cursor));
            cursor = eol == std::string::npos ? text.size() : eol + 1;
            if (line.empty() || line.front() == '#')
                continue;
            const auto equals = line.find('=');
            if (equals == std::string_view::npos)
                continue;
            const std::string_view key = trim(line.substr(0, equals));
            const std::string_view value = trim(line.substr(equals + 1));
            if (key == "name") {
                const auto open = value.find('"');
                const auto close =
                    open == std::string_view::npos ? open : value.find('"', open + 1);
                if (close != std::string_view::npos)
                    current_name.assign(value.substr(open + 1, close - open - 1));
                continue;
            }
            if (key != "source")
                continue;
            constexpr std::string_view kPath = "\"path+";
            if (!value.starts_with(kPath) || value.back() != '"')
                continue;
            const std::string_view rel =
                value.substr(kPath.size(), value.size() - kPath.size() - 1);
            if (rel.empty() || current_name.empty())
                continue;
            add_directory(dirs, project / std::string(rel));
        }
    }

    [[nodiscard]] std::string join_caps(std::uint16_t bits) {
        return format_capability_bits(bits);
    }

    [[nodiscard]] std::uint16_t take_grant_token(std::string_view token, bool& bad) noexcept {
        using security::kEffectExec;
        using security::kEffectFfi;
        using security::kEffectNetwork;
        using security::kEffectRead;
        using security::kEffectWrite;
        if (token == "mutate" || token == "mutate:rebind")
            return 0;
        if (token == "ffi")
            return kEffectFfi;
        if (token.starts_with("ffi:") && token.size() > 4) {
            security::add_ffi_scope(token.substr(4));
            return kEffectFfi;
        }
        if (token == "write" || (token.starts_with("write:") && token.size() > 6))
            return kEffectWrite;
        if (token == "exec" || token == "shell") {
            security::add_exec_scope("*");
            return kEffectExec;
        }
        if (token.starts_with("exec:") && token.size() > 5) {
            security::add_exec_scope(token.substr(5));
            return kEffectExec;
        }
        if (token.starts_with("shell:") && token.size() > 6) {
            security::add_exec_scope(token.substr(6));
            return kEffectExec;
        }
        if (token == "network" || token == "net") {
            security::add_net_scope("*");
            return kEffectNetwork;
        }
        if (token.starts_with("network:") && token.size() > 8) {
            security::add_net_scope(token.substr(8));
            return kEffectNetwork;
        }
        if (token.starts_with("net:") && token.size() > 4) {
            security::add_net_scope(token.substr(4));
            return kEffectNetwork;
        }
        if (token == "read" || (token.starts_with("read:") && token.size() > 5))
            return kEffectRead;
        bad = true;
        return 0;
    }

} // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — path, then project root
ModulePackage classify_loaded_module(std::string_view resolved_path, std::string_view project_dir) {
    ModulePackage out;
    out.kind = kKindRoot;
    out.name = "root";
    if (resolved_path.find("/lib/std/") != std::string_view::npos) {
        out.kind = kKindStd;
        out.name = "std";
        return out;
    }
    const std::string project =
        project_dir.empty() ? std::string{} : canonical_dir(fs::path(std::string(project_dir)));
    fs::path dir = fs::path(std::string(resolved_path)).parent_path();
    while (!dir.empty()) {
        const std::string here = canonical_dir(dir);
        if (!project.empty() && here == project)
            return out;
        const fs::path toml = dir / "aura.toml";
        std::error_code error;
        if (fs::is_regular_file(toml, error)) {
            std::string text;
            if (!read_text(toml, text))
                return out;
            const TomlCaps caps = scan_caps(text);
            if (!caps.has_package)
                return out;
            out.kind = kKindNamed;
            out.name = caps.name.empty() ? std::string("package") : caps.name;
            out.declared = caps.declared;
            out.needs_allow_native = caps.needs_allow_native;
            out.directory = here;
            return out;
        }
        const fs::path parent = dir.parent_path();
        if (parent == dir)
            break;
        dir = parent;
    }
    return out;
}

std::string declared_package_name(std::string_view project_dir) {
    if (project_dir.empty())
        return {};
    std::string text;
    if (!read_text(fs::path(std::string(project_dir)) / "aura.toml", text))
        return {};
    const TomlCaps caps = scan_caps(text);
    return caps.has_package ? caps.name : std::string{};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — project, package dir, package name
bool application_allows_native(std::string_view project_dir, std::string_view package_dir,
                               std::string_view package_name) {
    fs::path app_toml;
    if (!project_dir.empty()) {
        app_toml = fs::path(std::string(project_dir)) / "aura.toml";
    } else if (!package_dir.empty()) {
        fs::path dir = fs::path(std::string(package_dir)).parent_path();
        while (!dir.empty()) {
            std::error_code error;
            if (fs::is_regular_file(dir / "aura.toml", error)) {
                app_toml = dir / "aura.toml";
                break;
            }
            const fs::path parent = dir.parent_path();
            if (parent == dir)
                break;
            dir = parent;
        }
    }
    std::error_code error;
    if (app_toml.empty() || !fs::is_regular_file(app_toml, error))
        return false;
    std::string text;
    if (!read_text(app_toml, text))
        return false;
    return allow_named(text, package_name);
}

std::vector<AuditRow> audit_packages(std::string_view project_dir) {
    std::vector<AuditRow> rows;
    if (project_dir.empty())
        return rows;
    const fs::path project{std::string(project_dir)};
    std::string project_text;
    if (!read_text(project / "aura.toml", project_text))
        return rows;
    std::vector<fs::path> dirs;
    collect_dependency_dirs(project, project_text, dirs);
    collect_vendor_dirs(project, dirs);
    collect_lock_dirs(project, dirs);
    for (const fs::path& dir : dirs) {
        std::string text;
        if (!read_text(dir / "aura.toml", text))
            continue;
        const TomlCaps caps = scan_caps(text);
        if (!caps.has_package || caps.name.empty())
            continue;
        bool seen = false;
        for (const AuditRow& row : rows) {
            if (row.name == caps.name) {
                seen = true;
                break;
            }
        }
        if (seen)
            continue;
        AuditRow row;
        row.name = caps.name;
        row.declared = caps.declared;
        row.needs_allow_native = caps.needs_allow_native;
        row.allow_native = allow_named(project_text, caps.name);
        rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(),
              [](const AuditRow& left, const AuditRow& right) { return left.name < right.name; });
    return rows;
}

std::string format_audit(const std::vector<AuditRow>& rows, std::uint16_t grant) {
    std::string out;
    const auto masked = static_cast<std::uint16_t>(grant & kPackageCapMask);
    for (const AuditRow& row : rows) {
        out += row.name;
        out += " declared: ";
        out += join_caps(row.declared);
        out += " allowed: ";
        out += join_caps(static_cast<std::uint16_t>(row.declared & masked));
        if (row.needs_allow_native) {
            out += " native: ";
            if (row.allow_native)
                out += "allowed";
            else {
                out += "set [allow-native] ";
                out += row.name;
                out += " = true in aura.toml";
            }
        }
        out += '\n';
    }
    return out;
}

PresetGrant grant_from_preset(std::string_view preset, std::string_view grants, bool sandbox_off) {
    PresetGrant out;
    if (!preset.empty() && preset != "dev" && preset != "ci" && preset != "prod") {
        out.ok = false;
        out.error = "error: unknown preset '";
        out.error.append(preset);
        out.error += "'\nhint: dev | ci | prod\n";
        return out;
    }
    const bool soft = preset == "dev" || preset == "ci";
    if (soft) {
        out.bits = static_cast<std::uint16_t>(static_cast<unsigned>(security::kEffectMutate) |
                                              static_cast<unsigned>(security::kEffectRead) |
                                              static_cast<unsigned>(security::kEffectWrite));
    } else {
        out.bits = security::kEffectRead;
    }
    if (!grants.empty()) {
        // Issue #5885 / #5904: prod stays Restricted. The grants it accepts
        // are mutate:rebind (a process grant, no package bit), network, and
        // ffi. write / mutate / exec stay rejected.
        if (preset == "prod") {
            bool broad = false;
            bool network = false;
            bool ffi = false;
            bool exec_allowed = false;
            std::size_t cursor = 0;
            while (cursor < grants.size()) {
                while (cursor < grants.size() && (grants[cursor] == ' ' || grants[cursor] == ','))
                    ++cursor;
                if (cursor >= grants.size())
                    break;
                auto end = cursor;
                while (end < grants.size() && grants[end] != ',')
                    ++end;
                std::string_view token = grants.substr(cursor, end - cursor);
                while (!token.empty() && (token.back() == ' ' || token.back() == '\t'))
                    token.remove_suffix(1);
                cursor = end < grants.size() ? end + 1 : end;
                if (token.empty())
                    continue;
                if (token == "mutate:rebind")
                    continue;
                if (token == "network" || token == "net") {
                    network = true;
                    security::add_net_scope("*");
                    continue;
                }
                if (token.starts_with("network:") && token.size() > 8) {
                    network = true;
                    security::add_net_scope(token.substr(8));
                    continue;
                }
                if (token.starts_with("net:") && token.size() > 4) {
                    network = true;
                    security::add_net_scope(token.substr(4));
                    continue;
                }
                if (token == "ffi") {
                    ffi = true;
                    security::add_ffi_scope("*");
                    continue;
                }
                if (token.starts_with("ffi:") && token.size() > 4) {
                    ffi = true;
                    security::add_ffi_scope(token.substr(4));
                    continue;
                }
                if (token.starts_with("exec:") && token.size() > 5) {
                    const auto pat = token.substr(5);
                    if (pat == "*" || pat.find('*') != std::string_view::npos) {
                        broad = true;
                        break;
                    }
                    security::add_exec_scope(pat);
                    exec_allowed = true;
                    continue;
                }
                if (token.starts_with("shell:") && token.size() > 6) {
                    const auto pat = token.substr(6);
                    if (pat == "*" || pat.find('*') != std::string_view::npos) {
                        broad = true;
                        break;
                    }
                    security::add_exec_scope(pat);
                    exec_allowed = true;
                    continue;
                }
                if (token.starts_with("read:") && token.size() > 5)
                    continue;
                broad = true;
                break;
            }
            if (broad) {
                out.ok = false;
                out.error =
                    "error: --preset prod takes no --grant (it is the Restricted default)\n";
                out.error += "hint: prod accepts only mutate:rebind, network|net, and ffi\n";
                return out;
            }
            std::uint16_t bits = security::kEffectRead;
            if (network)
                bits = static_cast<std::uint16_t>(bits | security::kEffectNetwork);
            if (ffi)
                bits = static_cast<std::uint16_t>(bits | security::kEffectFfi);
            if (exec_allowed)
                bits = static_cast<std::uint16_t>(bits | security::kEffectExec);
            out.bits = bits;
            return out;
        }
        // A grant list other than a lone mutate:rebind still implies
        // mutate|read on the restricted default. mutate:rebind itself
        // adds no package bit (#5885).
        bool implicit_mutate = !soft;
        std::size_t cursor = 0;
        while (cursor < grants.size()) {
            while (cursor < grants.size() && (grants[cursor] == ' ' || grants[cursor] == ','))
                ++cursor;
            if (cursor >= grants.size())
                break;
            auto end = cursor;
            while (end < grants.size() && grants[end] != ',')
                ++end;
            std::string_view token = grants.substr(cursor, end - cursor);
            while (!token.empty() && (token.back() == ' ' || token.back() == '\t'))
                token.remove_suffix(1);
            cursor = end < grants.size() ? end + 1 : end;
            if (token.empty() || token == "mutate:rebind")
                continue;
            bool bad = false;
            const std::uint16_t bit = take_grant_token(token, bad);
            if (bad) {
                out.ok = false;
                out.error = "error: unknown capability token '";
                out.error.append(token);
                out.error +=
                    "'\nhint: mutate, mutate:rebind, read, write, ffi, exec|shell, network|net\n";
                return out;
            }
            if (implicit_mutate) {
                out.bits =
                    static_cast<std::uint16_t>(security::kEffectMutate | security::kEffectRead);
                implicit_mutate = false;
            }
            out.bits = static_cast<std::uint16_t>(out.bits | bit);
        }
    }
    if (sandbox_off)
        out.bits = kPackageCapMask;
    return out;
}

std::string project_preset(std::string_view project_dir) {
    if (project_dir.empty())
        return {};
    std::string text;
    if (!read_text(fs::path(std::string(project_dir)) / "aura.toml", text))
        return {};
    std::size_t cursor = 0;
    while (cursor < text.size()) {
        const auto eol = text.find('\n', cursor);
        const auto end = eol == std::string::npos ? text.size() : eol;
        const std::string_view line = trim(std::string_view(text).substr(cursor, end - cursor));
        cursor = eol == std::string::npos ? text.size() : eol + 1;
        if (line.empty() || line.front() == '#')
            continue;
        if (line.front() == '[')
            break;
        if (!line.starts_with("preset"))
            continue;
        std::string_view rest = line.substr(6);
        rest = trim(rest);
        if (rest.empty() || rest.front() != '=')
            continue;
        rest.remove_prefix(1);
        const auto open = rest.find('"');
        const auto close = open == std::string_view::npos ? open : rest.find('"', open + 1);
        if (close == std::string_view::npos)
            return {};
        return std::string(rest.substr(open + 1, close - open - 1));
    }
    return {};
}

} // namespace aura::compiler::pkgcap
