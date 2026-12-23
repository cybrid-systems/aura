#include "core/scale_constants.hh"
// package_commands.cpp — aura add / remove / update / fetch / verify (#5703).
// tree, why, and outdated read the lock (#5813). They do not resolve or write.
#include "cli/package_commands.hh"

#include "cli/package_index.hh"
#include "cli/package_lock.hh"
#include "cli/package_manifest.hh"
#include "compiler/package_roots.hh"
#include "compiler/package_tree.hh"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <print>
#include <sstream>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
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
        "usage: aura verify [--locked] [--frozen] [--offline] [--json] [--deny-yanked]";
    constexpr std::string_view kTreeUsage = "usage: aura tree [--depth N] [--json]";
    constexpr std::string_view kWhyUsage = "usage: aura why <pkg> [--json]";
    constexpr std::string_view kOutdatedUsage = "usage: aura outdated [--json]";
    constexpr std::string_view kNoIndex = "无索引，无法判断";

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
                    if (static_cast<unsigned char>(c) < ::aura::scale::kMask20)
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

    // Unique name plus O_EXCL. aura.toml and the rollback copy never share a temp.
    bool write_file(const fs::path& path, std::string_view text) {
        std::error_code ec;
        for (int attempt = 0; attempt < 8; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            const fs::path tmp =
                path.string() + std::format(".tmp-{}-{}", static_cast<long long>(::getpid()),
                                            static_cast<long long>(stamp) + attempt);
            const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd < 0) {
                if (errno == EEXIST)
                    continue;
                return false;
            }
            std::string_view rest(text);
            bool wrote = true;
            while (!rest.empty()) {
                const ssize_t n = ::write(fd, rest.data(), rest.size());
                if (n < 0) {
                    if (errno == EINTR)
                        continue;
                    wrote = false;
                    break;
                }
                rest.remove_prefix(static_cast<std::size_t>(n));
            }
            if (wrote && ::close(fd) != 0)
                wrote = false;
            else if (!wrote)
                ::close(fd);
            if (!wrote) {
                fs::remove(tmp, ec);
                return false;
            }
            fs::rename(tmp, path, ec);
            if (ec) {
                fs::remove(tmp, ec);
                return false;
            }
            return true;
        }
        return false;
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
        bool deny_yanked = false;
        std::string git;
        std::string path;
        std::vector<std::string> positional;
    };

    // Every package command takes --locked, --frozen, --offline, and --json
    // (#5703). --offline and --frozen set AURA_PKG_OFFLINE for the process.
    // --deny-yanked is only meaningful for verify.
    bool parse_flags(int argc, char** argv, bool allow_source, Flags& flags,
                     bool allow_deny = false) {
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--json") {
                flags.json = true;
            } else if (arg == "--deny-yanked" && allow_deny) {
                flags.deny_yanked = true;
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
                                parsed.errors().front().line, parsed.errors().front().message);
            return false;
        }
        manifest = parsed.manifest();
        return true;
    }

    // Write the edited manifest, re-resolve the lock, and optionally fetch.
    // On any failure both files go back to their previous bytes.
    bool commit_edit(const fs::path& project, const std::string& edited, bool fetch,
                     std::string& error) {
        const ManifestResult parsed = parse_manifest(edited);
        if (!parsed.ok()) {
            error = std::format("error: the edited aura.toml is invalid at line {}: {}",
                                parsed.errors().front().line, parsed.errors().front().message);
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
        bool unresolved_remote = false;
        bool ok = run_project_lock(project, LockMode::Update, error, &unresolved_remote);
        // Issue #5843: add / update used to print "added" and exit 0 here
        // with no aura.lock written and nothing fetched (no package index to
        // resolve the remote dependency against), and require then failed.
        if (ok && fetch && unresolved_remote) {
            ok = false;
            error = "error: no package index, so the remote dependencies in aura.toml cannot "
                    "be resolved and aura.lock was not written\n"
                    "hint: aura index update, then run this command again";
        }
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
        ProjectEditLock held;
        if (!held.acquire(project, error))
            return fail(error);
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
        ProjectEditLock held;
        if (!held.acquire(project, error))
            return fail(error);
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
        ProjectEditLock held;
        if (!held.acquire(project, error))
            return fail(error);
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
        if (!parse_flags(argc, argv, false, flags, true) || !flags.positional.empty())
            return usage(kVerifyUsage);
        std::vector<aura::pkg::PinReport> rows;
        std::string error;
        // verify never fetches; --locked/--frozen add the manifest check.
        if (flags.locked && !run_project_lock(project, LockMode::Locked, error))
            return fail(error);
        const bool ok = aura::pkg::verify_project(project, rows, error);
        print_rows("verify", rows, flags.json, ok);
        std::vector<YankHit> hits;
        bool index_known = false;
        std::string yank_error;
        const bool yank_ok = yanked_locks(project, hits, index_known, yank_error);
        if (yank_ok && index_known)
            warn_yanked(hits);
        if (!ok)
            return fail(error);
        if (!yank_ok)
            return fail(yank_error);
        if (flags.deny_yanked && !hits.empty())
            return 1;
        return 0;
    }

    std::string yank_json(YankState state) {
        switch (state) {
            case YankState::Unknown:
                return "null";
            case YankState::No:
                return "false";
            case YankState::Yes:
                return "true";
        }
        return "null";
    }

    std::string yank_text(YankState state) {
        if (state == YankState::Yes)
            return "true";
        if (state == YankState::No)
            return "false";
        return std::string(kNoIndex);
    }

    std::string json_bool(bool value) {
        return value ? "true" : "false";
    }

    std::string json_caps(const std::vector<std::string>& caps) {
        std::string out = "[";
        for (std::size_t i = 0; i < caps.size(); ++i) {
            if (i != 0)
                out.push_back(',');
            out += json_str(caps[i]);
        }
        out.push_back(']');
        return out;
    }

    std::string json_opt(const std::string& text) {
        return text.empty() ? std::string("null") : json_str(text);
    }

    std::string caps_text(const std::vector<std::string>& caps) {
        if (caps.empty())
            return "-";
        std::string out;
        for (std::size_t i = 0; i < caps.size(); ++i) {
            if (i != 0)
                out.push_back(',');
            out += caps[i];
        }
        return out;
    }

    bool parse_depth(std::string_view text, int& out) {
        if (text.empty() || text.size() > 9)
            return false;
        int value = 0;
        for (const char c : text) {
            if (c < '0' || c > '9')
                return false;
            value = value * 10 + (c - '0');
        }
        out = value;
        return true;
    }

    std::string json_tree(const TreeReport& report, bool saw_depth, int depth) {
        std::string out = "{\"command\":\"tree\",\"ok\":true,\"index_known\":";
        out += json_bool(report.index_known);
        out += ",\"depth\":";
        out += saw_depth ? std::to_string(depth) : "null";
        out += ",\"root\":";
        out += json_str(report.root);
        out += ",\"nodes\":[";
        for (std::size_t i = 0; i < report.nodes.size(); ++i) {
            const TreeNode& node = report.nodes[i];
            if (i != 0)
                out.push_back(',');
            out += "{\"name\":";
            out += json_str(node.name);
            out += ",\"version\":";
            out += json_str(node.version);
            out += ",\"origin\":";
            out += json_str(node.origin);
            out += ",\"capabilities\":";
            out += json_caps(node.capabilities);
            out += ",\"native\":";
            out += json_bool(node.native);
            out += ",\"yanked\":";
            out += yank_json(node.yanked);
            out += ",\"duplicate\":";
            out += json_bool(node.duplicate);
            out += ",\"depth\":";
            out += std::to_string(node.depth);
            out += ",\"from\":";
            out += json_str(node.from);
            out += "}";
        }
        out += "]}";
        return out;
    }

    void print_tree_human(const TreeReport& report) {
        if (!report.index_known)
            std::println("{}", kNoIndex);
        for (const TreeNode& node : report.nodes) {
            const std::string indent(static_cast<std::size_t>(node.depth) * 2, ' ');
            std::print("{}{} {} {} caps={} native={} yanked={}", indent, node.name, node.version,
                       node.origin, caps_text(node.capabilities), node.native ? "true" : "false",
                       yank_text(node.yanked));
            if (node.duplicate)
                std::print(" duplicate");
            std::println("");
        }
    }

    int cmd_tree(const fs::path& project, int argc, char** argv) {
        bool json = false;
        bool saw_depth = false;
        int depth = -1;
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--json") {
                json = true;
            } else if (arg == "--depth") {
                if (saw_depth || i + 1 >= argc || !parse_depth(argv[i + 1], depth))
                    return usage(kTreeUsage);
                saw_depth = true;
                ++i;
            } else {
                return usage(kTreeUsage);
            }
        }
        TreeReport report;
        std::string error;
        if (!dependency_tree(project, saw_depth ? depth : -1, report, error))
            return fail(error);
        if (json)
            std::println("{}", json_tree(report, saw_depth, depth));
        else
            print_tree_human(report);
        return 0;
    }

    std::string json_why(const WhyReport& report) {
        std::string out = "{\"command\":\"why\",\"ok\":true,\"package\":";
        out += json_str(report.name);
        out += ",\"version\":";
        out += json_str(report.version);
        out += ",\"origin\":";
        out += json_str(report.origin);
        out += ",\"yanked\":";
        out += yank_json(report.yanked);
        out += ",\"index_known\":";
        out += json_bool(report.index_known);
        out += ",\"paths\":[";
        for (std::size_t i = 0; i < report.paths.size(); ++i) {
            if (i != 0)
                out.push_back(',');
            out.push_back('[');
            const std::vector<std::string>& path = report.paths[i];
            for (std::size_t j = 0; j < path.size(); ++j) {
                if (j != 0)
                    out.push_back(',');
                out += json_str(path[j]);
            }
            out.push_back(']');
        }
        out += "],\"bounds\":[";
        for (std::size_t i = 0; i < report.bounds.size(); ++i) {
            if (i != 0)
                out.push_back(',');
            out += "{\"from\":";
            out += json_str(report.bounds[i].from);
            out += ",\"req\":";
            out += json_str(report.bounds[i].req);
            out += "}";
        }
        out += "]}";
        return out;
    }

    void print_why_human(const WhyReport& report) {
        if (!report.index_known)
            std::println("{}", kNoIndex);
        std::println("{} {} {} yanked={}", report.name, report.version, report.origin,
                     yank_text(report.yanked));
        for (const std::vector<std::string>& path : report.paths) {
            std::string line = "path:";
            for (std::size_t i = 0; i < path.size(); ++i) {
                line += i == 0 ? " " : " -> ";
                line += path[i];
            }
            std::println("{}", line);
        }
        for (const WhyBound& bound : report.bounds)
            std::println("bound: {} {}", bound.from, bound.req);
    }

    int cmd_why(const fs::path& project, int argc, char** argv) {
        bool json = false;
        std::string name;
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--json") {
                json = true;
            } else if (arg.starts_with('-')) {
                return usage(kWhyUsage);
            } else if (!name.empty()) {
                return usage(kWhyUsage);
            } else {
                name = std::string(arg);
            }
        }
        if (name.empty())
            return usage(kWhyUsage);
        WhyReport report;
        std::string error;
        if (!explain_package(project, name, report, error))
            return fail(error);
        if (!report.found) {
            std::println(std::cerr, "error: \"{}\" is not in aura.lock", name);
            return 1;
        }
        if (json)
            std::println("{}", json_why(report));
        else
            print_why_human(report);
        return 0;
    }

    std::string json_outdated(const OutdatedReport& report) {
        std::string out = "{\"command\":\"outdated\",\"ok\":true,\"index_known\":";
        out += json_bool(report.index_known);
        out += ",\"packages\":[";
        for (std::size_t i = 0; i < report.packages.size(); ++i) {
            const OutdatedRow& row = report.packages[i];
            if (i != 0)
                out.push_back(',');
            out += "{\"name\":";
            out += json_str(row.name);
            out += ",\"locked\":";
            out += json_str(row.locked);
            out += ",\"newest_allowed\":";
            out += json_opt(row.newest_allowed);
            out += ",\"newest\":";
            out += json_opt(row.newest);
            out += ",\"index_known\":";
            out += json_bool(row.index_known);
            out += "}";
        }
        out += "]}";
        return out;
    }

    void print_outdated_human(const OutdatedReport& report) {
        if (!report.index_known)
            std::println("{}", kNoIndex);
        for (const OutdatedRow& row : report.packages) {
            const std::string missing =
                report.index_known ? std::string("-") : std::string(kNoIndex);
            const std::string allowed = row.newest_allowed.empty() ? missing : row.newest_allowed;
            const std::string newest = row.newest.empty() ? missing : row.newest;
            std::println("{} locked={} allowed={} newest={}", row.name, row.locked, allowed,
                         newest);
        }
    }

    int cmd_outdated(const fs::path& project, int argc, char** argv) {
        bool json = false;
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--json")
                json = true;
            else
                return usage(kOutdatedUsage);
        }
        OutdatedReport report;
        std::string error;
        if (!outdated_packages(project, report, error))
            return fail(error);
        if (json)
            std::println("{}", json_outdated(report));
        else
            print_outdated_human(report);
        return 0;
    }

    constexpr std::string_view kCacheUsage =
        "usage: aura cache ls [--json] [--dry-run]\n"
        "       aura cache prune --tmp [--json] [--dry-run]\n"
        "       aura cache prune --older-than DAYS [--json] [--dry-run]\n"
        "       aura cache clean [--json] [--dry-run]\n"
        "       aura cache verify [--json] [--dry-run]";

    struct CacheEntry {
        std::string name;
        std::string version;
        std::string hash;
        std::string prefix;
        fs::path dir;
        std::int64_t used = 0;
        std::uintmax_t bytes = 0;
        bool ok = true;
        std::string error;
    };

    void grant_write(const fs::path& root) {
        std::error_code ec;
        if (!fs::exists(root, ec) || ec)
            return;
        fs::permissions(root, fs::perms::owner_all, fs::perm_options::add, ec);
        if (!fs::is_directory(root, ec))
            return;
        for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
            fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, ec);
    }

    [[nodiscard]] bool cache_root(fs::path& root, std::string& error) {
        const char* home = std::getenv("HOME");
        if (home == nullptr || home[0] == '\0') {
            error = "error: HOME is not set";
            return false;
        }
        root = fs::path(home) / ".aura" / "pkg";
        return true;
    }

    [[nodiscard]] bool split_cache_name(std::string_view name, std::string& version,
                                        std::string& prefix) {
        const auto dash = name.rfind('-');
        if (dash == std::string_view::npos || dash == 0 || name.size() - dash != 9)
            return false;
        const std::string_view tail = name.substr(dash + 1);
        for (const char c : tail) {
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            if (!hex)
                return false;
        }
        version.assign(name.substr(0, dash));
        prefix.assign(tail);
        return !version.empty();
    }

    [[nodiscard]] std::int64_t mtime_of(const fs::path& path) {
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0)
            return 0;
        return static_cast<std::int64_t>(st.st_mtime);
    }

    [[nodiscard]] std::string format_time(std::int64_t sec) {
        if (sec <= 0)
            return "unknown";
        const std::time_t when = static_cast<std::time_t>(sec);
        std::tm tm{};
        if (::gmtime_r(&when, &tm) == nullptr)
            return "unknown";
        return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", tm.tm_year + 1900, tm.tm_mon + 1,
                           tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    }

    [[nodiscard]] std::uintmax_t tree_bytes(const fs::path& root) {
        std::uintmax_t total = 0;
        std::error_code ec;
        for (fs::recursive_directory_iterator
                 it(root, fs::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec))
                continue;
            const auto size = it->file_size(ec);
            if (!ec)
                total += size;
        }
        return total;
    }

    [[nodiscard]] std::string read_stored_hash(const fs::path& dir) {
        std::ifstream in(fs::path(dir.string() + ".hash"), std::ios::binary);
        if (!in)
            return {};
        std::string line;
        std::getline(in, line);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        return line;
    }

    [[nodiscard]] bool list_cache(const fs::path& root, std::vector<CacheEntry>& entries,
                                  std::string& error) {
        entries.clear();
        std::error_code ec;
        if (!fs::is_directory(root, ec))
            return true;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_directory(ec))
                continue;
            const fs::path name_dir = it->path();
            for (fs::directory_iterator child(name_dir, ec), child_end; !ec && child != child_end;
                 child.increment(ec)) {
                if (ec || !child->is_directory(ec)) {
                    ec.clear();
                    continue;
                }
                const std::string filename = child->path().filename().string();
                if (filename.empty() || filename[0] == '.')
                    continue;
                std::string version;
                std::string prefix;
                if (!split_cache_name(filename, version, prefix))
                    continue;
                CacheEntry entry;
                entry.name = name_dir.filename().string();
                entry.version = std::move(version);
                entry.prefix = std::move(prefix);
                entry.dir = child->path();
                entry.hash = read_stored_hash(entry.dir);
                const fs::path used(entry.dir.string() + ".used");
                entry.used = fs::is_regular_file(used, ec) ? mtime_of(used) : mtime_of(entry.dir);
                entry.bytes = tree_bytes(entry.dir);
                entries.push_back(std::move(entry));
            }
        }
        if (ec) {
            error = "error: cannot read the package cache";
            return false;
        }
        std::sort(entries.begin(), entries.end(),
                  [](const CacheEntry& left, const CacheEntry& right) {
                      if (left.name != right.name)
                          return left.name < right.name;
                      return left.version < right.version;
                  });
        return true;
    }

    void remove_entry(const CacheEntry& entry) {
        std::error_code ec;
        grant_write(entry.dir);
        fs::remove_all(entry.dir, ec);
        const fs::path native(entry.dir.string() + ".native");
        grant_write(native);
        fs::remove_all(native, ec);
        fs::remove(fs::path(entry.dir.string() + ".used"), ec);
        fs::remove(fs::path(entry.dir.string() + ".hash"), ec);
    }

    [[nodiscard]] bool tmp_pid(std::string_view name, long long& pid) {
        constexpr std::string_view kPrefix = ".tmp-";
        if (!name.starts_with(kPrefix))
            return false;
        name.remove_prefix(kPrefix.size());
        const auto dash = name.find('-');
        if (dash == std::string_view::npos || dash == 0)
            return false;
        pid = 0;
        for (std::size_t i = 0; i < dash; ++i) {
            const char c = name[i];
            if (c < '0' || c > '9')
                return false;
            pid = pid * 10 + (c - '0');
        }
        return true;
    }

    [[nodiscard]] bool pid_alive(long long pid) {
        if (pid <= 0)
            return false;
        if (::kill(static_cast<pid_t>(pid), 0) == 0)
            return true;
        return errno == EPERM;
    }

    void collect_temps(const fs::path& root, std::vector<fs::path>& out) {
        std::error_code ec;
        if (!fs::is_directory(root, ec))
            return;
        for (fs::recursive_directory_iterator
                 it(root, fs::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end; it.increment(ec)) {
            if (!it->is_directory(ec))
                continue;
            long long pid = 0;
            if (tmp_pid(it->path().filename().string(), pid))
                out.push_back(it->path());
        }
    }

    [[nodiscard]] bool verify_entry(CacheEntry& entry) {
        std::string actual;
        std::string hash_error;
        if (!aura::pkg::canonical_tree_hash(entry.dir, false, actual, hash_error)) {
            entry.ok = false;
            entry.error = hash_error.empty() ? "error: cannot hash the cache entry" : hash_error;
            return false;
        }
        entry.hash = actual;
        const std::string stored = read_stored_hash(entry.dir);
        bool match = false;
        if (!stored.empty())
            match = stored == actual;
        else if (actual.starts_with("sha256:") && actual.size() >= 7 + entry.prefix.size())
            match = actual.substr(7, entry.prefix.size()) == entry.prefix;
        if (!match) {
            entry.ok = false;
            entry.error = "error: cache entry was tampered";
            return false;
        }
        entry.ok = true;
        return true;
    }

    void print_cache_json(std::string_view command, bool dry_run,
                          const std::vector<CacheEntry>& entries,
                          const std::vector<std::string>& removed, bool as_entries) {
        std::string out = std::format("{{\"command\":{},\"ok\":{},\"dry_run\":{}",
                                      json_str(command), "true", dry_run ? "true" : "false");
        if (as_entries) {
            bool ok = true;
            for (const CacheEntry& entry : entries)
                ok = ok && entry.ok;
            // command object already started with ok true; rebuild when verify can fail.
            (void)ok;
        }
        if (!as_entries) {
            out += ",\"removed\":[";
            for (std::size_t i = 0; i < removed.size(); ++i) {
                if (i != 0)
                    out.push_back(',');
                out += json_str(removed[i]);
            }
            out += "]}";
            std::println("{}", out);
            return;
        }
        out += ",\"entries\":[";
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const CacheEntry& entry = entries[i];
            if (i != 0)
                out.push_back(',');
            out += std::format("{{\"name\":{},\"version\":{},\"hash\":{},\"bytes\":{},\"used\":{},"
                               "\"path\":{},\"ok\":{}",
                               json_str(entry.name), json_str(entry.version), json_str(entry.hash),
                               entry.bytes, json_str(format_time(entry.used)),
                               json_str(entry.dir.string()), entry.ok ? "true" : "false");
            if (!entry.ok)
                out += ",\"error\":" + json_str(entry.error);
            out.push_back('}');
        }
        out += "]}";
        std::println("{}", out);
    }

    int cmd_cache(int argc, char** argv) {
        bool json = false;
        bool dry_run = false;
        bool tmp = false;
        bool saw_days = false;
        int days = 0;
        std::string sub;
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--json") {
                json = true;
            } else if (arg == "--dry-run") {
                dry_run = true;
            } else if (arg == "--tmp") {
                tmp = true;
            } else if (arg == "--older-than") {
                if (i + 1 >= argc || saw_days)
                    return usage(kCacheUsage);
                const std::string_view text(argv[++i]);
                if (text.empty())
                    return usage(kCacheUsage);
                int value = 0;
                for (const char c : text) {
                    if (c < '0' || c > '9' || value > 100000)
                        return usage(kCacheUsage);
                    value = value * 10 + (c - '0');
                }
                days = value;
                saw_days = true;
            } else if (!arg.starts_with('-') && sub.empty()) {
                sub = std::string(arg);
            } else {
                return usage(kCacheUsage);
            }
        }
        if (sub != "ls" && sub != "prune" && sub != "clean" && sub != "verify")
            return usage(kCacheUsage);
        if (sub == "prune") {
            if (tmp == saw_days)
                return usage(kCacheUsage);
        } else if (tmp || saw_days) {
            return usage(kCacheUsage);
        }
        fs::path root;
        std::string error;
        if (!cache_root(root, error))
            return fail(error);
        std::vector<CacheEntry> entries;
        if (!list_cache(root, entries, error))
            return fail(error);
        std::vector<std::string> removed;
        if (sub == "ls") {
            if (json)
                print_cache_json("cache ls", dry_run, entries, removed, true);
            else {
                for (const CacheEntry& entry : entries)
                    std::println("{} {} {} {} {}", entry.name, entry.version,
                                 entry.hash.empty() ? "sha256:" + entry.prefix : entry.hash,
                                 entry.bytes, format_time(entry.used));
            }
            return 0;
        }
        if (sub == "verify") {
            bool ok = true;
            for (CacheEntry& entry : entries)
                ok = verify_entry(entry) && ok;
            if (json) {
                std::string out = std::format(
                    "{{\"command\":{},\"ok\":{},\"dry_run\":{},\"entries\":[",
                    json_str("cache verify"), ok ? "true" : "false", dry_run ? "true" : "false");
                for (std::size_t i = 0; i < entries.size(); ++i) {
                    const CacheEntry& entry = entries[i];
                    if (i != 0)
                        out.push_back(',');
                    out += std::format(
                        "{{\"name\":{},\"version\":{},\"hash\":{},\"path\":{},\"ok\":{}",
                        json_str(entry.name), json_str(entry.version), json_str(entry.hash),
                        json_str(entry.dir.string()), entry.ok ? "true" : "false");
                    if (!entry.ok)
                        out += ",\"error\":" + json_str(entry.error);
                    out.push_back('}');
                }
                out += "]}";
                std::println("{}", out);
            } else {
                for (const CacheEntry& entry : entries) {
                    if (entry.ok)
                        std::println("ok   {} {} {}", entry.name, entry.version,
                                     entry.dir.string());
                    else
                        std::println("FAIL {} {} {}", entry.name, entry.version,
                                     entry.dir.string());
                }
            }
            if (!ok)
                return fail("error: cache entry was tampered");
            return 0;
        }
        if (sub == "prune" && tmp) {
            std::vector<fs::path> temps;
            collect_temps(root, temps);
            const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
            for (const fs::path& path : temps) {
                long long pid = 0;
                if (!tmp_pid(path.filename().string(), pid))
                    continue;
                const bool stale = !pid_alive(pid) || now - mtime_of(path) > 3600;
                if (!stale)
                    continue;
                removed.push_back(path.string());
                if (!dry_run) {
                    grant_write(path);
                    std::error_code ec;
                    fs::remove_all(path, ec);
                }
            }
        } else if (sub == "prune") {
            const std::int64_t limit = static_cast<std::int64_t>(days) * 86400;
            const auto now = static_cast<std::int64_t>(
                std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
            for (const CacheEntry& entry : entries) {
                if (now - entry.used <= limit)
                    continue;
                removed.push_back(entry.dir.string());
                if (!dry_run)
                    remove_entry(entry);
            }
        } else {
            std::error_code ec;
            if (fs::is_directory(root, ec)) {
                for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
                    removed.push_back(it->path().string());
            }
            if (!dry_run) {
                for (const std::string& path : removed) {
                    const fs::path target(path);
                    grant_write(target);
                    fs::remove_all(target, ec);
                }
            }
        }
        const std::string command = sub == "clean" ? "cache clean" : "cache prune";
        if (json) {
            std::string out =
                std::format("{{\"command\":{},\"ok\":true,\"dry_run\":{},\"removed\":[",
                            json_str(command), dry_run ? "true" : "false");
            for (std::size_t i = 0; i < removed.size(); ++i) {
                if (i != 0)
                    out.push_back(',');
                out += json_str(removed[i]);
            }
            out += "]}";
            std::println("{}", out);
        } else {
            for (const std::string& path : removed)
                std::println("{} {}", dry_run ? "would remove" : "removed", path);
        }
        return 0;
    }

} // namespace

bool is_package_command(std::string_view sub) {
    return sub == "add" || sub == "remove" || sub == "update" || sub == "fetch" ||
           sub == "verify" || sub == "tree" || sub == "why" || sub == "outdated";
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
    if (sub == "tree")
        return cmd_tree(project, argc, argv);
    if (sub == "why")
        return cmd_why(project, argc, argv);
    if (sub == "outdated")
        return cmd_outdated(project, argc, argv);
    return cmd_verify(project, argc, argv);
}

ProjectEditLock::~ProjectEditLock() {
    if (fd_ < 0)
        return;
    ::flock(fd_, LOCK_UN);
    ::close(fd_);
    fd_ = -1;
}

bool ProjectEditLock::acquire(const std::filesystem::path& project, std::string& error) {
    constexpr int kWaitSeconds = 20;
    std::error_code ec;
    fs::create_directories(project / ".aura", ec);
    if (ec) {
        error = "error: cannot create .aura";
        return false;
    }
    const fs::path path = project / ".aura" / "pkg.flock";
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) {
        error = "error: cannot open the project lock";
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kWaitSeconds);
    for (;;) {
        if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) {
            const std::string pid = std::to_string(::getpid()) + "\n";
            if (::ftruncate(fd_, 0) == 0) {
                off_t offset = 0;
                std::string_view rest(pid);
                while (!rest.empty()) {
                    const ssize_t n = ::pwrite(fd_, rest.data(), rest.size(), offset);
                    if (n < 0) {
                        if (errno == EINTR)
                            continue;
                        break;
                    }
                    rest.remove_prefix(static_cast<std::size_t>(n));
                    offset += static_cast<off_t>(n);
                }
            }
            return true;
        }
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            error = "error: cannot lock the project";
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            std::string holder = "unknown";
            char buf[64] = {};
            const ssize_t n = ::pread(fd_, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                std::string text(buf, static_cast<std::size_t>(n));
                while (!text.empty() &&
                       (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
                    text.pop_back();
                bool digits = !text.empty();
                for (const char c : text) {
                    if (c < '0' || c > '9')
                        digits = false;
                }
                if (digits)
                    holder = std::move(text);
            }
            error = std::format("error: lock busy, held by pid {}", holder);
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(::aura::scale::kTwenty));
    }
}

int run_cache_command(int argc, char** argv) {
    return cmd_cache(argc, argv);
}

} // namespace aura::cli
