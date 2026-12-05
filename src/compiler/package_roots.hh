// package_roots.hh — cache, vendor, and require mapping for locked packages.
//
// aura.lock names the commit and the canonical tree hash. A require of
// "name/mod" materializes that package (vendor directory first, then
// ~/.aura/pkg/<name>/<version>-<hash>/) and verifies the hash. A mismatch
// is a refusal: the cache is not rewritten to hide a tampered file.
// AURA_PKG_OFFLINE=1 and AURA_PKG_FROZEN=1 do not fetch. AURA_PKG_MIRROR
// rewrites GitHub source and release URLs onto a directory or an HTTP URL.
// std/ is not a package. Fetch uses git or HTTP GET. Publishing is elsewhere.
#ifndef AURA_COMPILER_PACKAGE_ROOTS_HH
#define AURA_COMPILER_PACKAGE_ROOTS_HH

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace aura::pkg {

enum class LocateKind { Miss, Found, Refuse };

struct LocateResult {
    LocateKind kind = LocateKind::Miss;
    std::string path;
    std::string error;
};

// `spec` is a require path. Miss means this spec is not a locked package.
// Found's path is the file (without requiring the .aura suffix). Refuse
// means the package is locked but the cache or vendor copy is missing,
// tampered, or could not be fetched; `error` is already a full sentence.
[[nodiscard]] LocateResult locate_package_file(const std::string& spec,
                                               const std::string& base_dir);

// Copy every locked package into project/vendor and write vendor/MANIFEST.
// The host's native artifact is included when the lock names one.
[[nodiscard]] bool vendor_project(const std::filesystem::path& project, bool offline,
                                  std::string& error);

// One aura.lock package as seen by `aura fetch` / `aura verify` (#5703).
// where is the directory that was checked (vendor, cache, or path source).
struct PinReport {
    std::string name;
    std::string version;
    std::string source;
    std::string where;
    bool ok = false;
    std::string error;
};

// Materialize every locked package (vendor, path source, or the cache; a cache
// miss is fetched unless offline) and verify each tree hash and host artifact.
// Stops at the first failure; rows hold the packages checked so far.
[[nodiscard]] bool fetch_project(const std::filesystem::path& project, std::vector<PinReport>& rows,
                                 std::string& error);

// Re-check every locked package without fetching: the vendor copy when there
// is one, the path source, and the cache copy, each against the lock's tree
// hash and the host artifact's sha256 / signature. A package that is not on
// disk is reported as missing. Returns false when any row failed.
[[nodiscard]] bool verify_project(const std::filesystem::path& project,
                                  std::vector<PinReport>& rows, std::string& error);

// Load the locked host artifact and call one exported int function.
[[nodiscard]] bool call_locked_native(const std::filesystem::path& project,
                                      std::string_view package, std::string_view symbol, int& value,
                                      std::string& error);

// Issue #5818: which external programs this project still needs on this
// machine. Path dependencies, vendored packages and packages already in the
// cache need none. `tool` is git, curl, tar, zstd or libzstd; `fallback` marks
// the https archive path used only when git cannot fetch.
struct ToolNeed {
    std::string tool;
    std::string package;
    std::string why;
    bool fallback = false;
};
[[nodiscard]] bool project_tool_needs(const std::filesystem::path& project,
                                      std::vector<ToolNeed>& needs, std::string& error);

} // namespace aura::pkg

#endif // AURA_COMPILER_PACKAGE_ROOTS_HH
