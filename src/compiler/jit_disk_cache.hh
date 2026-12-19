// jit_disk_cache.hh - Issue #6036 (adaptive compilation P12): persistent
// compiled-unit cache key, file format and validation. Issue #6037 (P13)
// adds profile-seed records consumed on a cold start.
#ifndef AURA_COMPILER_JIT_DISK_CACHE_HH
#define AURA_COMPILER_JIT_DISK_CACHE_HH

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>

namespace aura::compiler::jit_cache {

struct KeyInputs {
    std::string_view ast_canonical;
    std::string_view dependency_fingerprint;
    std::string_view profile_summary;
    std::uint8_t tier = 1;
    std::string_view target_triple;
    std::string_view cpu_features;
    std::string_view build_id;
    std::string_view llvm_version;
    std::uint32_t abi_version = 0;
    std::uint32_t config_bits = 0;
};

[[nodiscard]] std::uint64_t compute_key(const KeyInputs& inputs) noexcept;
// Normalizes comments and whitespace outside string literals for the key.
[[nodiscard]] std::string normalize_ast(std::string_view source);

struct Stats {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t corrupt = 0;
    std::uint64_t writes = 0;
    std::uint64_t bytes = 0;
    std::uint64_t evictions = 0;
    std::uint64_t not_cacheable = 0;
};

class DiskCache {
public:
    explicit DiskCache(std::filesystem::path dir,
                       std::uint64_t max_bytes = 64ull * 1024ull * 1024ull);
    ~DiskCache() = default;
    DiskCache(const DiskCache&) = delete;
    DiskCache& operator=(const DiskCache&) = delete;

    // Load/store a compiled-unit artifact. cacheable=false models a unit
    // containing process absolute addresses and is never written.
    bool lookup(std::uint64_t key, std::string& artifact);
    bool store(std::uint64_t key, std::string_view artifact, bool cacheable = true);

    // Issue #6037: profile seed used to speed up cold start.
    bool lookup_profile_seed(std::uint64_t key, std::string& profile_seed);
    bool store_profile_seed(std::uint64_t key, std::string_view profile_seed);

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return dir_; }
    [[nodiscard]] std::uint64_t max_bytes() const noexcept { return max_bytes_; }
    [[nodiscard]] Stats stats() const noexcept;
    void reset_stats_for_test() noexcept;

private:
    bool store_record(std::uint64_t key, std::string_view payload, std::uint32_t flags,
                      bool cacheable, const char* extension);
    bool read_record(std::string& payload, std::uint64_t key, const char* extension,
                     std::uint32_t flags);
    void enforce_limits_locked() noexcept;

    std::filesystem::path dir_;
    std::uint64_t max_bytes_ = 0;
    mutable std::mutex mu_;
    Stats stats_{};
};

[[nodiscard]] bool disk_cache_enabled() noexcept;
DiskCache& global_disk_cache();

} // namespace aura::compiler::jit_cache

#endif // AURA_COMPILER_JIT_DISK_CACHE_HH
