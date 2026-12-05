// package_native.hh — precompiled native artifacts (#5698).
//
// An artifact is <name>-<version>-<target>.tar.zst. The host names are
// linux-x86_64-gnu and linux-arm64-gnu. linux-aarch64-gnu is the same arm64
// host as the lock triple from uname. The archive holds lib<name>_ext.so and
// MANIFEST.json. A signature is ed25519 over the raw SHA-256 of the archive.
// aura pkg build writes the archive and aura.lock.local. It does not modify
// aura.lock and it does not upload a GitHub Release.
#ifndef AURA_COMPILER_PACKAGE_NATIVE_HH
#define AURA_COMPILER_PACKAGE_NATIVE_HH

#include <filesystem>
#include <string>
#include <string_view>

namespace aura::pkg {

// Issue #5818: whether libzstd (native artifact codec) can be loaded;
// detail is the library used or the actionable error.
[[nodiscard]] bool zstd_library_status(std::string& detail);
[[nodiscard]] std::string host_target_name();
[[nodiscard]] std::string canonical_target_name();
[[nodiscard]] bool targets_compatible(std::string_view recorded, std::string_view host);
[[nodiscard]] std::string native_object_name(const std::string& package);
[[nodiscard]] bool native_archive_file(const std::filesystem::path& path);

struct LocalNative {
    std::string target;
    std::string sha256;
    std::string path;
};

// found is false when aura.lock.local is absent. A malformed file is an error.
[[nodiscard]] bool read_local_native(const std::filesystem::path& project, const std::string& name,
                                     const std::string& version, bool& found, LocalNative& out,
                                     std::string& error);

struct NativeLoad {
    std::string target;
    std::string sha256;
    std::string sig;
    std::string key;
    bool local = false;
};

// ed25519 over the raw SHA-256 (64 hex digits, optional "sha256:" prefix).
// An empty sig and key is not checked here. A present but forged signature
// fails with "error: bad signature".
[[nodiscard]] bool native_recorded_signature_ok(std::string_view sha256_hex, std::string_view sig,
                                                std::string_view key, std::string& error);

// Check the signature or allow-native, unpack the archive, and call its probe.
[[nodiscard]] bool accept_native_archive(const std::filesystem::path& project,
                                         const std::string& package, const NativeLoad& spec,
                                         const std::filesystem::path& archive, std::string& error);

[[nodiscard]] bool call_native_object(const std::filesystem::path& object,
                                      const std::string& package, std::string_view symbol,
                                      int& value, std::string& error);

struct BuiltArtifact {
    std::string path;
    std::string sha256;
    std::string target;
    std::string url;
};

[[nodiscard]] bool build_native_package(const std::filesystem::path& project,
                                        const std::string& target,
                                        const std::filesystem::path& dest_dir, BuiltArtifact& built,
                                        std::string& error);

} // namespace aura::pkg

#endif // AURA_COMPILER_PACKAGE_NATIVE_HH
