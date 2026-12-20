// jit_disk_cache.hh - Issue #6036 (adaptive compilation P12): persistent
// compiled-unit cache key, file format and validation. Issue #6037 (P13)
// adds profile-seed records consumed on a cold start.
#ifndef AURA_COMPILER_JIT_DISK_CACHE_HH
#define AURA_COMPILER_JIT_DISK_CACHE_HH

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <span>
#include <string_view>
#include <unordered_map>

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
[[nodiscard]] std::uint64_t compute_hot_seed_key(std::string_view fn_name,
                                                 std::uint32_t config_bits) noexcept;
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
    std::uint64_t prewarm_seed_hits = 0;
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

    // Issue #6102 (I4): function-level hot-seed preheating so warm starts
    // bypass cold-start warm-up delay and load #6037 native objects immediately.
    bool has_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits);
    bool lookup_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits,
                                 std::string& out_profile_desc);
    bool record_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits,
                                 std::string_view profile_desc);
    std::size_t prewarm_module_seeds(std::span<const std::string> fn_names,
                                     std::uint32_t config_bits);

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
    std::unordered_map<std::uint64_t, bool> hot_seed_memo_;
};

[[nodiscard]] bool disk_cache_enabled() noexcept;
DiskCache& global_disk_cache();

} // namespace aura::compiler::jit_cache

#endif // AURA_COMPILER_JIT_DISK_CACHE_HH
