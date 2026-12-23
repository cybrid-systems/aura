#include "core/scale_constants.hh"
// package_roots.cpp — materialize aura.lock packages into the cache or vendor.
//
// git sources are a shallow clone of the locked tag (then the commit, if the
// tag is absent). The clone's commit and canonical tree hash must match the
// lock. HTTP mirrors and native artifacts are GET-only. The installed cache
// directory is read-only; a later hash mismatch refuses instead of refetching.

#include "compiler/package_roots.hh"

#include "compiler/package_caps.hh"
#include "compiler/package_fetch_guard.hh"
#include "compiler/package_native.hh"
#include "compiler/package_tree.hh"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace aura::pkg {
namespace {

    namespace fs = std::filesystem;

    // POSIX open(2) with a mode argument is variadic. The bounds check counts
    // every call as a C variadic call; the mode is positional here, so route
    // the three cache-writer opens through one annotated helper.
    [[nodiscard]] int open_with_mode(const char* path, int flags, mode_t mode) noexcept {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
        return ::open(path, flags, mode);
    }

    struct Native {
        std::string target;
        std::string url;
        std::string sha256;
        std::string sig;
        std::string key;
    };

    struct Pin {
        std::string name;
        std::string version;
        std::string source;
        std::string commit;
        std::string tree_hash;
        std::vector<Native> natives;
    };

    std::string trim_view(std::string_view text) {
        auto space = [](char chr) {
            return chr == ' ' || chr == '\t' || chr == '\r' || chr == '\n';
        };
        std::size_t begin = 0;
        while (begin < text.size() && space(text[begin]))
            ++begin;
        std::size_t end = text.size();
        while (end > begin && space(text[end - 1]))
            --end;
        return std::string(text.substr(begin, end - begin));
    }

    void lower_ascii(std::string& text) {
        for (char& chr : text) {
            if (chr >= 'A' && chr <= 'Z')
                chr = static_cast<char>(chr - 'A' + 'a');
        }
    }

    bool unquote(std::string_view raw, std::string& out) {
        const std::string trimmed = trim_view(raw);
        const std::string_view text = trimmed;
        if (text.size() < 2 || text.front() != '"' || text.back() != '"')
            return false;
        out.clear();
        for (std::size_t index = 1; index + 1 < text.size(); ++index) {
            const char chr = text[index];
            if (chr == '\\' && index + 2 < text.size()) {
                const char next = text[index + 1];
                ++index;
                if (next == 'n')
                    out.push_back('\n');
                else if (next == 't')
                    out.push_back('\t');
                else
                    out.push_back(next);
            } else {
                out.push_back(chr);
            }
        }
        return true;
    }

    std::string quote(std::string_view text) {
        std::string out;
        out.push_back('"');
        for (const unsigned char chr : text) {
            if (chr == '\\' || chr == '"') {
                out.push_back('\\');
                out.push_back(static_cast<char>(chr));
            } else if (chr == '\n') {
                out += "\\n";
            } else if (chr == '\t') {
                out += "\\t";
            } else {
                out.push_back(static_cast<char>(chr));
            }
        }
        out.push_back('"');
        return out;
    }

    bool parse_pins(const std::string& text, std::vector<Pin>& out, std::string& error) {
        Pin* current = nullptr;
        bool in_native = false;
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            std::size_t eol = text.find('\n', cursor);
            if (eol == std::string::npos)
                eol = text.size();
            std::string_view line(text.data() + cursor, eol - cursor);
            cursor = eol < text.size() ? eol + 1 : text.size();
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            const std::string trimmed = trim_view(line);
            if (trimmed.empty() || trimmed.front() == '#')
                continue;
            if (trimmed.starts_with("[[")) {
                if (trimmed == "[[package]]") {
                    out.push_back(Pin{});
                    current = &out.back();
                    in_native = false;
                } else if (trimmed == "[[package.native]]") {
                    if (current == nullptr) {
                        error = "error: [[package.native]] before [[package]]";
                        return false;
                    }
                    current->natives.push_back(Native{});
                    in_native = true;
                } else {
                    error = std::format("error: unsupported lock table {}", trimmed);
                    return false;
                }
                continue;
            }
            const std::size_t eq_pos = trimmed.find('=');
            if (eq_pos == std::string::npos)
                continue;
            const std::string key = trim_view(std::string_view(trimmed).substr(0, eq_pos));
            const std::string raw = trim_view(std::string_view(trimmed).substr(eq_pos + 1));
            if (current == nullptr || raw.empty() || raw.front() != '"')
                continue;
            std::string value;
            if (!unquote(raw, value)) {
                error = std::format("error: bad lock string for {}", key);
                return false;
            }
            if (in_native) {
                Native& native = current->natives.back();
                if (key == "target")
                    native.target = value;
                else if (key == "url")
                    native.url = value;
                else if (key == "sha256")
                    native.sha256 = value;
                else if (key == "sig")
                    native.sig = value;
                else if (key == "key")
                    native.key = value;
            } else if (key == "name") {
                current->name = value;
            } else if (key == "version") {
                current->version = value;
            } else if (key == "source") {
                current->source = value;
            } else if (key == "commit") {
                current->commit = value;
                lower_ascii(current->commit);
            } else if (key == "tree-hash") {
                current->tree_hash = value;
                lower_ascii(current->tree_hash);
            }
        }
        for (const Pin& pin : out) {
            if (pin.name.empty() || pin.version.empty() || pin.tree_hash.empty()) {
                error = "error: lock package is missing name, version, or tree-hash";
                return false;
            }
        }
        return true;
    }

    bool load_pins(const fs::path& path, std::vector<Pin>& out, std::string& error) {
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            out.clear();
            return true;
        }
        std::string text;
        if (!read_binary(path, text, error))
            return false;
        return parse_pins(text, out, error);
    }

    const Pin* find_pin(const std::vector<Pin>& pins, std::string_view name) {
        for (const Pin& pin : pins) {
            if (pin.name == name)
                return &pin;
        }
        return nullptr;
    }

    bool offline_mode() {
        if (const char* offline = std::getenv("AURA_PKG_OFFLINE");
            offline != nullptr && std::string_view(offline) == "1")
            return true;
        if (const char* frozen = std::getenv("AURA_PKG_FROZEN");
            frozen != nullptr && std::string_view(frozen) == "1")
            return true;
        return false;
    }

    std::string host_target() {
        return host_target_name();
    }

    const Native* host_native(const Pin& pin) {
        const std::string host = host_target();
        const Native* alias = nullptr;
        for (const Native& native : pin.natives) {
            if (native.target == host)
                return &native;
            if (alias == nullptr && targets_compatible(native.target, host))
                alias = &native;
        }
        return alias;
    }

    bool effective_native(const fs::path& project, const Pin& pin, bool& present, bool& local_build,
                          Native& native, std::string& error) {
        present = false;
        local_build = false;
        bool found = false;
        LocalNative local;
        if (!read_local_native(project, pin.name, pin.version, found, local, error))
            return false;
        if (found) {
            present = true;
            local_build = true;
            native = Native{};
            native.target = local.target;
            native.url = local.path;
            native.sha256 = local.sha256;
            return true;
        }
        const Native* selected = host_native(pin);
        if (selected == nullptr)
            return true;
        present = true;
        native = *selected;
        return true;
    }

    std::string bare_sha(std::string text) {
        lower_ascii(text);
        constexpr std::string_view kPrefix = "sha256:";
        if (text.starts_with(kPrefix))
            text.erase(0, kPrefix.size());
        return text;
    }

    bool hash_prefix(const Pin& pin, std::string& prefix, std::string& error) {
        constexpr std::string_view kPrefix = "sha256:";
        if (!pin.tree_hash.starts_with(kPrefix) ||
            pin.tree_hash.size() != kPrefix.size() + ::aura::scale::kBits64) {
            error = std::format("error: tree-hash of \"{}\" is not sha256:<64 hex>", pin.name);
            return false;
        }
        prefix = pin.tree_hash.substr(kPrefix.size(), 8);
        return true;
    }

    fs::path cache_path(const Pin& pin, std::string& error) {
        const char* home = std::getenv("HOME");
        if (home == nullptr || home[0] == '\0') {
            error = "error: HOME is not set";
            return {};
        }
        std::string prefix;
        if (!hash_prefix(pin, prefix, error))
            return {};
        return fs::path(home) / ".aura" / "pkg" / pin.name / (pin.version + "-" + prefix);
    }

    fs::path native_dir_for(const fs::path& tree) {
        return fs::path(tree.string() + ".native");
    }

    std::string rewrite_url(std::string url) {
        const char* mirror = std::getenv("AURA_PKG_MIRROR");
        if (mirror == nullptr || mirror[0] == '\0')
            return url;
        constexpr std::string_view kHttps = "https://github.com/";
        constexpr std::string_view kHttp = "http://github.com/";
        std::string rest;
        if (url.starts_with(kHttps))
            rest = url.substr(kHttps.size());
        else if (url.starts_with(kHttp))
            rest = url.substr(kHttp.size());
        else
            return url;
        std::string root(mirror);
        while (!root.empty() && root.back() == '/')
            root.pop_back();
        return root + "/" + rest;
    }

    bool as_local(const std::string& url, fs::path& out) {
        constexpr std::string_view kFile = "file://";
        if (url.starts_with(kFile)) {
            out = url.substr(kFile.size());
            return true;
        }
        if (!url.empty() && url.front() == '/') {
            out = url;
            return true;
        }
        return false;
    }

    // Issue #5816: every git/curl/tar child runs through the shared guard:
    // private O_EXCL temp files, its own process group and a total timeout.
    using guard::RunStatus;
    using guard::Tool;

    bool run_command(Tool tool, const std::vector<std::string>& args, std::string* output,
                     std::string& error, RunStatus* status = nullptr) {
        const RunStatus ran = guard::run_tool(tool, args, output, error);
        if (status != nullptr)
            *status = ran;
        return ran == RunStatus::Ok;
    }

    bool git_head(const fs::path& repo, std::string& head, std::string& error) {
        std::string output;
        if (!run_command(Tool::Git, {"-C", repo.string(), "rev-parse", "HEAD"}, &output, error))
            return false;
        head = trim_view(output);
        lower_ascii(head);
        if (head.size() != ::aura::scale::kForty) {
            error = "error: git rev-parse did not return a commit";
            return false;
        }
        return true;
    }

    bool is_git_repo(const fs::path& path) {
        std::error_code ec;
        if (fs::exists(path / ".git", ec))
            return true;
        return fs::is_regular_file(path / "HEAD", ec) && fs::is_directory(path / "objects", ec);
    }

    void remove_git_dir(const fs::path& root) {
        std::error_code ec;
        fs::remove_all(root / ".git", ec);
    }

    // *timed_out: a transport hang already used the whole AURA_PKG_TIMEOUT;
    // the caller must not try further tags or the archive fallback.
    bool clone_tag(const std::string& remote, const Pin& pin, const fs::path& dest,
                   std::string& error, bool* timed_out = nullptr) {
        std::error_code ec;
        if (!guard::remote_allowed(remote, error))
            return false;
        if (!pin.commit.empty() && !hex_digits(pin.commit, ::aura::scale::kForty)) {
            error =
                std::format("error: lockfile commit for \"{}\" is not a 40-digit hex id", pin.name);
            return false;
        }
        const guard::Limits lim = guard::limits();
        auto finish = [&](std::string& err) {
            if (guard::check_tree_size(dest.string(), lim, err))
                return true;
            fs::remove_all(dest, ec);
            return false;
        };
        const std::vector<std::string> tags{"v" + pin.version, pin.version};
        std::string last = error;
        for (const std::string& tag : tags) {
            fs::remove_all(dest, ec);
            std::string cmd_error;
            const std::vector<std::string> args{"-c",    "core.autocrlf=false",
                                                "-c",    "advice.detachedHead=false",
                                                "clone", "--depth",
                                                "1",     "--branch",
                                                tag,     "--",
                                                remote,  dest.string()};
            RunStatus ran = RunStatus::Ok;
            if (!run_command(Tool::Git, args, nullptr, cmd_error, &ran)) {
                last = cmd_error;
                fs::remove_all(dest, ec);
                // A hang already used the whole timeout and a missing git
                // will not appear for the next tag: stop here.
                if (ran == RunStatus::TimedOut || ran == RunStatus::Missing) {
                    if (timed_out != nullptr)
                        *timed_out = ran == RunStatus::TimedOut;
                    error = cmd_error;
                    return false;
                }
                continue;
            }
            std::string head;
            if (!git_head(dest, head, cmd_error)) {
                fs::remove_all(dest, ec);
                error = cmd_error;
                return false;
            }
            remove_git_dir(dest);
            if (!pin.commit.empty() && head != pin.commit) {
                fs::remove_all(dest, ec);
                error = std::format(
                    "error: tag {} of \"{}\" moved\nexpected commit {}\nactual commit {}",
                    pin.version, pin.name, pin.commit, head);
                return false;
            }
            return finish(error);
        }
        if (!pin.commit.empty()) {
            fs::remove_all(dest, ec);
            fs::create_directories(dest, ec);
            if (ec) {
                error = std::format("error: cannot create {}", dest.string());
                return false;
            }
            if (!run_command(Tool::Git, {"-c", "core.autocrlf=false", "init", dest.string()},
                             nullptr, error))
                return false;
            if (!run_command(Tool::Git,
                             {"-C", dest.string(), "remote", "add", "--", "origin", remote},
                             nullptr, error))
                return false;
            if (!run_command(Tool::Git,
                             {"-C", dest.string(), "fetch", "--depth", "1", "origin", pin.commit},
                             nullptr, error)) {
                fs::remove_all(dest, ec);
                if (!last.empty())
                    error = last;
                return false;
            }
            if (!run_command(Tool::Git,
                             {"-C", dest.string(), "checkout", "--detach", "--quiet", "FETCH_HEAD"},
                             nullptr, error)) {
                fs::remove_all(dest, ec);
                return false;
            }
            std::string head;
            if (!git_head(dest, head, error)) {
                fs::remove_all(dest, ec);
                return false;
            }
            remove_git_dir(dest);
            if (head != pin.commit) {
                fs::remove_all(dest, ec);
                error = std::format(
                    "error: tag {} of \"{}\" moved\nexpected commit {}\nactual commit {}",
                    pin.version, pin.name, pin.commit, head);
                return false;
            }
            return finish(error);
        }
        error = last.empty() ? std::format("error: cannot fetch \"{}\" {}", pin.name, pin.version)
                             : last;
        return false;
    }

    bool copy_tree(const fs::path& from, const fs::path& dest, std::string& error) {
        std::error_code ec;
        fs::remove_all(dest, ec);
        fs::create_directories(dest.parent_path(), ec);
        fs::copy(from, dest, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
        if (ec) {
            error = std::format("error: cannot copy {}: {}", from.string(), ec.message());
            return false;
        }
        remove_git_dir(dest);
        return true;
    }

    // Issue #5816: list before extracting. Only regular files and directories
    // with relative, '..'-free names, within the file-count and byte limits,
    // reach `tar -x`; ownership and modes from the archive are not applied.
    bool extract_archive(const fs::path& archive, const fs::path& dest, std::string& error) {
        std::error_code ec;
        fs::remove_all(dest, ec);
        fs::create_directories(dest, ec);
        if (ec) {
            error = std::format("error: cannot create {}", dest.string());
            return false;
        }
        const std::string name = archive.filename().string();
        std::vector<std::string> codec;
        if (name.ends_with(".tar.zst") || name.ends_with(".tzst"))
            codec = {"--zstd"};
        else if (name.ends_with(".tar.gz") || name.ends_with(".tgz"))
            codec = {"-z"};
        std::vector<std::string> list = codec;
        list.insert(list.end(), {"-tv", "-f", archive.string()});
        std::string listing;
        const guard::Limits lim = guard::limits();
        if (!run_command(Tool::Tar, list, &listing, error) ||
            !guard::check_tar_listing(listing, lim, error)) {
            fs::remove_all(dest, ec);
            return false;
        }
        std::vector<std::string> args = codec;
        args.insert(args.end(), {"--no-same-owner", "--no-same-permissions", "-x", "-f",
                                 archive.string(), "-C", dest.string()});
        if (!run_command(Tool::Tar, args, nullptr, error) ||
            !guard::check_tree_size(dest.string(), lim, error)) {
            fs::remove_all(dest, ec);
            return false;
        }
        return true;
    }

    bool fetch_http(const std::string& url, const fs::path& dest, std::string& error) {
        fs::create_directories(dest.parent_path());
        // Issue #5816: https only (also across redirects) unless
        // AURA_PKG_ALLOW_INSECURE=1, bounded connect/total time and size.
        const guard::Limits lim = guard::limits();
        const std::string proto = lim.allow_insecure ? "=http,https" : "=https";
        if (!lim.allow_insecure && url.starts_with("http://")) {
            error = std::format("error: refusing to download {} over plain http; use https:// or "
                                "set AURA_PKG_ALLOW_INSECURE=1",
                                url);
            return false;
        }
        return run_command(Tool::Curl,
                           {"--fail", "--silent", "--show-error", "--location", "--proto", proto,
                            "--proto-redir", proto, "--connect-timeout", "10", "--max-time",
                            std::to_string(lim.timeout_seconds), "--max-filesize",
                            std::to_string(lim.max_bytes), "--output", dest.string(), url},
                           nullptr, error);
    }

    bool place_bytes(const std::string& url, const fs::path& dest, std::string& error) {
        const std::string rewritten = rewrite_url(url);
        fs::path local;
        std::error_code ec;
        if (as_local(rewritten, local) && fs::is_regular_file(local, ec)) {
            fs::create_directories(dest.parent_path(), ec);
            fs::copy_file(local, dest, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                error = std::format("error: cannot copy {}", local.string());
                return false;
            }
            return true;
        }
        if (offline_mode()) {
            error = std::format("error: cannot fetch {} (offline)", url);
            return false;
        }
        if (!rewritten.starts_with("http://") && !rewritten.starts_with("https://")) {
            error = std::format("error: cannot fetch {}", rewritten);
            return false;
        }
        return fetch_http(rewritten, dest, error);
    }

    bool file_sha(const fs::path& path, std::string& hex, std::string& error) {
        std::string bytes;
        if (!read_binary(path, bytes, error))
            return false;
        return sha256_string(bytes, hex, error);
    }

    bool tree_matches(const fs::path& root, const Pin& pin, std::string& error) {
        std::string actual;
        if (!canonical_tree_hash(root, false, actual, error))
            return false;
        if (actual != pin.tree_hash) {
            error = std::format("error: tree-hash mismatch for \"{}\" {}\nexpected {}\nactual {}",
                                pin.name, pin.version, pin.tree_hash, actual);
            return false;
        }
        return true;
    }

    void make_readonly(const fs::path& root) {
        std::error_code ec;
        std::vector<fs::path> dirs;
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator
                 it(root, fs::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end; it.increment(ec)) {
            const fs::file_status st = it->symlink_status(ec);
            if (ec)
                break;
            if (fs::is_directory(st))
                dirs.push_back(it->path());
            else if (fs::is_regular_file(st))
                files.push_back(it->path());
        }
        const fs::perms file_bits =
            fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read;
        const fs::perms exec_bits =
            fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
        const fs::perms dir_bits = file_bits | exec_bits;
        for (const fs::path& file : files) {
            const fs::file_status st = fs::symlink_status(file, ec);
            fs::perms mode = file_bits;
            if ((st.permissions() & exec_bits) != fs::perms::none)
                mode |= exec_bits;
            fs::permissions(file, mode, fs::perm_options::replace, ec);
        }
        for (const fs::path& dir : dirs)
            fs::permissions(dir, dir_bits, fs::perm_options::replace, ec);
        fs::permissions(root, dir_bits, fs::perm_options::replace, ec);
    }

    bool finish_native_file(const fs::path& project, const Pin& pin, const Native& native,
                            bool local_build, const fs::path& file, std::string& error) {
        if (!native_archive_file(file))
            return true;
        NativeLoad spec;
        spec.target = native.target;
        spec.sha256 = native.sha256;
        spec.sig = native.sig;
        spec.key = native.key;
        spec.local = local_build;
        return accept_native_archive(project, pin.name, spec, file, error);
    }

    bool verify_native_file(const fs::path& project, const Pin& pin, const fs::path& dir,
                            bool allow_missing, std::string& error) {
        bool present = false;
        bool local_build = false;
        Native native;
        if (!effective_native(project, pin, present, local_build, native, error))
            return false;
        if (!present)
            return true;
        const fs::path file = dir / native.target;
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) {
            if (allow_missing)
                return true;
            error = std::format("error: native artifact for \"{}\" {} {} is missing", pin.name,
                                pin.version, native.target);
            return false;
        }
        std::string actual;
        if (!file_sha(file, actual, error))
            return false;
        const std::string expected = bare_sha(native.sha256);
        if (actual != expected) {
            error = std::format(
                "error: artifact sha256 mismatch for \"{}\" {} {}\nexpected {}\nactual {}",
                pin.name, pin.version, native.target, expected, actual);
            return false;
        }
        return finish_native_file(project, pin, native, local_build, file, error);
    }

    bool install_native(const fs::path& project, const Pin& pin, const fs::path& tree,
                        std::string& error) {
        bool present = false;
        bool local_build = false;
        Native native;
        if (!effective_native(project, pin, present, local_build, native, error))
            return false;
        if (!present || native.url.empty())
            return true;
        const fs::path dir = native_dir_for(tree);
        const fs::path file = dir / native.target;
        std::error_code ec;
        if (fs::is_regular_file(file, ec)) {
            std::string actual;
            if (!file_sha(file, actual, error))
                return false;
            if (actual == bare_sha(native.sha256))
                return finish_native_file(project, pin, native, local_build, file, error);
            if (!local_build) {
                error = std::format(
                    "error: artifact sha256 mismatch for \"{}\" {} {}\nexpected {}\nactual {}",
                    pin.name, pin.version, native.target, bare_sha(native.sha256), actual);
                return false;
            }
            fs::remove(file, ec);
            fs::remove_all(fs::path(file.string() + ".d"), ec);
        }
        if (offline_mode() && !local_build)
            return true;
        const fs::path tmp = dir / (native.target + ".tmp");
        fs::create_directories(dir, ec);
        if (!place_bytes(native.url, tmp, error))
            return false;
        std::string actual;
        if (!file_sha(tmp, actual, error)) {
            fs::remove(tmp, ec);
            return false;
        }
        const std::string expected = bare_sha(native.sha256);
        if (actual != expected) {
            fs::remove(tmp, ec);
            error = std::format(
                "error: artifact sha256 mismatch for \"{}\" {} {}\nexpected {}\nactual {}",
                pin.name, pin.version, native.target, expected, actual);
            return false;
        }
        fs::rename(tmp, file, ec);
        if (ec) {
            error = std::format("error: cannot install native artifact for \"{}\"", pin.name);
            return false;
        }
        fs::permissions(file,
                        fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read,
                        fs::perm_options::replace, ec);
        return finish_native_file(project, pin, native, local_build, file, error);
    }

    bool hoist_single_dir(const fs::path& dest, const Pin& pin, std::string& error) {
        std::string ignored;
        if (tree_matches(dest, pin, ignored))
            return true;
        std::error_code ec;
        std::vector<fs::path> children;
        for (fs::directory_iterator it(dest, ec), end; !ec && it != end; it.increment(ec))
            children.push_back(it->path());
        if (children.size() != 1 || !fs::is_directory(children[0], ec)) {
            error.clear();
            return tree_matches(dest, pin, error);
        }
        if (!tree_matches(children[0], pin, ignored)) {
            error.clear();
            return tree_matches(dest, pin, error);
        }
        const fs::path nested = children[0];
        const fs::path hold = dest.parent_path() / (dest.filename().string() + ".hoist");
        fs::rename(nested, hold, ec);
        if (ec) {
            error = "error: cannot unwrap fetched archive";
            return false;
        }
        fs::remove_all(dest, ec);
        fs::rename(hold, dest, ec);
        if (ec) {
            error = "error: cannot unwrap fetched archive";
            return false;
        }
        return true;
    }

    bool fetch_into(const Pin& pin, const fs::path& dest, std::string& error) {
        std::error_code ec;
        fs::remove_all(dest, ec);
        if (pin.source.starts_with("path+")) {
            error = std::format("error: \"{}\" is a path package and is not fetched", pin.name);
            return false;
        }
        std::string remote = pin.source;
        constexpr std::string_view kGit = "git+";
        if (remote.starts_with(kGit))
            remote.erase(0, kGit.size());
        remote = rewrite_url(remote);
        fs::path local;
        if (as_local(remote, local)) {
            if (fs::is_directory(local, ec) && is_git_repo(local))
                return clone_tag(local.string(), pin, dest, error);
            if (fs::is_directory(local, ec))
                return copy_tree(local, dest, error);
            if (fs::is_regular_file(local, ec))
                return extract_archive(local, dest, error) && hoist_single_dir(dest, pin, error);
            error =
                std::format("error: cannot fetch \"{}\" {} from {}", pin.name, pin.version, remote);
            return false;
        }
        if (offline_mode()) {
            error = std::format(
                "error: \"{}\" {} is not in the vendor directory or the cache (offline)", pin.name,
                pin.version);
            return false;
        }
        bool hung = false;
        if (clone_tag(remote, pin, dest, error, &hung))
            return true;
        if (hung || (!remote.starts_with("http://") && !remote.starts_with("https://")))
            return false;
        const std::string archive = remote + "/archive/refs/tags/v" + pin.version + ".tar.gz";
        const fs::path tarball = dest.string() + ".tar.gz";
        std::string curl_error;
        if (!place_bytes(archive, tarball, curl_error)) {
            if (!error.empty())
                return false;
            error = curl_error;
            return false;
        }
        const bool extracted = extract_archive(tarball, dest, error);
        fs::remove(tarball, ec);
        if (!extracted)
            return false;
        return hoist_single_dir(dest, pin, error);
    }

    fs::path project_of(const std::string& base) {
        auto has_manifest = [](const fs::path& dir) {
            std::error_code ec;
            return fs::is_regular_file(dir / "aura.toml", ec);
        };
        if (const char* env = std::getenv("AURA_PKG_PROJECT");
            env != nullptr && env[0] != '\0' && has_manifest(env))
            return fs::path(env);
        auto walk = [&](fs::path dir) {
            if (dir.empty())
                return fs::path{};
            for (;;) {
                if (has_manifest(dir))
                    return dir;
                const fs::path parent = dir.parent_path();
                if (parent.empty() || parent == dir)
                    return fs::path{};
                dir = parent;
            }
        };
        if (!base.empty()) {
            if (const fs::path found = walk(base); !found.empty())
                return found;
        }
        std::error_code ec;
        const fs::path cwd = fs::current_path(ec);
        if (ec)
            return {};
        return walk(cwd);
    }

    void grant_owner_write(const fs::path& root);

    // The cache tree is mode 0555, so last-use and the full tree hash live
    // beside it: <dir>.used and <dir>.hash. A failure here does not fail the
    // fetch; verify falls back to the directory name's hash prefix.
    void note_cache_use(const fs::path& final, std::string_view tree_hash) {
        std::error_code err;
        if (!tree_hash.empty()) {
            const fs::path hash_path(final.string() + ".hash");
            if (!fs::is_regular_file(hash_path, err)) {
                const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
                const fs::path tmp = hash_path.string() +
                                     std::format(".tmp-{}-{}", static_cast<long long>(::getpid()),
                                                 static_cast<long long>(stamp));
                const int file_fd =
                    open_with_mode(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
                if (file_fd >= 0) {
                    std::string body(tree_hash);
                    body.push_back('\n');
                    std::string_view rest(body);
                    bool wrote = true;
                    while (!rest.empty()) {
                        const ssize_t got = ::write(file_fd, rest.data(), rest.size());
                        if (got < 0) {
                            if (errno == EINTR)
                                continue;
                            wrote = false;
                            break;
                        }
                        rest.remove_prefix(static_cast<std::size_t>(got));
                    }
                    if (wrote && ::close(file_fd) != 0)
                        wrote = false;
                    else if (!wrote)
                        ::close(file_fd);
                    if (wrote)
                        fs::rename(tmp, hash_path, err);
                    if (!wrote || err)
                        fs::remove(tmp, err);
                }
            }
        }
        const fs::path used_path(final.string() + ".used");
        const int used = open_with_mode(used_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (used >= 0) {
            ::futimens(used, nullptr);
            ::close(used);
        }
    }

    bool ensure_cached(const fs::path& project, const Pin& pin, fs::path& root,
                       std::string& error) {
        const fs::path final = cache_path(pin, error);
        if (final.empty())
            return false;
        std::error_code ec;
        if (fs::is_directory(final, ec)) {
            if (!tree_matches(final, pin, error))
                return false;
            note_cache_use(final, pin.tree_hash);
            // A local override replaces a cached published blob. verify_native_file
            // refuses that mismatch; install_native removes it and copies the override.
            bool present = false;
            bool local_build = false;
            Native preview;
            if (!effective_native(project, pin, present, local_build, preview, error))
                return false;
            if (!local_build &&
                !verify_native_file(project, pin, native_dir_for(final), true, error))
                return false;
            root = final;
            return install_native(project, pin, final, error);
        }
        if (offline_mode()) {
            error = std::format(
                "error: \"{}\" {} is not in the vendor directory or the cache (offline)", pin.name,
                pin.version);
            return false;
        }
        fs::create_directories(final.parent_path(), ec);
        if (ec) {
            error = std::format("error: cannot create {}", final.parent_path().string());
            return false;
        }
        fs::path tmp;
        for (int attempt = 0; attempt < 8 && tmp.empty(); ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            const fs::path candidate =
                final.parent_path() / std::format(".tmp-{}-{}", static_cast<long long>(::getpid()),
                                                  static_cast<long long>(stamp) + attempt);
            std::error_code created;
            if (fs::create_directory(candidate, created))
                tmp = candidate;
            else if (created)
                break;
        }
        if (tmp.empty()) {
            error = "error: cannot create the cache directory";
            return false;
        }
        if (!fetch_into(pin, tmp, error)) {
            fs::remove_all(tmp, ec);
            return false;
        }
        if (!hoist_single_dir(tmp, pin, error) || !tree_matches(tmp, pin, error)) {
            fs::remove_all(tmp, ec);
            return false;
        }
        make_readonly(tmp);
        fs::rename(tmp, final, ec);
        if (ec) {
            // rename lost to the other process. The tree is already 0555, so
            // restore owner write or remove_all leaves the .tmp directory behind.
            grant_owner_write(tmp);
            fs::remove_all(tmp, ec);
            if (fs::is_directory(final, ec) && tree_matches(final, pin, error)) {
                note_cache_use(final, pin.tree_hash);
                root = final;
                return install_native(project, pin, final, error);
            }
            error = std::format("error: cannot install cache for \"{}\"", pin.name);
            return false;
        }
        note_cache_use(final, pin.tree_hash);
        root = final;
        return install_native(project, pin, final, error);
    }

    bool use_vendor_pin(const fs::path& project, const Pin& pin, const Pin* lock_pin,
                        fs::path& root, std::string& error) {
        const fs::path dir = project / "vendor" / pin.name;
        std::error_code ec;
        if (!fs::is_directory(dir, ec))
            return false;
        if (lock_pin != nullptr && lock_pin->tree_hash != pin.tree_hash) {
            error = std::format("error: vendor \"{}\" does not match aura.lock", pin.name);
            return false;
        }
        if (!tree_matches(dir, pin, error))
            return false;
        const fs::path natives = project / "vendor" / (pin.name + ".native");
        if (!verify_native_file(project, pin, natives, true, error))
            return false;
        root = dir;
        return true;
    }

    // pkg call only installs the host artifact, so a forged signature on
    // another target (the arm64 row sorts first on x86) used to be ignored.
    // Every recorded signature has to match its own sha256.
    bool recorded_signatures_ok(const Pin& pin, std::string& error) {
        for (const Native& native : pin.natives) {
            if (native.sig.empty() && native.key.empty())
                continue;
            if (!native_recorded_signature_ok(native.sha256, native.sig, native.key, error))
                return false;
        }
        return true;
    }

    bool ensure_pin(const fs::path& project, const Pin& pin, const Pin* lock_pin, fs::path& root,
                    std::string& error) {
        if (!recorded_signatures_ok(lock_pin != nullptr ? *lock_pin : pin, error))
            return false;
        std::string vendor_error;
        if (use_vendor_pin(project, pin, lock_pin, root, vendor_error))
            return true;
        if (!vendor_error.empty() &&
            (vendor_error.find("tree-hash mismatch") != std::string::npos ||
             vendor_error.find("does not match aura.lock") != std::string::npos ||
             vendor_error.find("artifact sha256 mismatch") != std::string::npos)) {
            error = vendor_error;
            return false;
        }
        const Pin& source = lock_pin != nullptr ? *lock_pin : pin;
        if (source.source.starts_with("path+")) {
            const fs::path dir = project / source.source.substr(5);
            if (!tree_matches(dir, source, error))
                return false;
            root = dir;
            return true;
        }
        return ensure_cached(project, source, root, error);
    }

    std::string manifest_text(const std::vector<Pin>& pins, const fs::path& vendor) {
        std::string out = "version = 1\n";
        for (const Pin& pin : pins) {
            out += "\n[[package]]\n";
            out += "name = " + quote(pin.name) + "\n";
            out += "version = " + quote(pin.version) + "\n";
            out += "source = " + quote(pin.source) + "\n";
            if (!pin.commit.empty())
                out += "commit = " + quote(pin.commit) + "\n";
            out += "tree-hash = " + quote(pin.tree_hash) + "\n";
            const Native* native = host_native(pin);
            const fs::path file = vendor / (pin.name + ".native") / (native ? native->target : "");
            std::error_code ec;
            if (native != nullptr && fs::is_regular_file(file, ec)) {
                out += "[[package.native]]\n";
                out += "target = " + quote(native->target) + "\n";
                out += "url = " + quote(native->url) + "\n";
                out += "sha256 = " + quote(bare_sha(native->sha256)) + "\n";
                if (!native->sig.empty())
                    out += "sig = " + quote(native->sig) + "\n";
                if (!native->key.empty())
                    out += "key = " + quote(native->key) + "\n";
            }
        }
        return out;
    }

    // The cache tree is mode 0555. filesystem::copy applies that mode to the
    // destination directory before writing its children, which then fails.
    // Vendor is a project-owned tree, so directories stay writable.
    void grant_owner_write(const fs::path& root) {
        std::error_code ec;
        if (!fs::exists(root, ec) || ec)
            return;
        fs::permissions(root, fs::perms::owner_all, fs::perm_options::add, ec);
        for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
            fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, ec);
    }

    bool copy_entries(const fs::path& from, const fs::path& dest, std::string& error) {
        std::error_code ec;
        fs::create_directories(dest, ec);
        if (ec) {
            error = std::format("error: cannot create {}", dest.string());
            return false;
        }
        for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end;
             it.increment(ec)) {
            const fs::path target = dest / it->path().lexically_relative(from);
            const fs::file_status st = it->symlink_status(ec);
            if (ec)
                break;
            if (fs::is_directory(st)) {
                fs::create_directories(target, ec);
            } else if (fs::is_regular_file(st)) {
                fs::create_directories(target.parent_path(), ec);
                if (!ec)
                    fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing, ec);
                if (!ec)
                    fs::permissions(target, fs::perms::owner_write, fs::perm_options::add, ec);
            } else {
                error = std::format("error: cannot copy {}", it->path().string());
                return false;
            }
            if (ec) {
                error = std::format("error: cannot copy {}: {}", it->path().string(), ec.message());
                return false;
            }
        }
        if (ec) {
            error = std::format("error: cannot copy {}: {}", from.string(), ec.message());
            return false;
        }
        return true;
    }

} // namespace

LocateResult locate_package_file(const std::string& spec, const std::string& base_dir) {
    LocateResult result;
    if (spec.empty() || spec.front() == '/' || spec.starts_with("./") || spec.starts_with("../") ||
        spec == "std" || spec.starts_with("std/"))
        return result;
    const std::size_t slash = spec.find('/');
    const std::string name = slash == std::string::npos ? spec : spec.substr(0, slash);
    const std::string rest = slash == std::string::npos ? std::string{} : spec.substr(slash + 1);
    if (name.empty() || rest == ".." || rest.starts_with("../") ||
        rest.find("/../") != std::string::npos || rest.starts_with("/"))
        return result;
    const fs::path project = project_of(base_dir);
    if (project.empty())
        return result;
    std::vector<Pin> lock_pins;
    std::vector<Pin> vendor_pins;
    if (!load_pins(project / "aura.lock", lock_pins, result.error)) {
        result.kind = LocateKind::Refuse;
        return result;
    }
    if (!load_pins(project / "vendor" / "MANIFEST", vendor_pins, result.error)) {
        result.kind = LocateKind::Refuse;
        return result;
    }
    const Pin* lock_pin = find_pin(lock_pins, name);
    const Pin* vendor_pin = find_pin(vendor_pins, name);
    if (lock_pin == nullptr && vendor_pin == nullptr) {
        // Issue #5823: inside a package's own tree, "<its name>/mod" is
        // mod.aura at the package root -- the same rule a consumer gets
        // through aura.lock, so a module resolves one way wherever it runs.
        if (aura::compiler::pkgcap::declared_package_name(project.string()) == name) {
            result.kind = LocateKind::Found;
            result.path = (project / (rest.empty() ? name : rest)).string();
        }
        return result;
    }
    const Pin& chosen = vendor_pin != nullptr ? *vendor_pin : *lock_pin;
    fs::path root;
    if (!ensure_pin(project, chosen, lock_pin, root, result.error)) {
        result.kind = LocateKind::Refuse;
        return result;
    }
    result.kind = LocateKind::Found;
    result.path = (root / (rest.empty() ? name : rest)).string();
    return result;
}

namespace {

    bool read_lock_pins(const fs::path& project, std::vector<Pin>& pins, std::string& error) {
        const fs::path lock_path = project / "aura.lock";
        std::error_code ec;
        if (!fs::is_regular_file(lock_path, ec)) {
            error = "error: aura.lock is missing; run aura run, aura test, or aura add first";
            return false;
        }
        std::string text;
        return read_binary(lock_path, text, error) && parse_pins(text, pins, error);
    }

    PinReport report_of(const Pin& pin) {
        PinReport row;
        row.name = pin.name;
        row.version = pin.version;
        row.source = pin.source;
        return row;
    }

} // namespace

bool fetch_project(const fs::path& project, std::vector<PinReport>& rows, std::string& error) {
    std::vector<Pin> pins;
    if (!read_lock_pins(project, pins, error))
        return false;
    for (const Pin& pin : pins) {
        PinReport row = report_of(pin);
        fs::path root;
        row.ok = ensure_pin(project, pin, &pin, root, row.error);
        row.where = root.string();
        rows.push_back(row);
        if (!row.ok) {
            error = row.error;
            return false;
        }
    }
    return true;
}

bool verify_project(const fs::path& project, std::vector<PinReport>& rows, std::string& error) {
    std::vector<Pin> pins;
    if (!read_lock_pins(project, pins, error))
        return false;
    std::vector<Pin> vendor_pins;
    if (!load_pins(project / "vendor" / "MANIFEST", vendor_pins, error))
        return false;
    bool all_ok = true;
    for (const Pin& pin : pins) {
        PinReport row = report_of(pin);
        std::error_code ec;
        const fs::path vendor_dir = project / "vendor" / pin.name;
        if (pin.source.starts_with("path+")) {
            const fs::path dir = project / pin.source.substr(5);
            row.where = dir.string();
            row.ok = tree_matches(dir, pin, row.error);
        } else if (fs::is_directory(vendor_dir, ec)) {
            const Pin* recorded = find_pin(vendor_pins, pin.name);
            fs::path root;
            row.where = vendor_dir.string();
            row.ok = use_vendor_pin(project, recorded != nullptr ? *recorded : pin, &pin, root,
                                    row.error);
            if (!row.ok && row.error.empty())
                row.error = std::format("error: vendor \"{}\" is not usable", pin.name);
        } else {
            const fs::path cached = cache_path(pin, row.error);
            if (cached.empty()) {
                row.ok = false;
            } else if (!fs::is_directory(cached, ec)) {
                row.where = cached.string();
                row.error = std::format(
                    "error: \"{}\" {} is not in the vendor directory or the cache; run aura fetch",
                    pin.name, pin.version);
            } else {
                row.where = cached.string();
                row.ok = tree_matches(cached, pin, row.error) &&
                         verify_native_file(project, pin, native_dir_for(cached), true, row.error);
            }
        }
        all_ok = all_ok && row.ok;
        rows.push_back(std::move(row));
    }
    if (!all_ok)
        error = "error: aura verify found a package that does not match aura.lock";
    return all_ok;
}

bool project_tool_needs(const fs::path& project, std::vector<ToolNeed>& needs, std::string& error) {
    std::vector<Pin> pins;
    if (!read_lock_pins(project, pins, error))
        return false;
    auto need = [&](std::string_view tool, const Pin& pin, std::string why, bool fallback) {
        needs.push_back(ToolNeed{std::string(tool), pin.name, std::move(why), fallback});
    };
    auto archive_tools = [&](const Pin& pin, const std::string& name, bool fallback) {
        need("tar", pin, "unpack source tarball " + name, fallback);
        if (name.ends_with(".tar.zst") || name.ends_with(".tzst"))
            need("zstd", pin, "tar --zstd for " + name, fallback);
    };
    for (const Pin& pin : pins) {
        std::error_code ec;
        if (pin.source.starts_with("path+"))
            continue;
        bool present = false;
        bool local_build = false;
        Native native;
        if (!effective_native(project, pin, present, local_build, native, error))
            return false;
        if (present)
            need("libzstd", pin, "unpack the native artifact (.tar.zst)", false);
        if (fs::is_directory(project / "vendor" / pin.name, ec))
            continue;
        std::string ignored;
        const fs::path cached = cache_path(pin, ignored);
        if (!cached.empty() && fs::is_directory(cached, ec)) {
            continue;
        }
        if (present && !local_build) {
            fs::path local;
            if (!as_local(rewrite_url(native.url), local))
                need("curl", pin, "download native artifact " + native.url, false);
        }
        std::string remote = pin.source;
        if (remote.starts_with("git+"))
            remote.erase(0, 4);
        remote = rewrite_url(remote);
        fs::path local;
        if (as_local(remote, local)) {
            if (fs::is_directory(local, ec) && is_git_repo(local))
                need("git", pin, "clone " + remote, false);
            else if (fs::is_regular_file(local, ec))
                archive_tools(pin, local.filename().string(), false);
            continue;
        }
        need("git", pin, "clone " + remote, false);
        if (remote.starts_with("https://") || remote.starts_with("http://")) {
            need("curl", pin, "download the tag archive when git cannot fetch", true);
            archive_tools(pin, "v" + pin.version + ".tar.gz", true);
        }
    }
    return true;
}

bool vendor_project(const fs::path& project, bool offline, std::string& error) {
    if (offline)
        ::setenv("AURA_PKG_OFFLINE", "1", 1);
    std::vector<Pin> pins;
    const fs::path lock_path = project / "aura.lock";
    std::error_code ec;
    if (!fs::is_regular_file(lock_path, ec)) {
        error = "error: aura.lock is required by aura vendor";
        return false;
    }
    std::string text;
    if (!read_binary(lock_path, text, error) || !parse_pins(text, pins, error))
        return false;
    const fs::path vendor = project / "vendor";
    fs::create_directories(vendor, ec);
    if (ec) {
        error = std::format("error: cannot create {}", vendor.string());
        return false;
    }
    std::vector<Pin> recorded;
    recorded.reserve(pins.size());
    for (const Pin& pin : pins) {
        fs::path root;
        if (!ensure_pin(project, pin, &pin, root, error))
            return false;
        const fs::path dest = vendor / pin.name;
        const fs::path canon_root = fs::weakly_canonical(root, ec);
        const fs::path canon_dest = fs::weakly_canonical(dest, ec);
        if (canon_root != canon_dest) {
            grant_owner_write(dest);
            fs::remove_all(dest, ec);
            if (ec || !copy_entries(root, dest, error)) {
                if (error.empty())
                    error = std::format("error: cannot vendor \"{}\"", pin.name);
                return false;
            }
        }
        Pin copy = pin;
        copy.natives.clear();
        bool present = false;
        bool local_build = false;
        Native native;
        if (!effective_native(project, pin, present, local_build, native, error))
            return false;
        if (present) {
            const fs::path src = native_dir_for(root) / native.target;
            const fs::path native_dest = vendor / (pin.name + ".native") / native.target;
            if (fs::is_regular_file(src, ec)) {
                fs::create_directories(native_dest.parent_path(), ec);
                fs::copy_file(src, native_dest, fs::copy_options::overwrite_existing, ec);
                if (ec) {
                    error =
                        std::format("error: cannot vendor native artifact for \"{}\"", pin.name);
                    return false;
                }
                const fs::path src_dir(src.string() + ".d");
                const fs::path dest_dir(native_dest.string() + ".d");
                if (fs::is_directory(src_dir, ec)) {
                    grant_owner_write(dest_dir);
                    fs::remove_all(dest_dir, ec);
                    ec.clear();
                    if (!copy_entries(src_dir, dest_dir, error)) {
                        if (error.empty()) {
                            error = std::format("error: cannot vendor native artifact for \"{}\"",
                                                pin.name);
                        }
                        return false;
                    }
                }
                copy.natives.push_back(std::move(native));
            }
        }
        recorded.push_back(std::move(copy));
    }
    const fs::path manifest = vendor / "MANIFEST";
    const std::string body = manifest_text(recorded, vendor);
    for (int attempt = 0; attempt < 8; ++attempt) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const fs::path tmp =
            vendor / std::format("MANIFEST.tmp-{}-{}", static_cast<long long>(::getpid()),
                                 static_cast<long long>(stamp) + attempt);
        const int out_fd =
            open_with_mode(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (out_fd < 0) {
            if (errno == EEXIST)
                continue;
            error = "error: cannot write vendor/MANIFEST";
            return false;
        }
        std::string_view rest(body);
        bool wrote = true;
        while (!rest.empty()) {
            const ssize_t written = ::write(out_fd, rest.data(), rest.size());
            if (written < 0) {
                if (errno == EINTR)
                    continue;
                wrote = false;
                break;
            }
            rest.remove_prefix(static_cast<std::size_t>(written));
        }
        if (wrote && ::close(out_fd) != 0)
            wrote = false;
        else if (!wrote)
            ::close(out_fd);
        if (!wrote) {
            fs::remove(tmp, ec);
            error = "error: cannot write vendor/MANIFEST";
            return false;
        }
        fs::rename(tmp, manifest, ec);
        if (ec) {
            fs::remove(tmp, ec);
            error = "error: cannot replace vendor/MANIFEST";
            return false;
        }
        return true;
    }
    error = "error: cannot write vendor/MANIFEST";
    return false;
}

bool call_locked_native(const fs::path& project, std::string_view package, std::string_view symbol,
                        int& value, std::string& error) {
    std::vector<Pin> pins;
    if (!load_pins(project / "aura.lock", pins, error))
        return false;
    const std::string name(package);
    const Pin* pin = find_pin(pins, name);
    if (pin == nullptr) {
        error = std::format("error: package \"{}\" is not locked", name);
        return false;
    }
    fs::path root;
    if (!ensure_pin(project, *pin, pin, root, error))
        return false;
    bool present = false;
    bool local_build = false;
    Native native;
    if (!effective_native(project, *pin, present, local_build, native, error))
        return false;
    if (!present) {
        error = std::format("error: native artifact for \"{}\" is missing", name);
        return false;
    }
    const fs::path object =
        native_dir_for(root) / (native.target + ".d") / native_object_name(name);
    return call_native_object(object, name, symbol, value, error);
}

} // namespace aura::pkg
