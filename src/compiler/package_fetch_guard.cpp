// package_fetch_guard.cpp — Issue #5816: see package_fetch_guard.hh.

#include "compiler/package_fetch_guard.hh"

#include <fcntl.h>
#include <signal.h> // NOLINT(modernize-deprecated-headers): POSIX kill(), not <csignal>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace aura::pkg::guard {
namespace {

    namespace fs = std::filesystem;

    std::uint64_t env_u64(const char* name, std::uint64_t fallback) noexcept {
        const char* raw = std::getenv(name);
        if (raw == nullptr || *raw == '\0')
            return fallback;
        std::uint64_t value = 0;
        const std::string_view text(raw);
        const char* const last = std::to_address(text.end());
        const auto [ptr, ec] = std::from_chars(std::to_address(text.begin()), last, value);
        if (ec != std::errc{} || ptr != last || value == 0)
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
        std::ifstream file(path, std::ios::binary);
        out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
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
        const char* const last = std::to_address(size_text.end());
        const auto [ptr, ec] = std::from_chars(std::to_address(size_text.begin()), last, size);
        if (ec != std::errc{} || ptr != last) {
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
    std::error_code err_code;
    std::uint64_t files = 0;
    std::uint64_t total = 0;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::none, err_code), end;
         !err_code && it != end; it.increment(err_code)) {
        const auto status = it->symlink_status(err_code);
        if (err_code)
            break;
        if (!fs::is_regular_file(status))
            continue;
        ++files;
        total += it->file_size(err_code);
        if (err_code)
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
    if (err_code) {
        error = std::format("error: cannot measure {}: {}", root, err_code.message());
        return false;
    }
    return true;
}

std::string_view tool_program(Tool tool) noexcept {
    switch (tool) {
        case Tool::Git:
            return "git";
        case Tool::Curl:
            return "curl";
        case Tool::Tar:
            return "tar";
        case Tool::Zstd:
            return "zstd";
        case Tool::Gh:
            return "gh";
    }
    return "?";
}

std::string_view tool_purpose(Tool tool) noexcept {
    switch (tool) {
        case Tool::Git:
            return "clone git sources; aura publish reads the project checkout";
        case Tool::Curl:
            return "download https archives and native artifacts; aura publish calls the "
                   "GitHub API";
        case Tool::Tar:
            return "list and unpack source tarballs";
        case Tool::Zstd:
            return "tar --zstd for .tar.zst source tarballs";
        case Tool::Gh:
            return "aura publish reads `gh auth token` when GITHUB_TOKEN is unset";
    }
    return "";
}

std::string find_on_path(std::string_view program) {
    if (program.find('/') != std::string_view::npos)
        return ::access(std::string(program).c_str(), X_OK) == 0 ? std::string(program) : "";
    const char* raw = std::getenv("PATH");
    const std::string_view path = raw != nullptr ? raw : "/usr/bin:/bin";
    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t colon = path.find(':', start);
        if (colon == std::string_view::npos)
            colon = path.size();
        std::string dir(path.substr(start, colon - start));
        if (dir.empty())
            dir = ".";
        const std::string candidate = dir + "/" + std::string(program);
        struct stat info{};
        if (::stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            ::access(candidate.c_str(), X_OK) == 0)
            return candidate;
        start = colon + 1;
    }
    return {};
}

namespace {

    std::string missing_message(std::string_view program, int err) {
        if (err == ENOENT)
            return std::format("error: required program `{}` not found on PATH; run `aura pkg "
                               "doctor` to see which tools this project needs",
                               program);
        return std::format("error: required program `{}` cannot be run ({}); run `aura pkg doctor`",
                           program, std::generic_category().message(err));
    }

} // namespace

bool make_private_dir(fs::path& dir, std::string& error) {
    std::error_code err_code;
    std::string templ = (fs::temp_directory_path(err_code) / "aura-pkg-XXXXXX").string();
    // mkdtemp is POSIX, declared by <cstdlib>.
    // NOLINTNEXTLINE(misc-include-cleaner)
    if (err_code || ::mkdtemp(templ.data()) == nullptr) {
        error = "error: cannot create a private temp directory";
        return false;
    }
    dir = templ;
    return true;
}

bool write_private_file(const fs::path& path, std::string_view content, std::string& error) {
    const int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const int fdesc = ::open(path.c_str(), flags, 0600);
    if (fdesc < 0) {
        error = "error: cannot create a private temp file";
        return false;
    }
    std::string_view rest = content;
    while (!rest.empty()) {
        const ssize_t written = ::write(fdesc, rest.data(), rest.size());
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0) {
            ::close(fdesc);
            error = "error: cannot write a private temp file";
            return false;
        }
        rest.remove_prefix(static_cast<std::size_t>(written));
    }
    if (::close(fdesc) != 0) {
        error = "error: cannot write a private temp file";
        return false;
    }
    return true;
}

RunStatus run_tool(Tool tool, const std::vector<std::string>& args, std::string* output,
                   std::string& error) {
    const std::string program(tool_program(tool));
    const Limits lim = limits();
    // Private capture directory: the files are created O_EXCL | O_NOFOLLOW
    // inside it, so nothing pre-placed in a shared /tmp can redirect the writes.
    fs::path dir;
    if (!make_private_dir(dir, error))
        return RunStatus::Failed;
    std::error_code err_code;
    const fs::path out_path = dir / "out";
    const fs::path err_path = dir / "err";
    const auto cleanup = [&] { fs::remove_all(dir, err_code); };
    const int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    // open(2) takes the mode through its C variadic tail.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const int out_fd = ::open(out_path.c_str(), flags, 0600);
    int err_fd = -1;
    if (out_fd >= 0)
        err_fd = ::open(err_path.c_str(), flags, 0600); // NOLINT(cppcoreguidelines-pro-type-vararg)
    // exec-status pipe: closed by a successful exec (CLOEXEC); a failed exec
    // writes its errno, so "not installed" is never guessed from exit 127.
    std::array<int, 2> exec_pipe{-1, -1};
    if (out_fd < 0 || err_fd < 0 || ::pipe2(exec_pipe.data(), O_CLOEXEC) != 0) {
        for (const int fdesc : {out_fd, err_fd})
            if (fdesc >= 0)
                ::close(fdesc);
        cleanup();
        error = "error: cannot create capture files";
        return RunStatus::Failed;
    }
    std::vector<std::string> owned;
    owned.reserve(args.size() + 1);
    owned.push_back(program);
    owned.insert(owned.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (std::string& arg : owned)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    const std::string allow = git_allow_protocol();
    const pid_t pid = ::fork();
    if (pid < 0) {
        for (const int fdesc : {out_fd, err_fd, exec_pipe[0], exec_pipe[1]})
            ::close(fdesc);
        cleanup();
        error = "error: cannot fork";
        return RunStatus::Failed;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        // POSIX setenv, declared by <cstdlib>.
        // NOLINTBEGIN(misc-include-cleaner)
        ::setenv("GIT_TERMINAL_PROMPT", "0", 1);
        ::setenv("GIT_CONNECT_TIMEOUT", "5", 1);
        ::setenv("GIT_ALLOW_PROTOCOL", allow.c_str(), 1);
        ::setenv("LC_ALL", "C", 1);
        // NOLINTEND(misc-include-cleaner)
        ::dup2(out_fd, STDOUT_FILENO);
        ::dup2(err_fd, STDERR_FILENO);
        ::execvp(argv[0], argv.data());
        const int err = errno;
        // Nothing is left to report to if this write fails.
        [[maybe_unused]] const ssize_t sent = ::write(exec_pipe[1], &err, sizeof err);
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    for (const int fdesc : {out_fd, err_fd, exec_pipe[1]})
        ::close(fdesc);
    int exec_errno = 0;
    ssize_t got = 0;
    do {
        got = ::read(exec_pipe[0], &exec_errno, sizeof exec_errno);
    } while (got < 0 && errno == EINTR);
    ::close(exec_pipe[0]);
    const bool exec_failed = got == static_cast<ssize_t>(sizeof exec_errno);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(lim.timeout_seconds);
    int status = 0;
    bool timed_out = false;
    while (true) {
        // WNOHANG / WIFEXITED / WEXITSTATUS come from <sys/wait.h>.
        // NOLINTNEXTLINE(misc-include-cleaner)
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid)
            break;
        if (done < 0 && errno != EINTR) {
            cleanup();
            error = "error: wait failed";
            return RunStatus::Failed;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            // The fetch writes only into a throwaway directory the caller
            // removes, so the whole group is killed at once (no grace).
            ::kill(-pid, SIGKILL);
            (void)::waitpid(pid, &status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::string stdout_text;
    std::string stderr_text;
    slurp(out_path, stdout_text);
    slurp(err_path, stderr_text);
    cleanup();
    if (exec_failed) {
        error = missing_message(program, exec_errno);
        return RunStatus::Missing;
    }
    if (timed_out) {
        error = std::format("error: {} timed out after {}s; set AURA_PKG_TIMEOUT=<seconds> to "
                            "change the limit",
                            program, lim.timeout_seconds);
        return RunStatus::TimedOut;
    }
    if (output != nullptr)
        *output = stdout_text;
    // NOLINTNEXTLINE(misc-include-cleaner)
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return RunStatus::Ok;
    // GNU tar runs the zstd program for --zstd; name it, not tar.
    if (tool == Tool::Tar && stderr_text.find("zstd") != std::string::npos &&
        stderr_text.find("Cannot exec") != std::string::npos) {
        error = missing_message(tool_program(Tool::Zstd), ENOENT);
        return RunStatus::Missing;
    }
    std::string detail = trim(stderr_text);
    if (detail.size() > 240)
        detail.resize(240);
    error = detail.empty() ? std::format("error: {} failed", program)
                           : std::format("error: {} failed: {}", program, detail);
    return RunStatus::Failed;
}

} // namespace aura::pkg::guard
