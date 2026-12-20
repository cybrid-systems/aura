// module_fingerprint.hh - Issue #6103 (I5): Salsa-style Red-Green module
// fingerprinting (interface_hash vs body_hash), source normalization, and
// cross-process fingerprint index with #5213 disk security boundaries.
#ifndef AURA_COMPILER_MODULE_FINGERPRINT_HH
#define AURA_COMPILER_MODULE_FINGERPRINT_HH

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace aura::compiler::fingerprint {

inline constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
inline constexpr std::uint64_t kFnvPrime = 1099511628211ull;

inline void mix_u64(std::uint64_t& hash, std::uint64_t value) noexcept {
    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    hash *= kFnvPrime;
}

inline void mix_bytes(std::uint64_t& hash, std::string_view data) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(data.size()));
    for (const char byte : data) {
        hash ^= static_cast<std::uint8_t>(byte);
        hash *= kFnvPrime;
    }
    hash ^= 0xffu;
    hash *= kFnvPrime;
}

// Normalizes Aura source by stripping line comments (outside string/char
// literals) and collapsing insignificant whitespace so comment-only and
// formatting-only edits produce identical canonical output.
[[nodiscard]] std::string normalize_aura_source(std::string_view source);

// Computes a deterministic 64-bit hash over normalized Aura source.
[[nodiscard]] std::uint64_t compute_body_hash(std::string_view source) noexcept;

struct ModuleFingerprints {
    std::uint64_t interface_hash = 0;
    std::uint64_t body_hash = 0;
    bool has_explicit_exports = false;
    bool has_exported_macros = false;
    std::vector<std::string> exported_names;
    std::vector<std::string> required_modules;
};

struct PersistedFingerprintEntry {
    std::uint64_t interface_hash = 0;
    std::uint64_t body_hash = 0;
    std::vector<std::pair<std::string, std::uint64_t>> dep_interface_hashes;
};

// Cross-process persistent module fingerprint index (atomic mkstemp + rename,
// 0600 permissions, endian-neutral text wire format).
class FingerprintIndex {
public:
    static bool load(const std::string& index_path,
                     std::unordered_map<std::string, PersistedFingerprintEntry>& out_entries);
    static bool save(const std::string& index_path,
                     const std::unordered_map<std::string, PersistedFingerprintEntry>& entries);
};

} // namespace aura::compiler::fingerprint

#endif // AURA_COMPILER_MODULE_FINGERPRINT_HH
