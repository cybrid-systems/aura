// jit_disk_cache.cpp - Issue #6036: persistent JIT cache format/key/locking.
#include "compiler/jit_disk_cache.hh"

#include "compiler/adaptive_jit.hh"
#include "compiler/hash_meta.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace aura::compiler::jit_cache {

namespace {

    constexpr std::string_view kMagic = "AURAJIT1";
    constexpr std::uint32_t kFormatVersion = 1;
    constexpr std::uint32_t kFlagProfileSeed = 2;
    constexpr std::size_t kHeaderSize = 36;

    void put32(std::string& out, std::uint32_t value) {
        for (unsigned shift = 0; shift < 32U; shift += 8U)
            out.push_back(static_cast<char>((value >> shift) & 0xffu));
    }

    void put64(std::string& out, std::uint64_t value) {
        for (unsigned shift = 0; shift < 64U; shift += 8U)
            out.push_back(static_cast<char>((value >> shift) & 0xffu));
    }

    std::uint32_t get32(std::span<const unsigned char> bytes, std::size_t offset) noexcept {
        return static_cast<std::uint32_t>(bytes[offset]) |
               (static_cast<std::uint32_t>(bytes[offset + 1]) << 8u) |
               (static_cast<std::uint32_t>(bytes[offset + 2]) << 16u) |
               (static_cast<std::uint32_t>(bytes[offset + 3]) << 24u);
    }

    std::uint64_t get64(std::span<const unsigned char> bytes, std::size_t offset) noexcept {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64U; shift += 8U)
            value |= static_cast<std::uint64_t>(bytes[offset + (shift / 8U)]) << shift;
        return value;
    }

    void mix_bytes(std::uint64_t& hash, std::string_view bytes) noexcept {
        for (const unsigned char byte : bytes) {
            hash ^= byte;
            hash *= ::aura::compiler::hash::kFnvPrime;
        }
    }

    std::string hex_key(std::uint64_t key) {
        return std::format("{:016x}", key);
    }

    struct HeaderFields {
        std::uint32_t flags = 0;
        std::uint64_t key = 0;
        std::uint32_t payload_len = 0;
    };

    std::string make_header(const HeaderFields& fields, std::string_view payload) {
        std::uint64_t checksum = ::aura::compiler::hash::kFnvOffsetBasis;
        mix_bytes(checksum, kMagic);
        std::string meta;
        put32(meta, kFormatVersion);
        put32(meta, fields.flags);
        put64(meta, fields.key);
        put32(meta, fields.payload_len);
        mix_bytes(checksum, meta);
        mix_bytes(checksum, payload);
        std::string out(kMagic);
        out += meta;
        put64(out, checksum);
        return out;
    }

    std::uint64_t env_size_mb(const char* name, std::uint64_t fallback_mb) {
        const char* raw = std::getenv(name);
        if (raw == nullptr || *raw == '\0')
            return fallback_mb;
        char* end = nullptr;
        const long long megabytes = std::strtoll(raw, &end, 10);
        if (end == raw || *end != '\0' || megabytes <= 0)
            return 0;
        return static_cast<std::uint64_t>(megabytes);
    }

} // namespace

std::string normalize_ast(std::string_view source) {
    std::string out;
    out.reserve(source.size());
    bool in_string = false;
    bool escape = false;
    bool pending_space = false;
    for (std::size_t index = 0; index < source.size(); ++index) {
        const char character = source[index];
        if (!in_string && character == ';') {
            while (index + 1 < source.size() && source[index + 1] != '\n')
                ++index;
            pending_space = !out.empty();
            continue;
        }
        if (in_string) {
            out.push_back(character);
            if (escape) {
                escape = false;
            } else if (character == '\\') {
                escape = true;
            } else if (character == '"') {
                in_string = false;
            }
            continue;
        }
        if (character == '"') {
            if (pending_space && !out.empty())
                out.push_back(' ');
            pending_space = false;
            in_string = true;
            out.push_back(character);
            continue;
        }
        if (character == ' ' || character == '\t' || character == '\r' || character == '\n') {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space && !out.empty())
            out.push_back(' ');
        pending_space = false;
        out.push_back(character);
    }
    return out;
}

std::uint64_t compute_key(const KeyInputs& inputs) noexcept {
    std::uint64_t hash = ::aura::compiler::hash::kFnvOffsetBasis;
    const auto add = [&hash](std::string_view value) {
        const auto len = static_cast<std::uint64_t>(value.size());
        mix_bytes(hash, std::string_view(reinterpret_cast<const char*>(&len), sizeof(len)));
        mix_bytes(hash, value);
        hash ^= 0xffu;
        hash *= ::aura::compiler::hash::kFnvPrime;
    };
    add("AURA-DISK-KEY-v1");
    add(inputs.ast_canonical);
    add(inputs.dependency_fingerprint);
    add(inputs.profile_summary);
    const std::uint8_t tier = inputs.tier;
    add(std::string_view(reinterpret_cast<const char*>(&tier), 1));
    add(inputs.target_triple);
    add(inputs.cpu_features);
    add(inputs.build_id);
    add(inputs.llvm_version);
    const std::uint32_t abi = inputs.abi_version;
    add(std::string_view(reinterpret_cast<const char*>(&abi), sizeof(abi)));
    const std::uint32_t cfg = inputs.config_bits;
    add(std::string_view(reinterpret_cast<const char*>(&cfg), sizeof(cfg)));
    return hash;
}

DiskCache::DiskCache(std::filesystem::path dir, std::uint64_t max_bytes)
    : dir_(std::move(dir))
    , max_bytes_(max_bytes) {
    std::error_code error;
    std::filesystem::create_directories(dir_, error);
    const auto dir_string = dir_.string();
    if (!dir_string.empty())
        (void)::chmod(dir_string.c_str(), 0700);
}

Stats DiskCache::stats() const noexcept {
    std::scoped_lock const lock(mu_);
    return stats_;
}

void DiskCache::reset_stats_for_test() noexcept {
    std::scoped_lock const lock(mu_);
    stats_ = Stats{};
}

bool DiskCache::store_record(std::uint64_t key, std::string_view payload, std::uint32_t flags,
                             bool cacheable, const char* extension) {
    if (!cacheable) {
        std::scoped_lock const lock(mu_);
        ++stats_.not_cacheable;
        return false;
    }
    std::error_code error;
    std::filesystem::create_directories(dir_, error);
    if (!std::filesystem::is_directory(dir_, error))
        return false;
    const auto dir_string = dir_.string();
    (void)::chmod(dir_string.c_str(), 0700);
    const auto target = dir_ / (hex_key(key) + extension);
    static std::atomic<std::uint64_t> nonce{0};
    const auto temp =
        dir_ / ("." + hex_key(key) + ".tmp." + std::to_string(::getpid()) + "." +
                std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + "." +
                std::to_string(nonce.fetch_add(1)));
    const HeaderFields fields{flags, key, static_cast<std::uint32_t>(payload.size())};
    const std::string header = make_header(fields, payload);
    std::ofstream output(temp, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!output)
        return false;
    output.write(header.data(), static_cast<std::streamsize>(header.size()));
    output.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    output.flush();
    const bool success = output.good();
    output.close();
    (void)::chmod(temp.c_str(), 0600);
    if (!success) {
        ::unlink(temp.c_str());
        return false;
    }
    if (std::rename(temp.c_str(), target.c_str()) != 0) {
        ::unlink(temp.c_str());
        return false;
    }
    std::scoped_lock const lock(mu_);
    ++stats_.writes;
    stats_.bytes += header.size() + payload.size();
    enforce_limits_locked();
    return true;
}

bool DiskCache::read_record(std::string& payload, std::uint64_t key, const char* extension,
                            std::uint32_t expected_flags) {
    const auto path = dir_ / (hex_key(key) + extension);
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        std::scoped_lock const lock(mu_);
        ++stats_.misses;
        ::aura::compiler::adaptive::note_disk_miss();
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        std::scoped_lock const lock(mu_);
        ++stats_.misses;
        ::aura::compiler::adaptive::note_disk_miss();
        return false;
    }
    std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    const std::string_view view(bytes);
    bool corrupt = bytes.size() < kHeaderSize || view.substr(0, kMagic.size()) != kMagic;
    std::uint32_t flags = 0;
    std::uint32_t payload_len = 0;
    std::uint64_t file_key = 0;
    std::uint64_t checksum = 0;
    std::string_view body;
    if (!corrupt) {
        const std::span<const unsigned char> data(
            reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
        const std::uint32_t version = get32(data, 8);
        flags = get32(data, 12);
        file_key = get64(data, 16);
        payload_len = get32(data, 24);
        checksum = get64(data, 28);
        if (version != kFormatVersion || file_key != key ||
            payload_len != bytes.size() - kHeaderSize) {
            corrupt = true;
        } else {
            body = view.substr(kHeaderSize, payload_len);
            std::uint64_t calc = ::aura::compiler::hash::kFnvOffsetBasis;
            mix_bytes(calc, view.substr(0, 8));
            mix_bytes(calc, view.substr(8, 20));
            mix_bytes(calc, body);
            if (calc != checksum)
                corrupt = true;
        }
    }
    if (corrupt || flags != expected_flags) {
        std::error_code remove_error;
        std::filesystem::remove(path, remove_error);
        std::scoped_lock const lock(mu_);
        ++stats_.corrupt;
        ++stats_.misses;
        ::aura::compiler::adaptive::note_disk_corrupt();
        ::aura::compiler::adaptive::note_disk_miss();
        return false;
    }
    payload.assign(body.data(), body.size());
    std::scoped_lock const lock(mu_);
    ++stats_.hits;
    ::aura::compiler::adaptive::note_disk_hit();
    return true;
}

bool DiskCache::lookup(std::uint64_t key, std::string& artifact) {
    return read_record(artifact, key, ".auc", 0);
}

bool DiskCache::store(std::uint64_t key, std::string_view artifact, bool cacheable) {
    return store_record(key, artifact, 0, cacheable, ".auc");
}

bool DiskCache::lookup_profile_seed(std::uint64_t key, std::string& profile_seed) {
    return read_record(profile_seed, key, ".seed", kFlagProfileSeed);
}

bool DiskCache::store_profile_seed(std::uint64_t key, std::string_view profile_seed) {
    return store_record(key, profile_seed, kFlagProfileSeed, true, ".seed");
}

std::uint64_t compute_hot_seed_key(std::string_view fn_name, std::uint32_t config_bits) noexcept {
    KeyInputs inputs;
    inputs.ast_canonical = fn_name;
    inputs.dependency_fingerprint = "hot-seed-v1";
    inputs.profile_summary = "prewarm";
    inputs.tier = 1;
    inputs.build_id = "aura-adaptive";
    inputs.abi_version = 3;
    inputs.config_bits = config_bits;
    return compute_key(inputs);
}

bool DiskCache::has_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits) {
    if (fn_name.empty() || max_bytes_ == 0)
        return false;
    const auto key = compute_hot_seed_key(fn_name, config_bits);
    {
        const std::scoped_lock lock(mu_);
        if (const auto found_it = hot_seed_memo_.find(key); found_it != hot_seed_memo_.end()) {
            if (found_it->second)
                ++stats_.prewarm_seed_hits;
            return found_it->second;
        }
    }
    std::string seed;
    const bool found = lookup_profile_seed(key, seed);
    {
        const std::scoped_lock lock(mu_);
        hot_seed_memo_[key] = found;
        if (found)
            ++stats_.prewarm_seed_hits;
    }
    return found;
}

bool DiskCache::lookup_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits,
                                        std::string& out_profile_desc) {
    if (fn_name.empty() || max_bytes_ == 0)
        return false;
    const auto key = compute_hot_seed_key(fn_name, config_bits);
    return lookup_profile_seed(key, out_profile_desc);
}

bool DiskCache::record_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits,
                                        std::string_view profile_desc) {
    if (fn_name.empty() || max_bytes_ == 0)
        return false;
    const auto key = compute_hot_seed_key(fn_name, config_bits);
    const bool stored = store_profile_seed(key, profile_desc);
    if (stored) {
        const std::scoped_lock lock(mu_);
        hot_seed_memo_[key] = true;
    }
    return stored;
}

std::size_t DiskCache::prewarm_module_seeds(std::span<const std::string> fn_names,
                                            std::uint32_t config_bits) {
    std::size_t loaded = 0;
    for (const auto& name : fn_names) {
        if (has_hot_profile_seed(name, config_bits))
            ++loaded;
    }
    return loaded;
}

void DiskCache::enforce_limits_locked() noexcept {
    if (max_bytes_ == 0)
        return;
    std::error_code error;
    struct Entry {
        std::filesystem::path path;
        std::uintmax_t size = 0;
        std::filesystem::file_time_type mtime{};
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    for (const auto& directory_entry : std::filesystem::directory_iterator(dir_, error)) {
        if (error || !directory_entry.is_regular_file(error))
            continue;
        const auto name = directory_entry.path().filename().string();
        if (name.empty() || name.starts_with('.'))
            continue;
        Entry entry;
        entry.path = directory_entry.path();
        entry.size = directory_entry.file_size(error);
        entry.mtime = directory_entry.last_write_time(error);
        total += static_cast<std::uint64_t>(entry.size);
        entries.push_back(std::move(entry));
    }
    if (total <= max_bytes_) {
        stats_.bytes = total;
        return;
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry& lhs, const Entry& rhs) { return lhs.mtime < rhs.mtime; });
    for (const auto& entry : entries) {
        if (total <= max_bytes_)
            break;
        std::error_code remove_error;
        if (std::filesystem::remove(entry.path, remove_error)) {
            total -= static_cast<std::uint64_t>(entry.size);
            ++stats_.evictions;
        }
    }
    stats_.bytes = total;
}

bool disk_cache_enabled() noexcept {
    const char* raw = std::getenv("AURA_JIT_CACHE");
    return raw == nullptr || *raw != '0';
}

DiskCache& global_disk_cache() {
    static DiskCache cache = [] {
        std::filesystem::path dir;
        if (const char* cache_dir = std::getenv("AURA_JIT_CACHE_DIR");
            cache_dir != nullptr && *cache_dir != '\0')
            dir = std::filesystem::path(cache_dir);
        else if (const char* cache_home = std::getenv("XDG_CACHE_HOME");
                 cache_home != nullptr && *cache_home != '\0')
            dir = std::filesystem::path(cache_home) / "aura" / "jit";
        else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0')
            dir = std::filesystem::path(home) / ".cache" / "aura" / "jit";
        else
            dir = std::filesystem::temp_directory_path() / "aura-jit";
        const auto megabytes = env_size_mb("AURA_JIT_CACHE_MB", 64);
        return DiskCache(std::move(dir), megabytes * 1024ull * 1024ull);
    }();
    return cache;
}

} // namespace aura::compiler::jit_cache
