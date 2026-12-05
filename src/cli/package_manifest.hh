// package_manifest.hh — aura.toml package manifest (#5694).
//
// A C++26-stdlib TOML subset for the project face (`aura run` / `aura test`).
// It records git, path, and index dependencies. It does not fetch, resolve,
// or match tags. Git versions are constraints; a later pass matches `vX.Y.Z`
// tags. Unknown fields and tables are errors.
//
// Package names are lowercase letters, digits, and hyphens. The exact name
// `aura` is the toolchain pin, not a package. Names starting with `aura-`
// are reserved. The allowlist is config.json `packages` when that field is
// present, and the compiled list in package_manifest.cpp otherwise.
// An application's
// top-level `name` is a free string, so `aura new` may still write
// `aura-project`.
//
// `AURA_MANIFEST_DUMP=1` prints the parsed struct and does not run the entry.
#ifndef AURA_CLI_PACKAGE_MANIFEST_HH
#define AURA_CLI_PACKAGE_MANIFEST_HH

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aura::cli {

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = -1;
    int components = 0;
};

// performance-enum-size: four values fit in one byte.
enum class VersionOp : std::uint8_t { Caret, Tilde, Exact, AtLeast };

struct VersionConstraint {
    VersionOp op = VersionOp::Exact;
    SemVer ver;
};

enum class DepKind : std::uint8_t { Git, Path, Index };

struct Dependency {
    std::string name;
    DepKind kind = DepKind::Index;
    std::string git;
    std::string path;
    std::string version_text;
    VersionConstraint version;
    bool has_version = false;
    bool official = false;
    int line = 0;
};

struct PackageId {
    std::string name;
    std::string version;
    std::string license;
    std::string aura_text;
    VersionConstraint aura;
    bool has_aura = false;
    bool has_license = false;
    bool has_capabilities = false;
    bool has_exports = false;
    bool official = false;
    int line = 0;
    std::vector<std::string> capabilities;
    std::vector<std::string> exports;
};

struct Native {
    int abi = 0;
    std::vector<std::string> targets;
    int line = 0;
    bool present = false;
    bool has_targets = false;
};

struct Manifest {
    std::string name;
    std::string entry;
    std::string preset;
    std::string out;
    std::string aura_pin;
    bool has_package = false;
    PackageId package;
    std::vector<Dependency> deps;
    std::vector<std::pair<std::string, bool>> allow_native;
    bool has_native = false;
    Native native;
};

struct ManifestError {
    int line = 0;
    std::string message;
};

// Aggregate result of a parse. Members are private so the
// misc-non-private-member-variables check sees an encapsulated result
// rather than a bare bag; accessors keep the call sites expression-shaped.
struct ManifestResult {
    [[nodiscard]] Manifest& manifest() noexcept { return manifest_; }
    [[nodiscard]] const Manifest& manifest() const noexcept { return manifest_; }
    [[nodiscard]] std::vector<ManifestError>& errors() noexcept { return errors_; }
    [[nodiscard]] const std::vector<ManifestError>& errors() const noexcept { return errors_; }
    [[nodiscard]] bool ok() const { return errors_.empty(); }

private:
    Manifest manifest_;
    std::vector<ManifestError> errors_;
};

enum class ManifestCheck : std::uint8_t { Ok, Fail, Dump };

// Replace the compiled aura- allowlist with the index list. Warns once on
// stderr when the two sets differ.
void note_index_official_packages(std::vector<std::string> names);

[[nodiscard]] ManifestResult parse_manifest(std::string_view text);
[[nodiscard]] std::string format_manifest(const Manifest& manifest);
[[nodiscard]] ManifestCheck check_project_manifest(const std::filesystem::path& path);

} // namespace aura::cli

#endif // AURA_CLI_PACKAGE_MANIFEST_HH
