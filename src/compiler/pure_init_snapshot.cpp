#include "core/scale_constants.hh"
// pure_init_snapshot.cpp - Issue #6102 (I4): Pure-Init relocatable value
// snapshot codec and #5213-hardened content-addressed disk cache.
#include "compiler/pure_init_snapshot.hh"

#include "compiler/adaptive_jit.hh"
#include "compiler/hash_meta.h"
#include "core/sandbox.hh"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <type_traits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace aura::compiler::pure_init {

namespace {

    constexpr std::string_view kMagic = "APIN";
    constexpr std::uint32_t kFormatVersion = 1;
    constexpr std::size_t kHeaderSize = 64;
    constexpr std::size_t kEntryDescSize = 16;
    constexpr std::size_t kMaxSnapshotBytes = 16ull * 1024ull * 1024ull;
    constexpr std::size_t kMaxEntries = 65536;
    constexpr std::size_t kMaxContainerElements = 1000000;
    constexpr std::size_t kMaxDepth = 64;

    enum class ValueTag : std::uint8_t {
        Nil = 1,
        Void = 2,
        BoolFalse = 3,
        BoolTrue = 4,
        Int = 5,
        Float = 6,
        String = 7,
        Symbol = 8,
        Keyword = 9,
        Pair = 10,
        ProperList = 11,
        Vector = 12,
        HashMap = 13,
    };

    void put8(std::string& out, std::uint8_t val) {
        out.push_back(static_cast<char>(val));
    }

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

    void mix_u64(std::uint64_t& hash, std::uint64_t value) noexcept {
        for (unsigned shift = 0; shift < 64U; shift += 8U) {
            hash ^= static_cast<unsigned char>((value >> shift) & 0xffu);
            hash *= ::aura::compiler::hash::kFnvPrime;
        }
    }

    std::string hex_key(std::uint64_t key) {
        return std::format("{:016x}", key);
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

    bool encode_value_iterative(const SerializedValue& root, std::string& out) {
        struct EncodeTask {
            const SerializedValue* node = nullptr;
            std::size_t depth = 0;
        };
        std::vector<EncodeTask> stack;
        stack.reserve(::aura::scale::kBits32);
        stack.push_back(EncodeTask{&root, 0});

        while (!stack.empty()) {
            const EncodeTask task = stack.back();
            stack.pop_back();
            if (task.node == nullptr || task.depth > kMaxDepth || out.size() > kMaxSnapshotBytes)
                return false;

            const bool step_ok = std::visit(
                [&](const auto& item) -> bool {
                    using ItemT = std::decay_t<decltype(item)>;
                    if constexpr (std::is_same_v<ItemT, NilVal>) {
                        put8(out, static_cast<std::uint8_t>(ValueTag::Nil));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, VoidVal>) {
                        put8(out, static_cast<std::uint8_t>(ValueTag::Void));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, bool>) {
                        put8(out, static_cast<std::uint8_t>(item ? ValueTag::BoolTrue
                                                                 : ValueTag::BoolFalse));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, std::int64_t>) {
                        put8(out, static_cast<std::uint8_t>(ValueTag::Int));
                        put64(out, static_cast<std::uint64_t>(item));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, double>) {
                        put8(out, static_cast<std::uint8_t>(ValueTag::Float));
                        put64(out, std::bit_cast<std::uint64_t>(item));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, StringVal>) {
                        if (item.value.size() > kMaxSnapshotBytes)
                            return false;
                        put8(out, static_cast<std::uint8_t>(ValueTag::String));
                        put32(out, static_cast<std::uint32_t>(item.value.size()));
                        out.append(item.value);
                        return out.size() <= kMaxSnapshotBytes;
                    } else if constexpr (std::is_same_v<ItemT, SymbolVal>) {
                        if (item.value.size() > kMaxSnapshotBytes)
                            return false;
                        put8(out, static_cast<std::uint8_t>(ValueTag::Symbol));
                        put32(out, static_cast<std::uint32_t>(item.value.size()));
                        out.append(item.value);
                        return out.size() <= kMaxSnapshotBytes;
                    } else if constexpr (std::is_same_v<ItemT, KeywordVal>) {
                        if (item.value.size() > kMaxSnapshotBytes)
                            return false;
                        put8(out, static_cast<std::uint8_t>(ValueTag::Keyword));
                        put32(out, static_cast<std::uint32_t>(item.value.size()));
                        out.append(item.value);
                        return out.size() <= kMaxSnapshotBytes;
                    } else if constexpr (std::is_same_v<ItemT, PairVal>) {
                        if (item.car == nullptr || item.cdr == nullptr)
                            return false;
                        put8(out, static_cast<std::uint8_t>(ValueTag::Pair));
                        stack.push_back(EncodeTask{item.cdr.get(), task.depth + 1});
                        stack.push_back(EncodeTask{item.car.get(), task.depth + 1});
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, ListVal>) {
                        if (item.elements.size() > kMaxContainerElements)
                            return false;
                        put8(out, static_cast<std::uint8_t>(ValueTag::ProperList));
                        put32(out, static_cast<std::uint32_t>(item.elements.size()));
                        for (auto rit = item.elements.rbegin(); rit != item.elements.rend(); ++rit)
                            stack.push_back(EncodeTask{&(*rit), task.depth + 1});
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, VectorVal>) {
                        if (item.elements.size() > kMaxContainerElements)
                            return false;
                        put8(out, static_cast<std::uint8_t>(ValueTag::Vector));
                        put32(out, static_cast<std::uint32_t>(item.elements.size()));
                        for (auto rit = item.elements.rbegin(); rit != item.elements.rend(); ++rit)
                            stack.push_back(EncodeTask{&(*rit), task.depth + 1});
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, HashVal>) {
                        if (item.keys.size() != item.values.size() ||
                            item.keys.size() > kMaxContainerElements) {
                            return false;
                        }
                        put8(out, static_cast<std::uint8_t>(ValueTag::HashMap));
                        put32(out, static_cast<std::uint32_t>(item.keys.size()));
                        for (std::size_t rev = item.keys.size(); rev > 0; --rev) {
                            stack.push_back(EncodeTask{&item.values[rev - 1], task.depth + 1});
                            stack.push_back(EncodeTask{&item.keys[rev - 1], task.depth + 1});
                        }
                        return true;
                    }
                },
                task.node->data);
            if (!step_ok)
                return false;
        }
        return out.size() <= kMaxSnapshotBytes;
    }

    bool decode_value_iterative(std::span<const unsigned char> pool, std::size_t& cursor,
                                SerializedValue& root_out) {
        struct DecodeTask {
            SerializedValue* target = nullptr;
            std::size_t depth = 0;
        };
        std::vector<DecodeTask> stack;
        stack.reserve(::aura::scale::kBits32);
        stack.push_back(DecodeTask{&root_out, 0});

        while (!stack.empty()) {
            const DecodeTask task = stack.back();
            stack.pop_back();
            if (task.target == nullptr || task.depth > kMaxDepth || cursor >= pool.size())
                return false;

            const auto tag = static_cast<ValueTag>(pool[cursor++]);
            switch (tag) {
                case ValueTag::Nil:
                    task.target->data = NilVal{};
                    break;
                case ValueTag::Void:
                    task.target->data = VoidVal{};
                    break;
                case ValueTag::BoolFalse:
                    task.target->data = false;
                    break;
                case ValueTag::BoolTrue:
                    task.target->data = true;
                    break;
                case ValueTag::Int: {
                    if (cursor + 8 > pool.size())
                        return false;
                    const auto bits = get64(pool, cursor);
                    cursor += 8;
                    task.target->data = static_cast<std::int64_t>(bits);
                    break;
                }
                case ValueTag::Float: {
                    if (cursor + 8 > pool.size())
                        return false;
                    const auto bits = get64(pool, cursor);
                    cursor += 8;
                    task.target->data = std::bit_cast<double>(bits);
                    break;
                }
                case ValueTag::String:
                case ValueTag::Symbol:
                case ValueTag::Keyword: {
                    if (cursor + 4 > pool.size())
                        return false;
                    const auto len = static_cast<std::size_t>(get32(pool, cursor));
                    cursor += 4;
                    if (len > pool.size() - cursor)
                        return false;
                    const auto slice = pool.subspan(cursor, len);
                    std::string str(reinterpret_cast<const char*>(slice.data()), slice.size());
                    cursor += len;
                    if (tag == ValueTag::String)
                        task.target->data = StringVal{std::move(str)};
                    else if (tag == ValueTag::Symbol)
                        task.target->data = SymbolVal{std::move(str)};
                    else
                        task.target->data = KeywordVal{std::move(str)};
                    break;
                }
                case ValueTag::Pair: {
                    PairVal pair_val;
                    pair_val.car = std::make_unique<SerializedValue>();
                    pair_val.cdr = std::make_unique<SerializedValue>();
                    auto* car_ptr = pair_val.car.get();
                    auto* cdr_ptr = pair_val.cdr.get();
                    task.target->data = std::move(pair_val);
                    stack.push_back(DecodeTask{cdr_ptr, task.depth + 1});
                    stack.push_back(DecodeTask{car_ptr, task.depth + 1});
                    break;
                }
                case ValueTag::ProperList: {
                    if (cursor + 4 > pool.size())
                        return false;
                    const auto count = static_cast<std::size_t>(get32(pool, cursor));
                    cursor += 4;
                    if (count > kMaxContainerElements || count > pool.size() - cursor)
                        return false;
                    ListVal list_val;
                    list_val.elements.resize(count);
                    task.target->data = std::move(list_val);
                    auto& stored = std::get<ListVal>(task.target->data).elements;
                    for (std::size_t rev = count; rev > 0; --rev)
                        stack.push_back(DecodeTask{&stored[rev - 1], task.depth + 1});
                    break;
                }
                case ValueTag::Vector: {
                    if (cursor + 4 > pool.size())
                        return false;
                    const auto count = static_cast<std::size_t>(get32(pool, cursor));
                    cursor += 4;
                    if (count > kMaxContainerElements || count > pool.size() - cursor)
                        return false;
                    VectorVal vec_val;
                    vec_val.elements.resize(count);
                    task.target->data = std::move(vec_val);
                    auto& stored = std::get<VectorVal>(task.target->data).elements;
                    for (std::size_t rev = count; rev > 0; --rev)
                        stack.push_back(DecodeTask{&stored[rev - 1], task.depth + 1});
                    break;
                }
                case ValueTag::HashMap: {
                    if (cursor + 4 > pool.size())
                        return false;
                    const auto count = static_cast<std::size_t>(get32(pool, cursor));
                    cursor += 4;
                    if (count > kMaxContainerElements || count * 2 > pool.size() - cursor)
                        return false;
                    HashVal hash_val;
                    hash_val.keys.resize(count);
                    hash_val.values.resize(count);
                    task.target->data = std::move(hash_val);
                    auto& stored = std::get<HashVal>(task.target->data);
                    for (std::size_t rev = count; rev > 0; --rev) {
                        stack.push_back(DecodeTask{&stored.values[rev - 1], task.depth + 1});
                        stack.push_back(DecodeTask{&stored.keys[rev - 1], task.depth + 1});
                    }
                    break;
                }
                default:
                    return false;
            }
        }
        return true;
    }

} // namespace

bool enabled() noexcept {
    const char* raw = std::getenv("AURA_PURE_INIT");
    return raw == nullptr || std::string_view(raw) != "0";
}

std::uint32_t current_config_bits() noexcept {
    std::uint32_t bits = 0;
    if (aura::compiler::adaptive::adaptive_enabled())
        bits |= (1u << 0u);
    if (aura::core::sandbox::is_sandbox_active())
        bits |= (1u << 1u);
    if (const char* tenant = std::getenv("AURA_CACHE_CONFIG_BITS");
        tenant != nullptr && *tenant != '\0') {
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(tenant, &end, 0);
        if (end != tenant && *end == '\0')
            bits ^= static_cast<std::uint32_t>(parsed << 4u);
    }
    return bits;
}

std::uint64_t hash_bytes(std::string_view bytes) noexcept {
    std::uint64_t hash = ::aura::compiler::hash::kFnvOffsetBasis;
    mix_bytes(hash, bytes);
    mix_u64(hash, static_cast<std::uint64_t>(bytes.size()));
    return hash;
}

std::uint64_t build_fingerprint() noexcept {
    // Stable compile-time ABI + build identity so binary upgrades never reuse stale snapshots.
    constexpr std::string_view kBuildSig = "aura-pure-init-v1|" __DATE__ "|" __TIME__;
    return hash_bytes(kBuildSig);
}

std::uint64_t compute_key(const KeyInputs& inputs) noexcept {
    std::uint64_t hash = ::aura::compiler::hash::kFnvOffsetBasis;
    mix_u64(hash, build_fingerprint());
    mix_u64(hash, inputs.source_hash);
    mix_u64(hash, inputs.deps_hash);
    mix_u64(hash, static_cast<std::uint64_t>(inputs.config_bits));
    mix_bytes(hash, inputs.module_path);
    mix_u64(hash, static_cast<std::uint64_t>(inputs.module_path.size()));
    return hash;
}

bool encode_snapshot(const KeyInputs& key_inputs, const std::vector<SnapshotEntry>& entries,
                     std::string& out) {
    if (entries.empty() || entries.size() > kMaxEntries)
        return false;
    std::string table;
    table.reserve(entries.size() * kEntryDescSize);
    std::string pool;
    pool.reserve(entries.size() * ::aura::scale::kBits32);

    for (const auto& entry : entries) {
        if (entry.name.empty() || entry.name.size() > 65535)
            return false;
        const auto name_offset = static_cast<std::uint32_t>(pool.size());
        const auto name_len = static_cast<std::uint32_t>(entry.name.size());
        pool.append(entry.name);
        const auto value_offset = static_cast<std::uint32_t>(pool.size());
        if (!encode_value_iterative(entry.value, pool))
            return false;
        put32(table, entry.form_index);
        put32(table, name_offset);
        put32(table, name_len);
        put32(table, value_offset);
    }

    const std::size_t payload_size = table.size() + pool.size();
    if (kHeaderSize + payload_size > kMaxSnapshotBytes)
        return false;

    std::uint64_t checksum = ::aura::compiler::hash::kFnvOffsetBasis;
    mix_bytes(checksum, table);
    mix_bytes(checksum, pool);

    out.clear();
    out.reserve(kHeaderSize + payload_size);
    out.append(kMagic);
    put32(out, kFormatVersion);
    put32(out, key_inputs.config_bits);
    put32(out, static_cast<std::uint32_t>(entries.size()));
    put64(out, build_fingerprint());
    put64(out, key_inputs.source_hash);
    put64(out, key_inputs.deps_hash);
    put32(out, static_cast<std::uint32_t>(payload_size));
    put32(out, static_cast<std::uint32_t>(pool.size()));
    put64(out, checksum);
    put64(out, 0ull); // reserved
    out.append(table);
    out.append(pool);
    return out.size() == kHeaderSize + payload_size;
}

bool decode_snapshot(std::string_view bytes, const KeyInputs& expected_key,
                     std::vector<SnapshotEntry>& out_entries) {
    out_entries.clear();
    if (bytes.size() < kHeaderSize || bytes.size() > kMaxSnapshotBytes)
        return false;
    const auto raw = std::span<const unsigned char>(
        reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
    if (bytes.substr(0, 4) != kMagic)
        return false;

    const auto version = get32(raw, 4);
    const auto config_bits = get32(raw, 8);
    const auto entry_count = get32(raw, 12);
    const auto build_hash = get64(raw, ::aura::scale::kBits16);
    const auto source_hash = get64(raw, ::aura::scale::kTwentyFour);
    const auto deps_hash = get64(raw, ::aura::scale::kBits32);
    const auto payload_size = get32(raw, ::aura::scale::kForty);
    const auto pool_size = get32(raw, 44);
    const auto stored_checksum = get64(raw, ::aura::scale::kFortyEight);

    if (version != kFormatVersion || config_bits != expected_key.config_bits ||
        build_hash != build_fingerprint() || source_hash != expected_key.source_hash ||
        deps_hash != expected_key.deps_hash) {
        return false;
    }
    if (entry_count == 0 || entry_count > kMaxEntries)
        return false;
    const std::size_t table_size = static_cast<std::size_t>(entry_count) * kEntryDescSize;
    if (table_size + static_cast<std::size_t>(pool_size) != static_cast<std::size_t>(payload_size))
        return false;
    if (kHeaderSize + static_cast<std::size_t>(payload_size) != bytes.size())
        return false;

    std::uint64_t calc_checksum = ::aura::compiler::hash::kFnvOffsetBasis;
    mix_bytes(calc_checksum, bytes.substr(kHeaderSize, payload_size));
    if (calc_checksum != stored_checksum)
        return false;

    const auto table_span = raw.subspan(kHeaderSize, table_size);
    const auto pool_span = raw.subspan(kHeaderSize + table_size, pool_size);

    out_entries.reserve(entry_count);
    for (std::uint32_t idx = 0; idx < entry_count; ++idx) {
        const std::size_t desc_off = static_cast<std::size_t>(idx) * kEntryDescSize;
        const auto form_index = get32(table_span, desc_off);
        const auto name_offset = static_cast<std::size_t>(get32(table_span, desc_off + 4));
        const auto name_len = static_cast<std::size_t>(get32(table_span, desc_off + 8));
        auto value_cursor = static_cast<std::size_t>(get32(table_span, desc_off + 12));

        if (name_len == 0 || name_offset > pool_span.size() ||
            name_len > pool_span.size() - name_offset || value_cursor >= pool_span.size()) {
            out_entries.clear();
            return false;
        }
        SnapshotEntry entry;
        entry.form_index = form_index;
        const auto name_slice = pool_span.subspan(name_offset, name_len);
        entry.name.assign(reinterpret_cast<const char*>(name_slice.data()), name_slice.size());
        if (!decode_value_iterative(pool_span, value_cursor, entry.value)) {
            out_entries.clear();
            return false;
        }
        out_entries.push_back(std::move(entry));
    }
    return true;
}

SnapshotDiskCache::SnapshotDiskCache(std::filesystem::path dir, std::uint64_t max_bytes)
    : dir_(std::move(dir))
    , max_bytes_(max_bytes) {}

bool SnapshotDiskCache::ensure_trusted_dir_locked() noexcept {
    if (dir_.empty())
        return false;
    std::error_code ec_val;
    if (!std::filesystem::exists(dir_, ec_val)) {
        std::filesystem::create_directories(dir_, ec_val);
        if (ec_val)
            return false;
        (void)::chmod(dir_.c_str(), 0700);
    }
    const auto status = std::filesystem::symlink_status(dir_, ec_val);
    if (ec_val || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status))
        return false;
    const auto perms = status.permissions();
    const auto non_owner = std::filesystem::perms::group_all | std::filesystem::perms::others_all;
    if ((perms & non_owner) != std::filesystem::perms::none) {
        if (::chmod(dir_.c_str(), 0700) != 0)
            return false;
    }
    return true;
}

void SnapshotDiskCache::enforce_limits_locked() noexcept {
    if (max_bytes_ == 0 || dir_.empty())
        return;
    struct FileEntry {
        std::filesystem::path path;
        std::uint64_t size = 0;
        std::filesystem::file_time_type mtime;
    };
    std::vector<FileEntry> files;
    std::uint64_t total = 0;
    std::error_code ec_val;
    for (const auto& entry : std::filesystem::directory_iterator(dir_, ec_val)) {
        if (ec_val || !entry.is_regular_file(ec_val))
            continue;
        if (entry.path().extension() != ".apinit")
            continue;
        const auto file_sz = entry.file_size(ec_val);
        if (ec_val)
            continue;
        const auto file_mt = entry.last_write_time(ec_val);
        files.push_back({entry.path(), static_cast<std::uint64_t>(file_sz), file_mt});
        total += static_cast<std::uint64_t>(file_sz);
    }
    if (total > max_bytes_) {
        std::ranges::sort(files, [](const FileEntry& lhs, const FileEntry& rhs) {
            return lhs.mtime < rhs.mtime;
        });
        for (const auto& file_item : files) {
            if (total <= max_bytes_)
                break;
            std::filesystem::remove(file_item.path, ec_val);
            if (!ec_val) {
                total -= file_item.size;
                ++stats_.evictions;
            }
        }
    }
    stats_.bytes = total;
}

bool SnapshotDiskCache::lookup(const KeyInputs& key_inputs,
                               std::vector<SnapshotEntry>& out_entries) {
    out_entries.clear();
    if (max_bytes_ == 0) {
        const std::scoped_lock lock(mu_);
        ++stats_.misses;
        return false;
    }
    const auto key = compute_key(key_inputs);
    const auto path = dir_ / (hex_key(key) + ".apinit");
    const std::scoped_lock lock(mu_);
    if (!ensure_trusted_dir_locked()) {
        ++stats_.misses;
        return false;
    }
    std::error_code ec_val;
    const auto status = std::filesystem::symlink_status(path, ec_val);
    if (ec_val || !std::filesystem::exists(status)) {
        ++stats_.misses;
        return false;
    }
    if (!std::filesystem::is_regular_file(status) || std::filesystem::is_symlink(status)) {
        ++stats_.corrupt;
        return false;
    }
    const auto file_size = std::filesystem::file_size(path, ec_val);
    if (ec_val || file_size > kMaxSnapshotBytes) {
        ++stats_.corrupt;
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        ++stats_.misses;
        return false;
    }
    std::string bytes(static_cast<std::size_t>(file_size), '\0');
    if (!ifs.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        ++stats_.corrupt;
        return false;
    }
    if (!decode_snapshot(bytes, key_inputs, out_entries)) {
        ++stats_.corrupt;
        return false;
    }
    ++stats_.hits;
    stats_.restored_bindings += out_entries.size();
    return true;
}

bool SnapshotDiskCache::store(const KeyInputs& key_inputs,
                              const std::vector<SnapshotEntry>& entries) {
    if (max_bytes_ == 0 || entries.empty())
        return false;
    std::string encoded;
    if (!encode_snapshot(key_inputs, entries, encoded)) {
        return false;
    }
    const auto key = compute_key(key_inputs);
    const auto final_path = dir_ / (hex_key(key) + ".apinit");
    const std::scoped_lock lock(mu_);
    if (!ensure_trusted_dir_locked())
        return false;
    static std::atomic<std::uint64_t> tmp_seq{0};
    const auto tmp_path = dir_ / (".tmp-" + hex_key(key) + "-" + std::to_string(::getpid()) + "-" +
                                  std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed)));
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs)
            return false;
        ofs.write(encoded.data(), static_cast<std::streamsize>(encoded.size()));
        if (!ofs.good()) {
            ofs.close();
            std::error_code ec_val;
            std::filesystem::remove(tmp_path, ec_val);
            return false;
        }
    }
    (void)::chmod(tmp_path.c_str(), 0600);
    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        std::error_code ec_val;
        std::filesystem::remove(tmp_path, ec_val);
        return false;
    }
    ++stats_.writes;
    enforce_limits_locked();
    return true;
}

Stats SnapshotDiskCache::stats() const noexcept {
    const std::scoped_lock lock(mu_);
    return stats_;
}

void SnapshotDiskCache::reset_stats_for_test() noexcept {
    const std::scoped_lock lock(mu_);
    stats_ = {};
}

SnapshotDiskCache& global_snapshot_cache() {
    static SnapshotDiskCache cache = [] {
        std::filesystem::path dir;
        if (const char* env_dir = std::getenv("AURA_PURE_INIT_DIR");
            env_dir != nullptr && *env_dir != '\0')
            dir = std::filesystem::path(env_dir);
        else if (const char* cache_home = std::getenv("XDG_CACHE_HOME");
                 cache_home != nullptr && *cache_home != '\0')
            dir = std::filesystem::path(cache_home) / "aura" / "pure-init";
        else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0')
            dir = std::filesystem::path(home) / ".cache" / "aura" / "pure-init";
        else
            dir = std::filesystem::temp_directory_path() / "aura-pure-init";
        const auto megabytes = env_size_mb("AURA_PURE_INIT_MB", ::aura::scale::kBits64);
        return SnapshotDiskCache(std::move(dir), megabytes * 1024ull * 1024ull);
    }();
    return cache;
}

} // namespace aura::compiler::pure_init
