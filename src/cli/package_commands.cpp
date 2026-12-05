// package_commands.cpp — aura add / remove / update / fetch / verify (#5703).
#include "cli/package_commands.hh"

#include "cli/package_index.hh"
#include "cli/package_lock.hh"
#include "cli/package_manifest.hh"
#include "compiler/package_roots.hh"

#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <print>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace aura::cli {
namespace {

    namespace fs = std::filesystem;

    constexpr std::string_view kAddUsage = "usage: aura add <name>[@<req>] [--git URL] [--path "
                                           "DIR] [--locked] [--frozen] [--offline] [--json]";
    constexpr std::string_view kRemoveUsage =
        "usage: aura remove <name> [--locked] [--frozen] [--offline] [--json]";
    constexpr std::string_view kUpdateUsage =
        "usage: aura update [<name>] [--locked] [--frozen] [--offline] [--json]";
    constexpr std::string_view kFetchUsage =
        "usage: aura fetch [--locked] [--frozen] [--offline] [--json]";
    constexpr std::string_view kVerifyUsage =
        "usage: aura verify [--locked] [--frozen] [--offline] [--json]";

    std::string json_str(std::string_view text) {
        std::string out = "\"";
        for (const char c : text) {
            switch (c) {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20)
                        out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                    else
                        out.push_back(c);
            }
        }
        out.push_back('"');
        return out;
    }

    std::string toml_str(std::string_view text) {
        std::string out = "\"";
        for (const char c : text) {
            if (c == '"' || c == '\\')
                out.push_back('\\');
            out.push_back(c);
        }
        out.push_back('"');
        return out;
    }

    bool read_file(const fs::path& path, std::optional<std::string>& out) {
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            out.reset();
            return true;
        }
        std::ifstream in(path, std::ios::binary);
        if (!in)
            return false;
        std::ostringstream buf;
        buf << in.rdbuf();
        out = buf.str();
        return static_cast<bool>(in) || in.eof();
    }

    bool write_file(const fs::path& path, std::string_view text) {
        const fs::path tmp = path.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out << text;
            if (!out)
                return false;
        }
        std::error_code ec;
        fs::rename(tmp, path, ec);
        return !ec;
    }

    void restore(const fs::path& path, const std::optional<std::string>& bytes) {
        std::error_code ec;
        if (bytes)
            (void)write_file(path, *bytes);
        else
            fs::remove(path, ec);
    }

    std::vector<std::string> split_lines(std::string_view text) {
        std::vector<std::string> lines;
        std::size_t start = 0;
        while (start < text.size()) {
            const std::size_t end = text.find('\n', start);
            if (end == std::string_view::npos) {
                lines.emplace_back(text.substr(start));
                break;
            }
            lines.emplace_back(text.substr(start, end - start));
            start = end + 1;
        }
        return lines;
    }

    std::string join_lines(const std::vector<std::string>& lines) {
        std::string out;
        for (const auto& line : lines) {
            out += line;
            out.push_back('\n');
        }
        return out;
    }

    std::string_view trim(std::string_view s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
            s.remove_prefix(1);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
            s.remove_suffix(1);
        return s;
    }

    // Insert (or replace at existing_line, 1-based) one dependency line.
    std::string put_dependency(std::string_view text, const std::string& line, int existing_line) {
        std::vector<std::string> lines = split_lines(text);
        if (existing_line > 0 && static_cast<std::size_t>(existing_line) <= lines.size()) {
            lines[static_cast<std::size_t>(existing_line) - 1] = line;
            return join_lines(lines);
        }
        std::size_t header = lines.size();
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (trim(lines[i]) == "[dependencies]") {
                header = i;
                break;
            }
        }
        if (header == lines.size()) {
            while (!lines.empty() && trim(lines.back()).empty())
                lines.pop_back();
            if (!lines.empty())
                lines.emplace_back();
            lines.emplace_back("[dependencies]");
            lines.push_back(line);
            return join_lines(lines);
        }
        std::size_t after = header;
        for (std::size_t i = header + 1; i < lines.size(); ++i) {
            const std::string_view t = trim(lines[i]);
            if (t.starts_with("["))
                break;
            if (!t.empty() && !t.starts_with("#"))
                after = i;
        }
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(after) + 1, line);
        return join_lines(lines);
    }

    std::string drop_line(std::string_view text, int line_no) {
        std::vector<std::string> lines = split_lines(text);
        if (line_no > 0 && static_cast<std::size_t>(line_no) <= lines.size())
            lines.erase(lines.begin() + line_no - 1);
        return join_lines(lines);
    }

    const Dependency* find_dep(const Manifest& manifest, std::string_view name) {
        for (const Dependency& dep : manifest.deps)
            if (dep.name == name)
                return &dep;
        return nullptr;
    }

    struct Flags {
        bool json = false;
        bool locked = false; // --locked, or --frozen
        bool frozen = false; // --frozen: --locked plus --offline
        std::string git;
        std::string path;
        std::vector<std::string> positional;
    };

    // Every package command takes --locked, --frozen, --offline, and --json
    // (#5703). --offline and --frozen set AURA_PKG_OFFLINE for the process.
    bool parse_flags(int argc, char** argv, bool allow_source, Flags& flags) {
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--json") {
                flags.json = true;
            } else if (arg == "--offline" || arg == "--frozen") {
                ::setenv("AURA_PKG_OFFLINE", "1", 1);
                flags.locked = flags.locked || arg == "--frozen";
                flags.frozen = flags.frozen || arg == "--frozen";
            } else if (arg == "--locked") {
                flags.locked = true;
            } else if ((arg == "--git" || arg == "--path") && allow_source && i + 1 < argc) {
                (arg == "--git" ? flags.git : flags.path) = argv[++i];
            } else if (arg.starts_with("-")) {
                return false;
            } else {
                flags.positional.emplace_back(arg);
            }
        }
        return flags.git.empty() || flags.path.empty();
    }

    // add, remove, and update exist to rewrite aura.lock; --locked and
    // --frozen forbid that, so the command stops before touching a file.
    int refuse_lock_write(std::string_view sub, const Flags& flags) {
        std::println(std::cerr, "error: aura {} rewrites aura.lock, which {} forbids", sub,
                     flags.frozen ? "--frozen" : "--locked");
        std::println(std::cerr,
                     "hint: drop {} to change dependencies; 'aura fetch {}' checks "
                     "the existing lock",
                     flags.frozen ? "--frozen" : "--locked",
                     flags.frozen ? "--frozen" : "--locked");
        return 1;
    }

    bool load_manifest(const fs::path& project, std::string& text, Manifest& manifest,
                       std::string& error) {
        std::optional<std::string> bytes;
        if (!read_file(project / "aura.toml", bytes) || !bytes) {
            error = "error: cannot read aura.toml";
            return false;
        }
        text = *bytes;
        const ManifestResult parsed = parse_manifest(text);
        if (!parsed.ok()) {
            error = std::format("{}:{}: {}", (project / "aura.toml").string(),
                                parsed.errors.front().line, parsed.errors.front().message);
            return false;
        }
        manifest = parsed.manifest;
        return true;
    }

    // Write the edited manifest, re-resolve the lock, and optionally fetch.
    // On any failure both files go back to their previous bytes.
    bool commit_edit(const fs::path& project, const std::string& edited, bool fetch,
                     std::string& error) {
        const ManifestResult parsed = parse_manifest(edited);
        if (!parsed.ok()) {
            error = std::format("error: the edited aura.toml is invalid at line {}: {}",
                                parsed.errors.front().line, parsed.errors.front().message);
            return false;
        }
        const fs::path manifest_path = project / "aura.toml";
        const fs::path lock_path = project / "aura.lock";
        std::optional<std::string> old_manifest;
        std::optional<std::string> old_lock;
        if (!read_file(manifest_path, old_manifest) || !read_file(lock_path, old_lock)) {
            error = "error: cannot read aura.toml or aura.lock";
            return false;
        }
        if (!write_file(manifest_path, edited)) {
            error = "error: cannot write aura.toml";
            return false;
        }
        bool ok = run_project_lock(project, LockMode::Update, error);
        if (ok && fetch) {
            std::vector<aura::pkg::PinReport> rows;
            ok = aura::pkg::fetch_project(project, rows, error) || !fs::exists(lock_path);
        }
        if (!ok) {
            restore(manifest_path, old_manifest);
            restore(lock_path, old_lock);
            error += "\nhint: aura.toml and aura.lock were left unchanged";
        }
        return ok;
    }

    std::string version_of(const std::vector<LockedVersion>& rows, std::string_view name) {
        for (const auto& row : rows)
            if (row.name == name)
                return row.version;
        return {};
    }

    // Lock rows that appeared, moved, or disappeared between before and after.
    struct Change {
        std::string name;
        std::string from;
        std::string to;
    };

    std::vector<Change> diff_locks(const std::vector<LockedVersion>& before,
                                   const std::vector<LockedVersion>& after) {
        std::vector<Change> out;
        for (const auto& row : after) {
            const std::string old = version_of(before, row.name);
            if (old != row.version)
                out.push_back({row.name, old, row.version});
        }
        for (const auto& row : before)
            if (version_of(after, row.name).empty())
                out.push_back({row.name, row.version, {}});
        return out;
    }

    void print_changes(std::string_view command, const std::vector<Change>& changes, bool json) {
        if (json) {
            std::string out = std::format("{{\"command\":{},\"changes\":[", json_str(command));
            for (std::size_t i = 0; i < changes.size(); ++i) {
                const Change& c = changes[i];
                if (i != 0)
                    out.push_back(',');
                out += std::format("{{\"name\":{},\"from\":{},\"to\":{}}}", json_str(c.name),
                                   c.from.empty() ? "null" : json_str(c.from),
                                   c.to.empty() ? "null" : json_str(c.to));
            }
            out += "]}";
            std::println("{}", out);
            return;
        }
        if (changes.empty()) {
            std::println("aura.lock unchanged");
            return;
        }
        for (const Change& c : changes) {
            if (c.from.empty())
                std::println("+ {} {}", c.name, c.to);
            else if (c.to.empty())
                std::println("- {} {}", c.name, c.from);
            else
                std::println("~ {} {} -> {}", c.name, c.from, c.to);
        }
    }

    int fail(std::string_view error) {
        std::println(std::cerr, "{}", error);
        return 1;
    }

    // Install official names from a local directory or an already-cached
    // config.json. Does not fetch. The following sync downloads what add,
    // update, and fetch are about to resolve.
    bool prime_index(std::string& error) {
        fs::path root;
        bool present = false;
        if (!package_index_root(root, present, error))
            return false;
        if (!present)
            return true;
        return apply_index_official_names(root, error);
    }

    bool sync_index_names(const std::vector<std::string>& names, bool fetch_config,
                          std::string& error) {
        IndexUpdate report;
        return sync_package_index(names, false, fetch_config, report, error);
    }

    int usage(std::string_view text) {
        std::println(std::cerr, "{}", text);
        return 2;
    }

    int cmd_add(const fs::path& project, int argc, char** argv) {
        Flags flags;
        if (!parse_flags(argc, argv, true, flags) || flags.positional.size() != 1)
            return usage(kAddUsage);
        if (flags.locked)
            return refuse_lock_write("add", flags);
        std::string name = flags.positional.front();
        std::string req;
        if (const auto at = name.find('@'); at != std::string::npos) {
            req = name.substr(at + 1);
            name.resize(at);
        }
        if (name.empty() || (req.empty() && name.size() != flags.positional.front().size()))
            return usage(kAddUsage);
        if (!flags.path.empty() && !req.empty())
            return fail("error: a path dependency has no version; drop @" + req);
        std::string text;
        Manifest manifest;
        std::string error;
        if (!prime_index(error))
            return fail(error);
        if (!load_manifest(project, text, manifest, error))
            return fail(error);
        if (flags.path.empty() && flags.git.empty() &&
            !sync_index_names(std::vector<std::string>{name}, true, error))
            return fail(error);
        if (req.empty() && flags.path.empty()) {
            Dependency probe;
            probe.name = name;
            probe.kind = flags.git.empty() ? DepKind::Index : DepKind::Git;
            probe.git = flags.git;
            probe.has_version = true;
            probe.version.op = VersionOp::AtLeast;
            probe.version.ver = SemVer{0, 0, 0, 3};
            std::string newest;
            if (!newest_published(probe, newest, error))
                return fail(error);
            if (newest.empty())
                return fail(std::format(
                    "error: no published version of \"{}\" in AURA_PKG_INDEX or "
                    "AURA_PKG_CATALOG\nhint: aura add {}@<req>, --git URL, or --path DIR",
                    name, name));
            req = "^" + newest;
        }
        std::string line = name + " = { ";
        if (!flags.path.empty())
            line += "path = " + toml_str(flags.path);
        else if (!flags.git.empty())
            line += "git = " + toml_str(flags.git) + ", version = " + toml_str(req);
        else
            line += "version = " + toml_str(req);
        line += " }";
        const Dependency* existing = find_dep(manifest, name);
        std::vector<LockedVersion> before;
        if (!read_locked_versions(project, before, error))
            return fail(error);
        const std::string edited = put_dependency(text, line, existing ? existing->line : 0);
        if (!commit_edit(project, edited, true, error))
            return fail(error);
        std::vector<LockedVersion> after;
        if (!read_locked_versions(project, after, error))
            return fail(error);
        if (!flags.json)
            std::println("{} {}", existing ? "updated" : "added", line);
        print_changes("add", diff_locks(before, after), flags.json);
        return 0;
    }

    int cmd_remove(const fs::path& project, int argc, char** argv) {
        Flags flags;
        if (!parse_flags(argc, argv, false, flags) || flags.positional.size() != 1)
            return usage(kRemoveUsage);
        if (flags.locked)
            return refuse_lock_write("remove", flags);
        const std::string& name = flags.positional.front();
        std::string text;
        Manifest manifest;
        std::string error;
        if (!load_manifest(project, text, manifest, error))
            return fail(error);
        const Dependency* dep = find_dep(manifest, name);
        if (dep == nullptr || name == "aura")
            return fail(std::format("error: \"{}\" is not a dependency in aura.toml", name));
        std::vector<LockedVersion> before;
        if (!read_locked_versions(project, before, error))
            return fail(error);
        if (!commit_edit(project, drop_line(text, dep->line), false, error))
            return fail(error);
        std::vector<LockedVersion> after;
        if (!read_locked_versions(project, after, error))
            return fail(error);
        if (!flags.json)
            std::println("removed {}", name);
        print_changes("remove", diff_locks(before, after), flags.json);
        return 0;
    }

    // `^0.1` -> `^0.1.4`: keep the operator, raise the floor to the newest
    // published version the constraint allows. `=X.Y.Z` is a pin and stays.
    std::string raised(const Dependency& dep, const std::string& newest) {
        const std::string& old = dep.version_text;
        std::size_t op_len = 0;
        while (op_len < old.size() &&
               (old[op_len] == '^' || old[op_len] == '~' || old[op_len] == '>' ||
                old[op_len] == '=' || old[op_len] == ' '))
            ++op_len;
        return old.substr(0, op_len) + newest;
    }

    int cmd_update(const fs::path& project, int argc, char** argv) {
        Flags flags;
        if (!parse_flags(argc, argv, false, flags) || flags.positional.size() > 1)
            return usage(kUpdateUsage);
        if (flags.locked)
            return refuse_lock_write("update", flags);
        std::string text;
        Manifest manifest;
        std::string error;
        if (!prime_index(error))
            return fail(error);
        if (!load_manifest(project, text, manifest, error))
            return fail(error);
        const std::string only = flags.positional.empty() ? std::string{} : flags.positional[0];
        if (!only.empty() && find_dep(manifest, only) == nullptr)
            return fail(std::format("error: \"{}\" is not a dependency in aura.toml", only));
        std::vector<std::string> index_names;
        for (const Dependency& dep : manifest.deps) {
            if ((!only.empty() && dep.name != only) || dep.kind != DepKind::Index ||
                !dep.has_version || dep.version.op == VersionOp::Exact)
                continue;
            index_names.push_back(dep.name);
        }
        if (!index_names.empty() && !sync_index_names(index_names, true, error))
            return fail(error);
        std::vector<std::string> lines = split_lines(text);
        for (const Dependency& dep : manifest.deps) {
            if ((!only.empty() && dep.name != only) || dep.kind == DepKind::Path ||
                !dep.has_version || dep.version.op == VersionOp::Exact)
                continue;
            std::string newest;
            if (!newest_published(dep, newest, error))
                return fail(error);
            if (newest.empty())
                continue;
            const std::string next = raised(dep, newest);
            if (next == dep.version_text || dep.line <= 0 ||
                static_cast<std::size_t>(dep.line) > lines.size())
                continue;
            std::string& line = lines[static_cast<std::size_t>(dep.line) - 1];
            const std::string needle = toml_str(dep.version_text);
            if (const auto at = line.find(needle); at != std::string::npos)
                line.replace(at, needle.size(), toml_str(next));
        }
        std::vector<LockedVersion> before;
        if (!read_locked_versions(project, before, error))
            return fail(error);
        if (!commit_edit(project, join_lines(lines), true, error))
            return fail(error);
        std::vector<LockedVersion> after;
        if (!read_locked_versions(project, after, error))
            return fail(error);
        print_changes("update", diff_locks(before, after), flags.json);
        return 0;
    }

    void print_rows(std::string_view command, const std::vector<aura::pkg::PinReport>& rows,
                    bool json, bool ok) {
        if (json) {
            std::string out = std::format("{{\"command\":{},\"ok\":{},\"packages\":[",
                                          json_str(command), ok ? "true" : "false");
            for (std::size_t i = 0; i < rows.size(); ++i) {
                const auto& r = rows[i];
                if (i != 0)
                    out.push_back(',');
                out +=
                    std::format("{{\"name\":{},\"version\":{},\"source\":{},\"where\":{},\"ok\":{}",
                                json_str(r.name), json_str(r.version), json_str(r.source),
                                json_str(r.where), r.ok ? "true" : "false");
                if (!r.ok)
                    out += ",\"error\":" + json_str(r.error);
                out.push_back('}');
            }
            out += "]}";
            std::println("{}", out);
            return;
        }
        for (const auto& r : rows) {
            if (r.ok)
                std::println("ok   {} {} {}", r.name, r.version, r.where);
            else
                std::println("FAIL {} {}\n    {}", r.name, r.version, r.error);
        }
    }

    int cmd_fetch(const fs::path& project, int argc, char** argv) {
        Flags flags;
        if (!parse_flags(argc, argv, false, flags) || !flags.positional.empty())
            return usage(kFetchUsage);
        std::string error;
        if (!prime_index(error))
            return fail(error);
        std::string text;
        Manifest manifest;
        if (!load_manifest(project, text, manifest, error))
            return fail(error);
        std::vector<std::string> index_names;
        for (const Dependency& dep : manifest.deps) {
            if (dep.kind == DepKind::Index)
                index_names.push_back(dep.name);
        }
        if (!index_names.empty() && !sync_index_names(index_names, true, error))
            return fail(error);
        if (flags.locked && !run_project_lock(project, LockMode::Locked, error))
            return fail(error);
        std::vector<aura::pkg::PinReport> rows;
        const bool ok = aura::pkg::fetch_project(project, rows, error);
        print_rows("fetch", rows, flags.json, ok);
        if (!ok)
            return fail(error);
        return 0;
    }

    int cmd_verify(const fs::path& project, int argc, char** argv) {
        Flags flags;
        if (!parse_flags(argc, argv, false, flags) || !flags.positional.empty())
            return usage(kVerifyUsage);
        std::vector<aura::pkg::PinReport> rows;
        std::string error;
        // verify never fetches; --locked/--frozen add the manifest check.
        if (flags.locked && !run_project_lock(project, LockMode::Locked, error))
            return fail(error);
        const bool ok = aura::pkg::verify_project(project, rows, error);
        print_rows("verify", rows, flags.json, ok);
        if (!ok)
            return fail(error);
        return 0;
    }

} // namespace

bool is_package_command(std::string_view sub) {
    return sub == "add" || sub == "remove" || sub == "update" || sub == "fetch" || sub == "verify";
}

int run_package_command(const fs::path& project, int argc, char** argv) {
    const std::string_view sub(argv[1]);
    if (sub == "add")
        return cmd_add(project, argc, argv);
    if (sub == "remove")
        return cmd_remove(project, argc, argv);
    if (sub == "update")
        return cmd_update(project, argc, argv);
    if (sub == "fetch")
        return cmd_fetch(project, argc, argv);
    return cmd_verify(project, argc, argv);
}

} // namespace aura::cli
