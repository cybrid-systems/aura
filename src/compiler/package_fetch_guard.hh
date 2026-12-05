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

// Run a child with stdout/stderr captured in a private 0700 temp dir
// (O_EXCL | O_NOFOLLOW). The child gets its own process group; past
// lim.timeout_seconds the group gets SIGTERM, then SIGKILL, and the call
// fails with the timeout and how to change it (*timed_out set when given).
[[nodiscard]] bool run_command(const std::vector<std::string>& args, std::string* output,
                               std::string& error, bool* timed_out = nullptr);

} // namespace aura::pkg::guard

#endif // AURA_COMPILER_PACKAGE_FETCH_GUARD_HH
