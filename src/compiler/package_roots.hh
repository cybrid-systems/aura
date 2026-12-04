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

// Load the locked host artifact and call one exported int function.
[[nodiscard]] bool call_locked_native(const std::filesystem::path& project,
                                      std::string_view package, std::string_view symbol, int& value,
                                      std::string& error);

} // namespace aura::pkg

#endif // AURA_COMPILER_PACKAGE_ROOTS_HH
