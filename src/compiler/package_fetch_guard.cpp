// package_fetch_guard.cpp — Issue #5816: see package_fetch_guard.hh.

#include "compiler/package_fetch_guard.hh"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <system_error>
#include <thread>

namespace aura::pkg::guard {
namespace {

namespace fs = std::filesystem;

std::uint64_t env_u64(const char* name, std::uint64_t fallback) noexcept {
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0')
        return fallback;
    std::uint64_t value = 0;
    const std::string_view text(raw);
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0)
        return fallback;
    return value;
}

std::string trim(std::string_view text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.remove_suffix(1);
    while (!text.empty() && (text.front() == '\n' || text.front() == ' '))
        text.remove_prefix(1);
    return std::string(text);
}

void slurp(const fs::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Split one listing line into whitespace-separated fields; the name is
// everything after `fields_before_name` fields (names may hold spaces).
bool split_listing(std::string_view line, std::size_t fields_before_name,
                   std::vector<std::string_view>& fields, std::string_view& name) {
    fields.clear();
    std::size_t pos = 0;
    while (fields.size() < fields_before_name) {
        while (pos < line.size() && line[pos] == ' ')
            ++pos;
        const std::size_t start = pos;
        while (pos < line.size() && line[pos] != ' ')
            ++pos;
        if (start == pos)
            return false;
        fields.push_back(line.substr(start, pos - start));
    }
    if (pos >= line.size() || line[pos] != ' ')
        return false;
    name = line.substr(pos + 1);
    return !name.empty();
}

} // namespace

Limits limits() noexcept {
    Limits lim;
    lim.timeout_seconds = env_u64("AURA_PKG_TIMEOUT", lim.timeout_seconds);
    lim.max_bytes = env_u64("AURA_PKG_MAX_BYTES", lim.max_bytes);
    lim.max_files = env_u64("AURA_PKG_MAX_FILES", lim.max_files);
    const char* insecure = std::getenv("AURA_PKG_ALLOW_INSECURE");
    lim.allow_insecure = insecure != nullptr && std::string_view(insecure) == "1";
    return lim;
}

bool remote_allowed(std::string_view url, std::string& error) {
    if (url.empty()) {
        error = "error: empty git url";
        return false;
    }
    if (url.front() == '-') {
        error = std::format("error: git url \"{}\" starts with '-' (refused: it would be read "
                            "as a git option)",
                            url);
        return false;
    }
    if (url.find_first_of(" \t\r\n") != std::string_view::npos) {
        error = std::format("error: git url \"{}\" contains whitespace", url);
        return false;
    }
    if (url.starts_with("https://") || url.starts_with("ssh://") || url.starts_with("file://") ||
        url.front() == '/')
        return true;
    if (url.starts_with("git@") && url.find(':') != std::string_view::npos)
        return true;
    if (url.starts_with("git://") || url.starts_with("http://")) {
        if (limits().allow_insecure)
            return true;
        error = std::format("error: git url \"{}\" uses an unencrypted protocol; use https:// "
                            "or ssh://, or set AURA_PKG_ALLOW_INSECURE=1 to allow git:// and "
                            "http:// sources",
                            url);
        return false;
    }
    error = std::format("error: git url \"{}\" has an unsupported protocol (allowed: https://, "
                        "ssh://, git@host:path, file://, absolute path)",
                        url);
    return false;
}

std::string git_allow_protocol() {
    return limits().allow_insecure ? "https:ssh:file:git:http" : "https:ssh:file";
}

bool safe_member_name(std::string_view name, std::size_t max_len) {
    if (name.empty() || name.size() > max_len || name.front() == '/' ||
        name.find('\\') != std::string_view::npos || name.find('\0') != std::string_view::npos)
        return false;
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t slash = name.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? name.size() : slash;
        if (name.substr(start, end - start) == "..")
            return false;
        if (slash == std::string_view::npos)
            break;
        start = slash + 1;
    }
    return true;
}

bool check_tar_listing(std::string_view listing, const Limits& lim, std::string& error) {
    std::uint64_t entries = 0;
    std::uint64_t total = 0;
    std::vector<std::string_view> fields;
    std::size_t pos = 0;
    while (pos < listing.size()) {
        std::size_t eol = listing.find('\n', pos);
        if (eol == std::string_view::npos)
            eol = listing.size();
        std::string_view line = listing.substr(pos, eol - pos);
        pos = eol + 1;
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (line.empty())
            continue;
        // GNU tar (LC_ALL=C): MODE OWNER/GROUP SIZE DATE TIME NAME
        std::string_view name;
        if (!split_listing(line, 5, fields, name) || fields[0].size() < 10) {
            error = std::format("error: source archive: unrecognized tar listing line \"{}\"",
                                line.substr(0, 120));
            return false;
        }
        const char type = fields[0].front();
        if (type != '-' && type != 'd') {
            const char* what = type == 'l'   ? "symbolic link"
                               : type == 'h' ? "hard link"
                                             : "special file";
            error = std::format("error: source archive: {} \"{}\" refused (only regular files "
                                "and directories)",
                                what, name.substr(0, 200));
            return false;
        }
        std::string_view member = name;
        while (member.starts_with("./"))
            member.remove_prefix(2);
        if (member.empty() && type == 'd')
            continue;
        if (!safe_member_name(member)) {
            error = std::format("error: source archive: unsafe member name \"{}\" (absolute or "
                                "'..')",
                                name.substr(0, 200));
            return false;
        }
        std::uint64_t size = 0;
        const auto size_text = fields[2];
        const auto [ptr, ec] =
            std::from_chars(size_text.data(), size_text.data() + size_text.size(), size);
        if (ec != std::errc{} || ptr != size_text.data() + size_text.size()) {
            error = std::format("error: source archive: bad size in listing line \"{}\"",
                                line.substr(0, 120));
            return false;
        }
        ++entries;
        total += size;
        if (entries > lim.max_files) {
            error = std::format("error: source archive has more than {} entries; set "
                                "AURA_PKG_MAX_FILES to raise the limit",
                                lim.max_files);
            return false;
        }
        if (total > lim.max_bytes) {
            error = std::format("error: source archive unpacks to more than {} bytes; set "
                                "AURA_PKG_MAX_BYTES to raise the limit",
                                lim.max_bytes);
            return false;
        }
    }
    return true;
}

bool check_tree_size(const std::string& root, const Limits& lim, std::string& error) {
    std::error_code ec;
    std::uint64_t files = 0;
    std::uint64_t total = 0;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::none, ec), end;
         !ec && it != end; it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec)
            break;
        if (!fs::is_regular_file(status))
            continue;
        ++files;
        total += it->file_size(ec);
        if (ec)
            break;
        if (files > lim.max_files) {
            error = std::format("error: package has more than {} files; set AURA_PKG_MAX_FILES "
                                "to raise the limit",
                                lim.max_files);
            return false;
        }
        if (total > lim.max_bytes) {
            error = std::format("error: package is larger than {} bytes; set AURA_PKG_MAX_BYTES "
                                "to raise the limit",
                                lim.max_bytes);
            return false;
        }
    }
    if (ec) {
        error = std::format("error: cannot measure {}: {}", root, ec.message());
        return false;
    }
    return true;
}

bool run_command(const std::vector<std::string>& args, std::string* output, std::string& error,
                 bool* timed_out_out) {
    if (args.empty()) {
        error = "error: empty command";
        return false;
    }
    const Limits lim = limits();
    // Private capture directory: mkdtemp is 0700 and unpredictable, the files
    // are created O_EXCL | O_NOFOLLOW inside it, so nothing pre-placed in a
    // shared /tmp can redirect the writes.
    std::error_code ec;
    std::string templ = (fs::temp_directory_path(ec) / "aura-pkg-XXXXXX").string();
    if (ec || ::mkdtemp(templ.data()) == nullptr) {
        error = "error: cannot create a private temp directory";
        return false;
    }
    const fs::path dir(templ);
    const fs::path out_path = dir / "out";
    const fs::path err_path = dir / "err";
    const int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    const int out_fd = ::open(out_path.c_str(), flags, 0600);
    const int err_fd = out_fd < 0 ? -1 : ::open(err_path.c_str(), flags, 0600);
    auto cleanup = [&] { fs::remove_all(dir, ec); };
    if (out_fd < 0 || err_fd < 0) {
        if (out_fd >= 0)
            ::close(out_fd);
        cleanup();
        error = "error: cannot create capture files";
        return false;
    }
    std::vector<std::string> owned = args;
    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (std::string& arg : owned)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    const std::string allow = git_allow_protocol();
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_fd);
        ::close(err_fd);
        cleanup();
        error = "error: cannot fork";
        return false;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::setenv("GIT_TERMINAL_PROMPT", "0", 1);
        ::setenv("GIT_CONNECT_TIMEOUT", "5", 1);
        ::setenv("GIT_ALLOW_PROTOCOL", allow.c_str(), 1);
        ::setenv("LC_ALL", "C", 1);
        ::dup2(out_fd, STDOUT_FILENO);
        ::dup2(err_fd, STDERR_FILENO);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    ::close(out_fd);
    ::close(err_fd);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(lim.timeout_seconds);
    int status = 0;
    bool timed_out = false;
    while (true) {
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid)
            break;
        if (done < 0 && errno != EINTR) {
            cleanup();
            error = "error: wait failed";
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            ::kill(-pid, SIGTERM);
            const auto grace = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (::waitpid(pid, &status, WNOHANG) == 0 &&
                   std::chrono::steady_clock::now() < grace)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            ::kill(-pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::string stdout_text;
    std::string stderr_text;
    slurp(out_path, stdout_text);
    slurp(err_path, stderr_text);
    cleanup();
    if (timed_out_out != nullptr)
        *timed_out_out = timed_out;
    if (timed_out) {
        error = std::format("error: {} timed out after {}s; set AURA_PKG_TIMEOUT=<seconds> to "
                            "change the limit",
                            args[0], lim.timeout_seconds);
        return false;
    }
    if (output != nullptr)
        *output = stdout_text;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return true;
    std::string detail = trim(stderr_text);
    if (detail.size() > 240)
        detail.resize(240);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
        error = std::format("error: {} is not installed", args[0]);
    else if (detail.empty())
        error = std::format("error: {} failed", args[0]);
    else
        error = std::format("error: {} failed: {}", args[0], detail);
    return false;
}

} // namespace aura::pkg::guard
