// package_fetch_guard.hh — Issue #5816: how packages are fetched.
//
// Tree hashes and commit pins check *what* was fetched. This header guards
// *how*: which remotes may reach git/curl at all, a total timeout on every
// child process, size and file-count ceilings, a listing pre-check before a
// source tarball is extracted, and private temp files. package_roots.cpp
// (fetch), package_index.cpp (index git) and package_native.cpp (artifact
// members) share it.
#ifndef AURA_COMPILER_PACKAGE_FETCH_GUARD_HH
#define AURA_COMPILER_PACKAGE_FETCH_GUARD_HH

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace aura::pkg::guard {

// Limits, each overridable by environment (documented in docs/pkg/guide.md):
//   AURA_PKG_TIMEOUT      seconds per child process      (default 120)
//   AURA_PKG_MAX_BYTES    bytes per download / package   (default 256 MiB)
//   AURA_PKG_MAX_FILES    files per package              (default 20000)
//   AURA_PKG_ALLOW_INSECURE=1  allow git:// and http:// sources
struct Limits {
    std::uint64_t timeout_seconds = 120;
    std::uint64_t max_bytes = 256ULL * 1024ULL * 1024ULL;
    std::uint64_t max_files = 20000;
    bool allow_insecure = false;
};
[[nodiscard]] Limits limits() noexcept;

// A git remote that may be handed to git: https://, ssh://, git@host:path,
// file://, or an absolute local path; git:// and http:// only with
// AURA_PKG_ALLOW_INSECURE=1. Never a leading '-' (option injection).
[[nodiscard]] bool remote_allowed(std::string_view url, std::string& error);

// GIT_ALLOW_PROTOCOL value matching remote_allowed.
[[nodiscard]] std::string git_allow_protocol();

// One archive member name: relative, no '..' component, no backslash, at
// most max_len bytes. Native artifacts pass the ustar limit (100).
[[nodiscard]] bool safe_member_name(std::string_view name, std::size_t max_len = 4096);

// Pre-check of `LC_ALL=C tar -tvf` output (GNU or bsdtar): only regular
// files and directories, safe names, entry count and total size within the
// limits. Rejects before anything is written.
[[nodiscard]] bool check_tar_listing(std::string_view listing, const Limits& lim,
                                     std::string& error);

// Total size and regular-file count of an extracted / cloned tree.
[[nodiscard]] bool check_tree_size(const std::string& root, const Limits& lim, std::string& error);

// Issue #5818: every external program the package manager runs. A call
// site names its Tool, so a new program cannot be run without a row here,
// in tool_program/tool_purpose, and in the "External tools" table of
// docs/pkg/guide.md (checked by tests/python/process/test_pkg_doctor.py).
enum class Tool : std::uint8_t { Git, Curl, Tar, Zstd, Gh };
[[nodiscard]] std::string_view tool_program(Tool tool) noexcept;
[[nodiscard]] std::string_view tool_purpose(Tool tool) noexcept;

// Absolute path of `program` on PATH (empty when absent).
[[nodiscard]] std::string find_on_path(std::string_view program);

enum class RunStatus : std::uint8_t { Ok, Failed, TimedOut, Missing };

// A fresh 0700 directory under the temp dir (mkdtemp: unpredictable name,
// nothing pre-placed can stand in for it). The caller removes it.
[[nodiscard]] bool make_private_dir(std::filesystem::path& dir, std::string& error);

// Create `path` with mode 0600 (O_EXCL | O_NOFOLLOW) and write `content`.
// Used for request headers that carry a credential: curl reads them with
// `-H @file`, so the secret is never on a command line.
[[nodiscard]] bool write_private_file(const std::filesystem::path& path, std::string_view content,
                                      std::string& error);

// Run `tool` with `args` (without the program name) and capture
// stdout/stderr in a private 0700 temp dir (O_EXCL | O_NOFOLLOW). The
// child gets its own process group; past the timeout the whole group is
// killed (SIGKILL). A program that cannot be executed is reported by
// name with a pointer to `aura pkg doctor`, never as a generic failure.
[[nodiscard]] RunStatus run_tool(Tool tool, const std::vector<std::string>& args,
                                 std::string* output, std::string& error);

} // namespace aura::pkg::guard

#endif // AURA_COMPILER_PACKAGE_FETCH_GUARD_HH
