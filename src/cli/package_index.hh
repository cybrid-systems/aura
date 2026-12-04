// package_index.hh — sparse package index (#5697).
//
// A local directory is the index (a checkout or a mirror). This step does
// not open a network connection. Layout and the signing payload are
// docs/pkg/index.md. Git dependencies do not read the index.
#ifndef AURA_CLI_PACKAGE_INDEX_HH
#define AURA_CLI_PACKAGE_INDEX_HH

#include "cli/package_manifest.hh"

#include <filesystem>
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

// Read every package file under root. Yanked lines are omitted. config.json
// is checked when it is present and is not a package file.
[[nodiscard]] bool load_package_index(const std::filesystem::path& root,
                                      std::vector<IndexRelease>& out, std::string& error);

// One index line for the package at project (tag vX.Y.Z on a clean tree).
// When write is true, append it under index_root at the sparse path. The same
// commit and tree is a no-op. A different body for that version is an error.
// signature is empty, or an ed25519 hex string already computed by the caller.
[[nodiscard]] bool publish_index_line(const std::filesystem::path& project,
                                      const std::filesystem::path& index_root, bool write,
                                      std::string_view signature, std::string& line,
                                      std::string& error);

} // namespace aura::cli

#endif // AURA_CLI_PACKAGE_INDEX_HH
