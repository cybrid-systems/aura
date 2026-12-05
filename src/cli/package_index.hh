// package_index.hh — sparse package index (#5697, #5811).
//
// A local directory is read in place. An http(s) URL, or no AURA_PKG_INDEX,
// is the remote index (default kDefaultIndexUrl) cached under
// ~/.aura/index/<sha256>/. aura run and aura test never fetch; aura add,
// update, fetch, and `aura index update` do. Layout: docs/pkg/index.md.
#ifndef AURA_CLI_PACKAGE_INDEX_HH
#define AURA_CLI_PACKAGE_INDEX_HH

#include "cli/package_manifest.hh"

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace aura::cli {

struct IndexNative {
    std::string target;
    std::string url;
    std::string sha256;
    std::string sig;
    std::string key;
};

struct IndexDep {
    std::string name;
    std::string req;
    VersionConstraint version;
    bool optional = false;
};

struct IndexRelease {
    std::string name;
    std::string version;
    int major = 0;
    int minor = 0;
    int patch = 0;
    std::string git;
    std::string commit;
    std::string tree;
    std::vector<std::string> capabilities;
    std::vector<IndexNative> natives;
    std::vector<IndexDep> deps;
    bool yanked = false;
};

// Read every package file under root. Yanked lines are omitted unless
// include_yanked is set. config.json is checked when it is present and is not
// a package file. Resolution uses the default and never selects a yanked line.
[[nodiscard]] bool load_package_index(const std::filesystem::path& root,
                                      std::vector<IndexRelease>& out, std::string& error,
                                      bool include_yanked = false);

// One index line for the package at project (tag vX.Y.Z on a clean tree).
// When write is true, append it under index_root at the sparse path. The same
// commit and tree is a no-op. A different body for that version is an error.
// signature is empty, or an ed25519 hex string already computed by the caller.
[[nodiscard]] bool publish_index_line(const std::filesystem::path& project,
                                      const std::filesystem::path& index_root, bool write,
                                      std::string_view signature, std::string& line,
                                      std::string& error);

inline constexpr std::string_view kDefaultIndexUrl = "https://github.com/cybrid-systems/aura-index";

struct IndexFileState {
    std::string path;
    std::string status; // fetched, not-modified, cached
};

struct IndexUpdate {
    std::string source;
    std::string cache;
    std::vector<IndexFileState> files;
};

// Directory load_package_index should read. No network. present is false when
// a remote source has no cached config.json yet.
[[nodiscard]] bool package_index_root(std::filesystem::path& root, bool& present,
                                      std::string& error);

// Install config.json `packages` when that field is present. A missing file
// leaves the compiled allowlist. A malformed file is an error.
[[nodiscard]] bool apply_index_official_names(const std::filesystem::path& root,
                                              std::string& error);

// Cache config.json and each named package file. A local directory is not
// copied. fetch_config forces config.json (aura index update, and any call
// that must notice a key change). Offline reads the cache only.
[[nodiscard]] bool sync_package_index(std::span<const std::string> packages, bool accept_keys,
                                      bool fetch_config, IndexUpdate& report, std::string& error);

// aura index update [--json] [--accept-keys] [--offline]. No project required.
[[nodiscard]] int run_index_command(int argc, char** argv);

} // namespace aura::cli

#endif // AURA_CLI_PACKAGE_INDEX_HH
