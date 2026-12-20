// pure_init_snapshot.hh - Issue #6102 (I4): Pure-Init relocatable value
// snapshot format, content-addressed disk cache (#5213 trust boundary),
// and unified config_bits fingerprint shared with #6037 JIT disk cache.
#ifndef AURA_COMPILER_PURE_INIT_SNAPSHOT_HH
#define AURA_COMPILER_PURE_INIT_SNAPSHOT_HH

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace aura::compiler::pure_init {

struct NilVal {};
struct VoidVal {};
struct StringVal {
    std::string value;
};
struct SymbolVal {
    std::string value;
};
struct KeywordVal {
    std::string value;
};
struct SerializedValue;
struct PairVal {
    std::unique_ptr<SerializedValue> car;
    std::unique_ptr<SerializedValue> cdr;
};
struct ListVal {
    std::vector<SerializedValue> elements;
};
struct VectorVal {
    std::vector<SerializedValue> elements;
};
struct HashVal {
    std::vector<SerializedValue> keys;
    std::vector<SerializedValue> values;
};

struct SerializedValue {
    std::variant<NilVal, VoidVal, bool, std::int64_t, double, StringVal, SymbolVal, KeywordVal,
                 PairVal, ListVal, VectorVal, HashVal>
        data;
};

struct SnapshotEntry {
    std::uint32_t form_index = 0;
    std::string name;
    SerializedValue value;
};

struct KeyInputs {
    std::string_view module_path;
    std::uint64_t source_hash = 0;
    std::uint64_t deps_hash = 0;
    std::uint32_t config_bits = 0;
};

struct Stats {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t corrupt = 0;
    std::uint64_t writes = 0;
    std::uint64_t restored_bindings = 0;
    std::uint64_t bytes = 0;
    std::uint64_t evictions = 0;
};

[[nodiscard]] bool enabled() noexcept;
[[nodiscard]] std::uint32_t current_config_bits() noexcept;
[[nodiscard]] std::uint64_t hash_bytes(std::string_view bytes) noexcept;
[[nodiscard]] std::uint64_t build_fingerprint() noexcept;
[[nodiscard]] std::uint64_t compute_key(const KeyInputs& inputs) noexcept;

// Relocatable little-endian binary codec (magic "APIN", relative offsets, checksum).
[[nodiscard]] bool encode_snapshot(const KeyInputs& key_inputs,
                                   const std::vector<SnapshotEntry>& entries, std::string& out);
[[nodiscard]] bool decode_snapshot(std::string_view bytes, const KeyInputs& expected_key,
                                   std::vector<SnapshotEntry>& out_entries);

class SnapshotDiskCache {
public:
    explicit SnapshotDiskCache(std::filesystem::path dir,
                               std::uint64_t max_bytes = 64ull * 1024ull * 1024ull);
    ~SnapshotDiskCache() = default;
    SnapshotDiskCache(const SnapshotDiskCache&) = delete;
    SnapshotDiskCache& operator=(const SnapshotDiskCache&) = delete;

    bool lookup(const KeyInputs& key_inputs, std::vector<SnapshotEntry>& out_entries);
    bool store(const KeyInputs& key_inputs, const std::vector<SnapshotEntry>& entries);

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return dir_; }
    [[nodiscard]] std::uint64_t max_bytes() const noexcept { return max_bytes_; }
    [[nodiscard]] Stats stats() const noexcept;
    void reset_stats_for_test() noexcept;

private:
    bool ensure_trusted_dir_locked() noexcept;
    void enforce_limits_locked() noexcept;

    std::filesystem::path dir_;
    std::uint64_t max_bytes_ = 0;
    mutable std::mutex mu_;
    Stats stats_{};
};

SnapshotDiskCache& global_snapshot_cache();

} // namespace aura::compiler::pure_init

#endif // AURA_COMPILER_PURE_INIT_SNAPSHOT_HH
