// package_lock.hh — minimal version selection and aura.lock (#5695).
//
// The selection is a pure function of the manifest and the published tags in
// a local catalog (`AURA_PKG_CATALOG`). A local index directory, or a remote
// index already cached by `aura index update`, joins the same catalog.
// Git dependencies do not read the index. This step does not open a network
// connection; fetching a tag is a later change. `aura run` and `aura test`
// load aura.lock. A moved tag, or a source-tree or artifact hash that does
// not match, is an error that prints the expected and actual values. The
// lock is not rewritten to follow a moved tag.
//
// Each constraint contributes its lower bound. The selected tag is the
// lowest published tag that meets every lower bound and sits inside every
// upper bound. A newer published tag is not used merely because it exists.
// One package name has one major version.
//
// Catalog layout (version directories are exact X.Y.Z, no "v" prefix):
//   <name>/<X.Y.Z>/tree/aura.toml   published manifest (hashed with the tree)
//   <name>/<X.Y.Z>/COMMIT           40 hex digits
//   <name>/<X.Y.Z>/SOURCE           optional git+URL or index+name
//   <name>/<X.Y.Z>/SIGNER           optional; omitted from the lock when absent
//   <name>/<X.Y.Z>/native/<target>.url
//   <name>/<X.Y.Z>/native/<target>.bin     optional artifact bytes
//   <name>/<X.Y.Z>/native/<target>.sha256  optional published artifact hash
// When tree/ is absent, aura.toml beside COMMIT is the manifest and the
// version directory is hashed, excluding COMMIT, SOURCE, SIGNER, and native/.
//
// The tree hash is sha256 of a POSIX ustar archive: regular files only,
// paths sorted by raw byte order, mode 0755 when any execute bit is set and
// 0644 otherwise, mtime uid and gid zero, two trailing 512-byte zero blocks,
// and no 10 KiB record pad.
#ifndef AURA_CLI_PACKAGE_LOCK_HH
#define AURA_CLI_PACKAGE_LOCK_HH

#include "cli/package_manifest.hh"

#include <filesystem>
#include <string>
#include <vector>

namespace aura::cli {

enum class LockMode {
    Update, // write aura.lock when the resolved selection differs
    Locked, // fail when the lock is missing or disagrees; do not write
    Frozen, // do not write, and do not refresh from anywhere but the local catalog
};

enum class LockCheck { Ok, Fail };

[[nodiscard]] LockCheck check_project_lock(const std::filesystem::path& project, LockMode mode);

// The same check, returning the message instead of printing it (#5703).
// Issue #5843: when unresolved_remote is given it is set to true if the
// project has remote dependencies but no package index answered them, so
// aura.lock was left as it was (Update mode returns true in that case).
[[nodiscard]] bool run_project_lock(const std::filesystem::path& project, LockMode mode,
                                    std::string& error, bool* unresolved_remote = nullptr);

struct LockedVersion {
    std::string name;
    std::string version;
    std::string source;
};

// The packages aura.lock records, in lock order. A missing lock is empty.
[[nodiscard]] bool read_locked_versions(const std::filesystem::path& project,
                                        std::vector<LockedVersion>& out, std::string& error);

// The newest published version of dep (local catalog and index) inside its
// constraint, for `aura update`. Empty when nothing is published or dep has
// no version constraint. Yanked index lines are never candidates.
[[nodiscard]] bool newest_published(const Dependency& dep, std::string& version,
                                    std::string& error);

// A locked version whose index line is yanked. Empty when the index is absent.
struct YankHit {
    std::string name;
    std::string version;
};

// index_known is false when no local or cached index is on disk. This does
// not fetch. out is empty in that case, and the call still succeeds.
[[nodiscard]] bool yanked_locks(const std::filesystem::path& project, std::vector<YankHit>& out,
                                bool& index_known, std::string& error);

// One note per yanked locked package, plus `aura update <pkg>`.
void warn_yanked(const std::vector<YankHit>& hits);

enum class YankState { Unknown, No, Yes };

struct TreeNode {
    std::string name;
    std::string version;
    std::string origin;
    std::vector<std::string> capabilities;
    bool native = false;
    YankState yanked = YankState::Unknown;
    bool duplicate = false;
    int depth = 0;
    std::string from;
};

struct TreeReport {
    std::string root;
    bool index_known = false;
    std::vector<TreeNode> nodes;
};

struct WhyBound {
    std::string from;
    std::string req;
};

struct WhyReport {
    bool found = false;
    std::string name;
    std::string version;
    std::string origin;
    YankState yanked = YankState::Unknown;
    bool index_known = false;
    std::vector<std::vector<std::string>> paths;
    std::vector<WhyBound> bounds;
};

struct OutdatedRow {
    std::string name;
    std::string locked;
    std::string newest_allowed;
    std::string newest;
    bool index_known = false;
};

struct OutdatedReport {
    bool index_known = false;
    std::vector<OutdatedRow> packages;
};

// depth < 0 lists the whole graph. Read-only: does not write aura.lock or fetch.
[[nodiscard]] bool dependency_tree(const std::filesystem::path& project, int depth, TreeReport& out,
                                   std::string& error);

[[nodiscard]] bool explain_package(const std::filesystem::path& project, std::string_view name,
                                   WhyReport& out, std::string& error);

[[nodiscard]] bool outdated_packages(const std::filesystem::path& project, OutdatedReport& out,
                                     std::string& error);

} // namespace aura::cli

#endif // AURA_CLI_PACKAGE_LOCK_HH
