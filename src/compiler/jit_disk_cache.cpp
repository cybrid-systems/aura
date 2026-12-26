#include "core/scale_constants.hh"
// jit_disk_cache.cpp - Issue #6036: persistent JIT cache format/key/locking.
// Issue #6158: in-memory byte ledger, off-lock LRU eviction, hot-seed dedup,
// and dedicated asynchronous .seed writer thread.
#include "compiler/jit_disk_cache.hh"

#include "compiler/adaptive_jit.hh"
#include "compiler/hash_meta.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <ios>
#include <mutex>
#include <new>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace aura::compiler::jit_cache {

namespace {

    constexpr std::string_view kMagic = "AURAJIT1";
    constexpr std::uint32_t kFormatVersion = 1;
    constexpr std::uint32_t kFlagProfileSeed = 2;
    constexpr std::size_t kHeaderSize = 36;
    constexpr int kMaxEvictionRetries = 4;

    // Issue #6158: O(1) per-thread lock-depth tracker for contract_assert
    // verifying DiskCache::mu_ is never held across directory scans or I/O.
    thread_local std::uint32_t t_disk_cache_mu_depth = 0;

    class ScopedMuLock {
    public:
        explicit ScopedMuLock(std::mutex& mutex)
            : lock_(mutex) {
            ++t_disk_cache_mu_depth;
        }
        ~ScopedMuLock() { --t_disk_cache_mu_depth; }
        ScopedMuLock(const ScopedMuLock&) = delete;
        ScopedMuLock& operator=(const ScopedMuLock&) = delete;

    private:
        std::scoped_lock<std::mutex> lock_;
    };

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

    std::uint64_t fnv1a_64(std::string_view bytes) noexcept {
        std::uint64_t hash = ::aura::compiler::hash::kFnvOffsetBasis;
        mix_bytes(hash, bytes);
        return hash;
    }

    // Issue #6168: read-only shared mmap view used by both DiskCache
    // records and the compat-stamped shared code cache. Multiple processes
    // map the same immutable file MAP_SHARED so machine-code pages are
    // shared through the OS page cache.
    class MappedReadOnlyFile {
    public:
        MappedReadOnlyFile() = default;
        ~MappedReadOnlyFile() { reset(); }
        MappedReadOnlyFile(const MappedReadOnlyFile&) = delete;
        MappedReadOnlyFile& operator=(const MappedReadOnlyFile&) = delete;

        bool open(const std::filesystem::path& path) noexcept {
            reset();
            using OpenReadFn = int (*)(const char*, int);
            const auto open_read = reinterpret_cast<OpenReadFn>(&::open);
            const int handle = open_read(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (handle < 0)
                return false;
            struct stat info{};
            if (::fstat(handle, &info) != 0) {
                (void)::close(handle);
                return false;
            }
            if (info.st_size <= 0) {
                (void)::close(handle);
                return info.st_size == 0;
            }
            const auto file_size = static_cast<std::size_t>(info.st_size);
            void* const mapping = ::mmap(nullptr, file_size, PROT_READ, MAP_SHARED, handle, 0);
            (void)::close(handle);
            if (mapping == MAP_FAILED)
                return false;
            mapping_ = mapping;
            size_ = file_size;
            return true;
        }

        [[nodiscard]] const unsigned char* data() const noexcept {
            return static_cast<const unsigned char*>(mapping_);
        }
        [[nodiscard]] std::size_t size() const noexcept { return size_; }
        void reset() noexcept {
            if (mapping_ != nullptr) {
                (void)::munmap(mapping_, size_);
                mapping_ = nullptr;
                size_ = 0;
            }
        }

    private:
        void* mapping_ = nullptr;
        std::size_t size_ = 0;
    };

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

    std::uint64_t scan_directory_entries(const std::filesystem::path& dir,
                                         std::vector<DirEntryInfo>* out_entries) noexcept {
        contract_assert(t_disk_cache_mu_depth == 0);
        std::error_code error;
        std::uint64_t total = 0;
        for (const auto& directory_entry : std::filesystem::directory_iterator(dir, error)) {
            if (error || !directory_entry.is_regular_file(error))
                continue;
            const auto name = directory_entry.path().filename().string();
            if (name.empty() || name.starts_with('.'))
                continue;
            const auto size = static_cast<std::uint64_t>(directory_entry.file_size(error));
            if (error)
                continue;
            total += size;
            if (out_entries != nullptr) {
                const auto mtime = directory_entry.last_write_time(error);
                if (!error)
                    out_entries->push_back(DirEntryInfo{directory_entry.path(), size, mtime});
            }
        }
        return total;
    }


    constexpr std::uint32_t kReconcileEveryStores = 128;

    void upsert_ledger_entry(std::vector<DirEntryInfo>& entries, DirEntryInfo entry) {
        for (auto& existing : entries) {
            if (existing.path == entry.path) {
                existing = std::move(entry);
                return;
            }
        }
        entries.push_back(std::move(entry));
    }

    void erase_ledger_entry(std::vector<DirEntryInfo>& entries, const std::filesystem::path& path) {
        std::erase_if(entries, [&](const DirEntryInfo& entry) { return entry.path == path; });
    }

    std::uint64_t ledger_bytes(const std::vector<DirEntryInfo>& entries) noexcept {
        std::uint64_t total = 0;
        for (const auto& entry : entries)
            total += entry.size;
        return total;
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
            if (escape)
                escape = false;
            else if (character == '\\')
                escape = true;
            else if (character == '"')
                in_string = false;
            continue;
        }
        if (character == '"') {
            if (pending_space && !out.empty() && out.back() != '(')
                out.push_back(' ');
            pending_space = false;
            in_string = true;
            out.push_back(character);
            continue;
        }
        if (character == ' ' || character == '\t' || character == '\n' || character == '\r') {
            pending_space = !out.empty();
            continue;
        }
        if (character == '(' || character == ')') {
            if (character == '(' && pending_space && !out.empty() && out.back() != '(')
                out.push_back(' ');
            pending_space = false;
            out.push_back(character);
            continue;
        }
        if (pending_space && !out.empty() && out.back() != '(')
            out.push_back(' ');
        pending_space = false;
        out.push_back(character);
    }
    return out;
}

std::uint64_t compute_key(const KeyInputs& inputs) noexcept {
    std::uint64_t hash = ::aura::compiler::hash::kFnvOffsetBasis;
    const auto mix_field = [&](std::string_view field) {
        mix_bytes(hash, field);
        const char separator = '\x1f';
        mix_bytes(hash, std::string_view(&separator, 1));
    };
    mix_field(inputs.ast_canonical);
    mix_field(inputs.dependency_fingerprint);
    mix_field(inputs.profile_summary);
    mix_field(inputs.target_triple);
    mix_field(inputs.cpu_features);
    mix_field(inputs.build_id);
    mix_field(inputs.llvm_version);
    std::string numbers;
    put32(numbers, inputs.tier);
    put32(numbers, inputs.abi_version);
    put32(numbers, inputs.config_bits);
    mix_field(numbers);
    // Issue #6168: mix the function-level hashes only when supplied so
    // legacy single-key callers keep their historical key values.
    if (inputs.interface_hash != 0 || inputs.body_hash != 0) {
        std::string hashes;
        put64(hashes, inputs.interface_hash);
        put64(hashes, inputs.body_hash);
        mix_field(hashes);
    }
    return hash;
}

DiskCache::DiskCache(std::filesystem::path dir, std::uint64_t max_bytes)
    : dir_(std::move(dir))
    , max_bytes_(max_bytes) {}

DiskCache::~DiskCache() {
    {
        const std::scoped_lock lock(async_mu_);
        async_stop_ = true;
        async_order_.clear();
        async_pending_.clear();
    }
    async_cv_.notify_all();
    async_idle_cv_.notify_all();
    if (async_thread_.joinable())
        async_thread_.join();
}

std::uint64_t DiskCache::accounted_bytes() const noexcept {
    const ScopedMuLock lock(mu_);
    return accounted_bytes_;
}

Stats DiskCache::stats() const noexcept {
    const ScopedMuLock lock(mu_);
    return stats_;
}

void DiskCache::reset_stats_for_test() noexcept {
    const ScopedMuLock lock(mu_);
    stats_ = {};
    stats_.bytes = accounted_bytes_;
}

void DiskCache::ensure_ledger_initialized_unlocked() noexcept {
    contract_assert(t_disk_cache_mu_depth == 0);
    if (max_bytes_ == 0)
        return;
    {
        const ScopedMuLock lock(mu_);
        if (ledger_initialized_ || ledger_init_in_progress_)
            return;
        ledger_init_in_progress_ = true;
        write_delta_during_init_ = 0;
    }
    std::vector<DirEntryInfo> scanned;
    const std::uint64_t scanned_total = scan_directory_entries(dir_, &scanned);
    {
        const ScopedMuLock lock(mu_);
        accounted_bytes_ = scanned_total + write_delta_during_init_;
        write_delta_during_init_ = 0;
        stats_.bytes = accounted_bytes_;
        ledger_entries_ = std::move(scanned);
        for (auto& pending : ledger_pending_)
            upsert_ledger_entry(ledger_entries_, std::move(pending));
        ledger_pending_.clear();
        for (const auto& removed : ledger_pending_removed_)
            erase_ledger_entry(ledger_entries_, removed);
        ledger_pending_removed_.clear();
        ledger_index_ready_ = true;
        ledger_initialized_ = true;
        ledger_init_in_progress_ = false;
    }
}

template <EvictionOrderPolicy OrderPolicy>
std::uint64_t DiskCache::evict_to_limit_unlocked(OrderPolicy order) noexcept {
    contract_assert(t_disk_cache_mu_depth == 0);
    if (max_bytes_ == 0)
        return 0;
    {
        const ScopedMuLock lock(mu_);
        if (eviction_in_progress_)
            return 0;
        eviction_in_progress_ = true;
        write_delta_during_evict_ = 0;
    }

    std::uint64_t total = 0;
    for (int attempt = 0; attempt < kMaxEvictionRetries; ++attempt) {
        std::vector<DirEntryInfo> entries;
        bool indexed = false;
        {
            const ScopedMuLock lock(mu_);
            if (ledger_index_ready_) {
                entries = ledger_entries_;
                indexed = true;
            }
        }
        if (indexed) {
            total = ledger_bytes(entries);
        } else {
            total = scan_directory_entries(dir_, &entries);
        }
        std::vector<std::filesystem::path> removed_paths;
        std::uint64_t removed_count = 0;
        if (total > max_bytes_) {
            std::sort(entries.begin(), entries.end(), order);
            for (const auto& entry : entries) {
                if (total <= max_bytes_)
                    break;
                std::error_code remove_error;
                if (std::filesystem::remove(entry.path, remove_error)) {
                    total = total >= entry.size ? (total - entry.size) : 0;
                    ++removed_count;
                    removed_paths.push_back(entry.path);
                }
            }
        }
        bool need_retry = false;
        {
            const ScopedMuLock lock(mu_);
            if (!indexed)
                ++stats_.dir_scans;
            stats_.evictions += removed_count;
            const std::uint64_t concurrent_delta = write_delta_during_evict_;
            write_delta_during_evict_ = 0;
            if (indexed) {
                for (const auto& removed_path : removed_paths)
                    erase_ledger_entry(ledger_entries_, removed_path);
                // Concurrent stores already updated ledger_entries_, so the
                // index sum is the live local total.
                accounted_bytes_ = ledger_bytes(ledger_entries_);
            } else {
                accounted_bytes_ = total + concurrent_delta;
            }
            stats_.bytes = accounted_bytes_;
            ledger_initialized_ = true;
            if (accounted_bytes_ > max_bytes_ && attempt + 1 < kMaxEvictionRetries)
                need_retry = true;
            else
                eviction_in_progress_ = false;
        }
        if (!need_retry)
            break;
    }
    return total;
}

bool DiskCache::store_record(std::uint64_t key, std::string_view payload, std::uint32_t flags,
                             bool cacheable, const char* extension, bool is_async_seed) {
    contract_assert(t_disk_cache_mu_depth == 0);
    if (!cacheable) {
        const ScopedMuLock lock(mu_);
        ++stats_.not_cacheable;
        return false;
    }
    if (max_bytes_ == 0)
        return false;
    std::error_code error;
    std::filesystem::create_directories(dir_, error);
    if (error)
        return false;
    const std::string dir_string = dir_.string();
    (void)::chmod(dir_string.c_str(), 0700);

    ensure_ledger_initialized_unlocked();

    const auto target = dir_ / (hex_key(key) + extension);
    std::error_code prev_error;
    std::uint64_t prev_size = 0;
    if (std::filesystem::is_regular_file(target, prev_error) && !prev_error) {
        const auto existing = std::filesystem::file_size(target, prev_error);
        if (!prev_error)
            prev_size = static_cast<std::uint64_t>(existing);
    }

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

    const std::uint64_t new_size = header.size() + payload.size();
    std::error_code mtime_error;
    const auto written_mtime = std::filesystem::last_write_time(target, mtime_error);
    DirEntryInfo written{target, new_size,
                         mtime_error ? std::filesystem::file_time_type{} : written_mtime};
    bool need_evict = false;
    bool reconcile = false;
    {
        const ScopedMuLock lock(mu_);
        ++stats_.writes;
        if (ledger_index_ready_)
            upsert_ledger_entry(ledger_entries_, written);
        if (!ledger_index_ready_ ? ledger_init_in_progress_ : ledger_reconcile_in_progress_)
            upsert_ledger_entry(ledger_pending_, std::move(written));
        ++stores_since_reconcile_;
        if (stores_since_reconcile_ >= kReconcileEveryStores) {
            stores_since_reconcile_ = 0;
            reconcile = ledger_index_ready_;
        }
        if (flags == kFlagProfileSeed) {
            if (is_async_seed)
                ++stats_.seed_async_writes;
            else
                ++stats_.seed_sync_writes;
        }
        if (new_size >= prev_size) {
            const std::uint64_t delta = new_size - prev_size;
            accounted_bytes_ += delta;
            if (ledger_init_in_progress_)
                write_delta_during_init_ += delta;
            if (eviction_in_progress_)
                write_delta_during_evict_ += delta;
        } else {
            const std::uint64_t shrink = prev_size - new_size;
            accounted_bytes_ = accounted_bytes_ >= shrink ? (accounted_bytes_ - shrink) : 0;
        }
        stats_.bytes = accounted_bytes_;
        need_evict = accounted_bytes_ > max_bytes_ && !eviction_in_progress_;
    }
    if (reconcile) {
        // Other processes may have added or removed files. Refresh the
        // index occasionally instead of scanning on every write. Writes
        // that land while the scan runs are replayed from ledger_pending_.
        {
            const ScopedMuLock lock(mu_);
            if (ledger_reconcile_in_progress_)
                reconcile = false;
            else
                ledger_reconcile_in_progress_ = true;
        }
    }
    if (reconcile) {
        std::vector<DirEntryInfo> scanned;
        (void)scan_directory_entries(dir_, &scanned);
        const ScopedMuLock lock(mu_);
        ++stats_.dir_scans;
        ledger_entries_ = std::move(scanned);
        for (auto& pending : ledger_pending_)
            upsert_ledger_entry(ledger_entries_, std::move(pending));
        ledger_pending_.clear();
        for (const auto& removed : ledger_pending_removed_)
            erase_ledger_entry(ledger_entries_, removed);
        ledger_pending_removed_.clear();
        ledger_reconcile_in_progress_ = false;
        accounted_bytes_ = ledger_bytes(ledger_entries_);
        stats_.bytes = accounted_bytes_;
        need_evict = accounted_bytes_ > max_bytes_ && !eviction_in_progress_;
    }
    if (need_evict)
        (void)evict_to_limit_unlocked();
    return true;
}

bool DiskCache::read_record(std::string& payload, std::uint64_t key, const char* extension,
                            std::uint32_t expected_flags) {
    const auto path = dir_ / (hex_key(key) + extension);
    // Issue #6168: immutable records are read via read-only MAP_SHARED mmap
    // so worker processes share the machine-code pages instead of copying
    // every artifact through ifstream.
    MappedReadOnlyFile mapped;
    if (!mapped.open(path)) {
        const ScopedMuLock lock(mu_);
        ++stats_.misses;
        ::aura::compiler::adaptive::note_disk_miss();
        return false;
    }
    const std::size_t file_size = mapped.size();
    const std::string_view view =
        mapped.data() != nullptr
            ? std::string_view(reinterpret_cast<const char*>(mapped.data()), file_size)
            : std::string_view();
    bool corrupt = file_size < kHeaderSize || view.substr(0, kMagic.size()) != kMagic;
    std::uint32_t flags = 0;
    std::uint32_t payload_len = 0;
    std::uint64_t file_key = 0;
    std::uint64_t checksum = 0;
    std::string_view body;
    if (!corrupt) {
        const std::span<const unsigned char> data(mapped.data(), file_size);
        const std::uint32_t version = get32(data, 8);
        flags = get32(data, 12);
        file_key = get64(data, ::aura::scale::kBits16);
        payload_len = get32(data, ::aura::scale::kTwentyFour);
        checksum = get64(data, ::aura::scale::kTwentyEight);
        if (version != kFormatVersion || file_key != key ||
            payload_len != file_size - kHeaderSize) {
            corrupt = true;
        } else {
            body = view.substr(kHeaderSize, payload_len);
            std::uint64_t calc = ::aura::compiler::hash::kFnvOffsetBasis;
            mix_bytes(calc, view.substr(0, 8));
            mix_bytes(calc, view.substr(8, ::aura::scale::kTwenty));
            mix_bytes(calc, body);
            if (calc != checksum)
                corrupt = true;
        }
    }
    if (corrupt || flags != expected_flags) {
        mapped.reset();
        std::error_code remove_error;
        const bool removed = std::filesystem::remove(path, remove_error);
        const ScopedMuLock lock(mu_);
        if (removed) {
            const auto removed_size = static_cast<std::uint64_t>(file_size);
            accounted_bytes_ =
                accounted_bytes_ >= removed_size ? (accounted_bytes_ - removed_size) : 0;
            stats_.bytes = accounted_bytes_;
            erase_ledger_entry(ledger_entries_, path);
            erase_ledger_entry(ledger_pending_, path);
            if (ledger_init_in_progress_ || ledger_reconcile_in_progress_)
                ledger_pending_removed_.push_back(path);
        }
        ++stats_.corrupt;
        ++stats_.misses;
        ::aura::compiler::adaptive::note_disk_corrupt();
        ::aura::compiler::adaptive::note_disk_miss();
        return false;
    }
    payload.assign(body.data(), body.size());
    const ScopedMuLock lock(mu_);
    ++stats_.hits;
    ::aura::compiler::adaptive::note_disk_hit();
    return true;
}

bool DiskCache::lookup(std::uint64_t key, std::string& artifact) {
    return read_record(artifact, key, ".auc", 0);
}

bool DiskCache::store(std::uint64_t key, std::string_view artifact, bool cacheable) {
    return store_record(key, artifact, 0, cacheable, ".auc", false);
}

bool DiskCache::lookup_profile_seed(std::uint64_t key, std::string& profile_seed) {
    return read_record(profile_seed, key, ".seed", kFlagProfileSeed);
}

bool DiskCache::store_profile_seed(std::uint64_t key, std::string_view profile_seed) {
    return store_record(key, profile_seed, kFlagProfileSeed, true, ".seed", false);
}

std::uint64_t compute_hot_seed_key(std::string_view fn_name, std::uint32_t config_bits) noexcept {
    KeyInputs inputs;
    inputs.ast_canonical = fn_name;
    inputs.dependency_fingerprint = "hot-seed-v1";
    inputs.profile_summary = "prewarm";
    inputs.tier = 1;
    inputs.build_id = "aura-adaptive";
    inputs.abi_version = 4;
    inputs.config_bits = config_bits;
    return compute_key(inputs);
}

bool DiskCache::has_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits) {
    if (fn_name.empty() || max_bytes_ == 0)
        return false;
    const auto key = compute_hot_seed_key(fn_name, config_bits);
    {
        const ScopedMuLock lock(mu_);
        if (const auto found_it = hot_seed_memo_.find(key); found_it != hot_seed_memo_.end()) {
            if (found_it->second.exists)
                ++stats_.prewarm_seed_hits;
            return found_it->second.exists;
        }
    }
    std::string seed;
    const bool found = lookup_profile_seed(key, seed);
    const std::uint64_t content_hash = found ? fnv1a_64(seed) : 0;
    {
        const ScopedMuLock lock(mu_);
        if (hot_seed_memo_.size() >= kMaxSeedMemoEntries && !hot_seed_memo_.contains(key))
            hot_seed_memo_.clear();
        hot_seed_memo_[key] = HotSeedMemoEntry{found, found, content_hash};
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
    const std::uint64_t content_hash = fnv1a_64(profile_desc);
    {
        const ScopedMuLock lock(mu_);
        if (const auto found_it = hot_seed_memo_.find(key);
            found_it != hot_seed_memo_.end() && found_it->second.exists &&
            found_it->second.has_hash && found_it->second.content_hash == content_hash) {
            ++stats_.seed_dedup_skips;
            return true;
        }
    }
    const bool stored = store_profile_seed(key, profile_desc);
    if (stored) {
        const ScopedMuLock lock(mu_);
        if (hot_seed_memo_.size() >= kMaxSeedMemoEntries && !hot_seed_memo_.contains(key))
            hot_seed_memo_.clear();
        hot_seed_memo_[key] = HotSeedMemoEntry{true, true, content_hash};
    }
    return stored;
}

bool DiskCache::enqueue_seed_task(std::uint64_t key, std::string_view payload) {
    contract_assert(t_disk_cache_mu_depth == 0);
    bool dropped = false;
    {
        const std::scoped_lock lock(async_mu_);
        if (async_stop_)
            return false;
        if (const auto existing = async_pending_.find(key); existing != async_pending_.end()) {
            existing->second.assign(payload.data(), payload.size());
            async_cv_.notify_one();
            return true;
        }
        if (async_order_.size() >= kMaxAsyncSeedQueue) {
            dropped = true;
        } else {
            async_order_.push_back(key);
            async_pending_.emplace(key, std::string(payload));
            if (!async_started_) {
                async_started_ = true;
                async_thread_ = std::thread(&DiskCache::async_worker_loop, this);
            }
            async_cv_.notify_one();
            return true;
        }
    }
    if (dropped) {
        const ScopedMuLock lock(mu_);
        ++stats_.seed_async_drops;
    }
    return false;
}

void DiskCache::async_worker_loop() noexcept {
    while (true) {
        std::uint64_t key = 0;
        std::string payload;
        {
            std::unique_lock lock(async_mu_);
            async_cv_.wait(lock, [&] { return async_stop_ || !async_order_.empty(); });
            if (async_stop_)
                break;
            key = async_order_.front();
            async_order_.pop_front();
            const auto found_it = async_pending_.find(key);
            if (found_it == async_pending_.end())
                continue;
            payload = std::move(found_it->second);
            async_pending_.erase(found_it);
            async_in_flight_ = true;
        }
        (void)store_record(key, payload, kFlagProfileSeed, true, ".seed", true);
        {
            const std::scoped_lock lock(async_mu_);
            async_in_flight_ = false;
            if (async_order_.empty())
                async_idle_cv_.notify_all();
        }
    }
}

bool DiskCache::enqueue_profile_seed(std::uint64_t key, std::string_view profile_seed) {
    if (max_bytes_ == 0)
        return false;
    const std::uint64_t content_hash = fnv1a_64(profile_seed);
    {
        const ScopedMuLock lock(mu_);
        if (const auto found_it = seed_memo_.find(key);
            found_it != seed_memo_.end() && found_it->second == content_hash) {
            ++stats_.seed_dedup_skips;
            return true;
        }
    }
    const bool enqueued = enqueue_seed_task(key, profile_seed);
    if (enqueued) {
        const ScopedMuLock lock(mu_);
        if (seed_memo_.size() >= kMaxSeedMemoEntries && !seed_memo_.contains(key))
            seed_memo_.clear();
        seed_memo_[key] = content_hash;
    }
    return enqueued;
}

bool DiskCache::enqueue_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits,
                                         std::string_view profile_desc) {
    if (fn_name.empty() || max_bytes_ == 0)
        return false;
    const auto key = compute_hot_seed_key(fn_name, config_bits);
    const std::uint64_t content_hash = fnv1a_64(profile_desc);
    {
        const ScopedMuLock lock(mu_);
        if (const auto found_it = hot_seed_memo_.find(key);
            found_it != hot_seed_memo_.end() && found_it->second.exists &&
            found_it->second.has_hash && found_it->second.content_hash == content_hash) {
            ++stats_.seed_dedup_skips;
            return true;
        }
    }
    const bool enqueued = enqueue_seed_task(key, profile_desc);
    if (enqueued) {
        const ScopedMuLock lock(mu_);
        if (hot_seed_memo_.size() >= kMaxSeedMemoEntries && !hot_seed_memo_.contains(key))
            hot_seed_memo_.clear();
        hot_seed_memo_[key] = HotSeedMemoEntry{true, true, content_hash};
    }
    return enqueued;
}

void DiskCache::flush_async_writes() {
    std::unique_lock lock(async_mu_);
    async_idle_cv_.wait(lock,
                        [&] { return async_stop_ || (async_order_.empty() && !async_in_flight_); });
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

namespace {
    constexpr std::array<char, 8> kCodeCacheMagic = {'A', 'U', 'R', 'A', 'C', 'O', 'D', '1'};
    constexpr std::uint32_t kCodeCacheFormatVersion = 1;
    constexpr std::uint32_t kCodeCacheHeaderSize = 96;
    constexpr std::uint32_t kCodeCacheFlagsNone = 0;
    constexpr std::size_t kCodeCacheHeaderBytes = 96;

    enum class CodeCacheMissKind : std::uint8_t {
        Plain = 0,
        Corrupt = 1,
        VersionMismatch = 2,
    };

    struct CodeCacheFileHeader {
        std::array<char, 8> magic{};
        std::uint32_t version = 0;
        std::uint32_t header_size = 0;
        std::uint32_t abi_version = 0;
        std::uint32_t flags = 0;
        std::uint64_t key = 0;
        std::uint64_t interface_hash = 0;
        std::uint64_t body_hash = 0;
        std::uint64_t llvm_version_hash = 0;
        std::uint64_t cpu_features_hash = 0;
        std::uint64_t target_triple_hash = 0;
        std::uint64_t payload_size = 0;
        std::uint64_t content_checksum = 0;
        std::uint64_t reserved = 0;
    };
    static_assert(sizeof(CodeCacheFileHeader) == kCodeCacheHeaderBytes);
    static_assert(std::is_trivially_copyable_v<CodeCacheFileHeader>);

    [[nodiscard]] std::uint64_t code_cache_checksum(const CodeCacheFileHeader& header,
                                                    std::span<const unsigned char> payload) {
        CodeCacheFileHeader copy = header;
        copy.content_checksum = 0;
        std::uint64_t checksum = ::aura::compiler::hash::kFnvOffsetBasis;
        const auto header_bytes = std::span<const unsigned char>(
            reinterpret_cast<const unsigned char*>(&copy), sizeof(copy));
        mix_bytes(checksum, std::string_view(reinterpret_cast<const char*>(header_bytes.data()),
                                             header_bytes.size()));
        if (!payload.empty()) {
            mix_bytes(checksum, std::string_view(reinterpret_cast<const char*>(payload.data()),
                                                 payload.size()));
        }
        return checksum;
    }

    [[nodiscard]] std::string_view code_cache_target_triple() noexcept {
#if defined(__aarch64__)
        return "aarch64-linux-gnu";
#elif defined(__x86_64__)
        return "x86_64-linux-gnu";
#else
        return "unknown-linux-gnu";
#endif
    }

    [[nodiscard]] std::string_view code_cache_cpu_features() noexcept {
        const char* env = std::getenv("AURA_CODE_CACHE_CPU_FEATURES");
        if (env != nullptr && *env != '\0')
            return env;
#if defined(__aarch64__) && defined(__ARM_NEON)
        return "aarch64+neon";
#elif defined(__aarch64__)
        return "aarch64";
#elif defined(__x86_64__) && defined(__AVX2__)
        return "x86_64+avx2";
#elif defined(__x86_64__)
        return "x86_64";
#else
        return "generic";
#endif
    }
} // namespace

extern "C" const char* aura_jit_llvm_version_tag() __attribute__((weak));

const char* code_cache_llvm_version() noexcept {
    if (aura_jit_llvm_version_tag != nullptr) {
        const char* version = aura_jit_llvm_version_tag();
        if (version != nullptr && *version != '\0')
            return version;
    }
    return "unknown";
}

CodeCacheCompat current_code_cache_compat() noexcept {
    CodeCacheCompat compat;
    compat.abi_version = kCodeCacheAbiVersion;
    compat.llvm_version_hash = fnv1a_64(code_cache_llvm_version());
    compat.cpu_features_hash = fnv1a_64(code_cache_cpu_features());
    compat.target_triple_hash = fnv1a_64(code_cache_target_triple());
    return compat;
}

bool mmap_code_cache_enabled() noexcept {
    const char* raw = std::getenv("AURA_JIT_SHARED_CODE");
    if (raw != nullptr && std::string_view(raw) == "0")
        return false;
    return disk_cache_enabled();
}

MmapCodeCache::MmapCodeCache(std::filesystem::path dir, std::size_t max_bytes)
    : dir_(std::move(dir))
    , max_bytes_(max_bytes) {}

MmapCodeCacheStats MmapCodeCache::stats() const noexcept {
    const std::scoped_lock<std::mutex> lock(mu_);
    return stats_;
}

void MmapCodeCache::reset_stats_for_test() noexcept {
    const std::scoped_lock<std::mutex> lock(mu_);
    stats_ = {};
}

bool MmapCodeCache::lookup(const CodeCacheKey& key, const CodeCacheCompat& compat,
                           std::string& out_object) noexcept {
    const auto record = [&](CodeCacheMissKind kind) noexcept {
        const std::scoped_lock<std::mutex> lock(mu_);
        ++stats_.misses;
        if (kind == CodeCacheMissKind::Corrupt)
            ++stats_.corrupt;
        else if (kind == CodeCacheMissKind::VersionMismatch)
            ++stats_.version_mismatch;
    };
    // Issue #6236(a): catch allocation/filesystem exceptions so noexcept lookup
    // degrades cleanly to a cache miss instead of calling std::terminate().
    try {
        const auto path = dir_ / (hex_key(key.cache_key) + ".ausc");
        MappedReadOnlyFile mapped;
        if (!mapped.open(path)) {
            record(CodeCacheMissKind::Plain);
            return false;
        }
        const std::size_t file_size = mapped.size();
        if (file_size < kCodeCacheHeaderBytes || mapped.data() == nullptr) {
            record(CodeCacheMissKind::Corrupt);
            return false;
        }
        const auto bytes = std::span<const unsigned char>(mapped.data(), file_size);
        CodeCacheFileHeader header{};
        std::memcpy(&header, bytes.data(), sizeof(header));
        if (header.magic != kCodeCacheMagic || header.version != kCodeCacheFormatVersion ||
            header.header_size != kCodeCacheHeaderSize || header.flags != kCodeCacheFlagsNone) {
            record(CodeCacheMissKind::Corrupt);
            return false;
        }
        if (header.key != key.cache_key || header.interface_hash != key.interface_hash ||
            header.body_hash != key.body_hash) {
            record(CodeCacheMissKind::Plain);
            return false;
        }
        const auto payload = bytes.subspan(kCodeCacheHeaderBytes);
        if (header.payload_size != payload.size()) {
            record(CodeCacheMissKind::Corrupt);
            return false;
        }
        if (header.abi_version != compat.abi_version ||
            header.llvm_version_hash != compat.llvm_version_hash ||
            header.cpu_features_hash != compat.cpu_features_hash ||
            header.target_triple_hash != compat.target_triple_hash) {
            record(CodeCacheMissKind::VersionMismatch);
            return false;
        }
        if (code_cache_checksum(header, payload) != header.content_checksum) {
            record(CodeCacheMissKind::Corrupt);
            return false;
        }
        out_object.assign(reinterpret_cast<const char*>(payload.data()), payload.size());
        {
            const std::scoped_lock<std::mutex> lock(mu_);
            ++stats_.hits;
        }
        return true;
    } catch (const std::bad_alloc&) {
        out_object.clear();
        record(CodeCacheMissKind::Plain);
        return false;
    } catch (const std::length_error&) {
        out_object.clear();
        record(CodeCacheMissKind::Plain);
        return false;
    } catch (const std::filesystem::filesystem_error&) {
        out_object.clear();
        record(CodeCacheMissKind::Plain);
        return false;
    }
}

bool MmapCodeCache::store(const CodeCacheKey& key, const CodeCacheCompat& compat,
                          std::string_view object_bytes) {
    std::error_code error;
    std::filesystem::create_directories(dir_, error);
    if (error)
        return false;
    const std::string dir_string = dir_.string();
    (void)::chmod(dir_string.c_str(), 0700);
    const auto target = dir_ / (hex_key(key.cache_key) + ".ausc");
    static std::atomic<std::uint64_t> nonce{0};
    const auto temp =
        dir_ / ("." + hex_key(key.cache_key) + ".ausc.tmp." + std::to_string(::getpid()) + "." +
                std::to_string(nonce.fetch_add(1, std::memory_order_relaxed)));
    CodeCacheFileHeader header{};
    header.magic = kCodeCacheMagic;
    header.version = kCodeCacheFormatVersion;
    header.header_size = kCodeCacheHeaderSize;
    header.abi_version = compat.abi_version;
    header.flags = kCodeCacheFlagsNone;
    header.key = key.cache_key;
    header.interface_hash = key.interface_hash;
    header.body_hash = key.body_hash;
    header.llvm_version_hash = compat.llvm_version_hash;
    header.cpu_features_hash = compat.cpu_features_hash;
    header.target_triple_hash = compat.target_triple_hash;
    header.payload_size = object_bytes.size();
    const auto payload = std::span<const unsigned char>(
        reinterpret_cast<const unsigned char*>(object_bytes.data()), object_bytes.size());
    header.content_checksum = code_cache_checksum(header, payload);
    std::ofstream output(temp, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!output)
        return false;
    output.write(reinterpret_cast<const char*>(&header), sizeof(header));
    if (!object_bytes.empty())
        output.write(object_bytes.data(), static_cast<std::streamsize>(object_bytes.size()));
    output.flush();
    const bool success = output.good();
    output.close();
    (void)::chmod(temp.c_str(), 0600);
    if (!success) {
        (void)::unlink(temp.c_str());
        return false;
    }
    if (std::rename(temp.c_str(), target.c_str()) != 0) {
        (void)::unlink(temp.c_str());
        return false;
    }
    std::error_code mtime_error;
    const auto written_mtime = std::filesystem::last_write_time(target, mtime_error);
    const auto written_size =
        static_cast<std::uint64_t>(kCodeCacheHeaderBytes + object_bytes.size());
    {
        const std::scoped_lock<std::mutex> lock(mu_);
        ++stats_.writes;
        stats_.bytes += written_size;
        if (reconcile_in_progress_) {
            upsert_ledger_entry(
                index_pending_,
                DirEntryInfo{target, written_size,
                             mtime_error ? std::filesystem::file_time_type{} : written_mtime});
        }
        if (index_ready_) {
            std::uint64_t previous = 0;
            for (const auto& entry : index_) {
                if (entry.path == target) {
                    previous = entry.size;
                    break;
                }
            }
            upsert_ledger_entry(index_, DirEntryInfo{target, written_size,
                                                     mtime_error ? std::filesystem::file_time_type{}
                                                                 : written_mtime});
            indexed_bytes_ = indexed_bytes_ >= previous ? indexed_bytes_ - previous : 0;
            indexed_bytes_ += written_size;
        }
    }
    // Issue #6236(b): enforce max_bytes_ quota on shared .ausc directory.
    if (max_bytes_ > 0)
        evict_if_needed(target);
    return true;
}

void MmapCodeCache::evict_if_needed(const std::filesystem::path& keep_path) {
    if (max_bytes_ == 0)
        return;
    bool need_scan = false;
    {
        const std::scoped_lock<std::mutex> lock(mu_);
        if (!index_ready_) {
            need_scan = !reconcile_in_progress_;
        } else {
            ++stores_since_reconcile_;
            if (stores_since_reconcile_ >= kReconcileEveryStores) {
                stores_since_reconcile_ = 0;
                need_scan = !reconcile_in_progress_;
            }
        }
        if (need_scan)
            reconcile_in_progress_ = true;
    }
    if (need_scan) {
        std::vector<DirEntryInfo> scanned;
        std::uint64_t scanned_total = 0;
        std::error_code dir_ec;
        for (const auto& item : std::filesystem::directory_iterator(dir_, dir_ec)) {
            if (dir_ec)
                break;
            if (!item.is_regular_file(dir_ec) || dir_ec)
                continue;
            const auto name = item.path().filename().string();
            // Skip temporary files being written by concurrent processes.
            if (name.empty() || name[0] == '.' || item.path().extension() != ".ausc")
                continue;
            const auto file_sz = item.file_size(dir_ec);
            if (dir_ec)
                continue;
            const auto mtime = item.last_write_time(dir_ec);
            if (dir_ec)
                continue;
            scanned_total += file_sz;
            scanned.push_back(
                DirEntryInfo{item.path(), static_cast<std::uint64_t>(file_sz), mtime});
        }
        const std::scoped_lock<std::mutex> lock(mu_);
        index_ = std::move(scanned);
        for (auto& pending : index_pending_)
            upsert_ledger_entry(index_, std::move(pending));
        index_pending_.clear();
        for (const auto& removed : index_pending_removed_)
            erase_ledger_entry(index_, removed);
        index_pending_removed_.clear();
        indexed_bytes_ = ledger_bytes(index_);
        index_ready_ = true;
        reconcile_in_progress_ = false;
        ++stats_.dir_scans;
    }

    std::vector<DirEntryInfo> entries;
    std::uint64_t total_bytes = 0;
    {
        const std::scoped_lock<std::mutex> lock(mu_);
        if (indexed_bytes_ <= max_bytes_)
            return;
        entries = index_;
        total_bytes = indexed_bytes_;
    }
    std::sort(entries.begin(), entries.end(), [](const DirEntryInfo& lhs, const DirEntryInfo& rhs) {
        return lhs.mtime < rhs.mtime;
    });
    std::vector<std::filesystem::path> removed_paths;
    std::uint64_t removed_bytes = 0;
    std::uint64_t evicted = 0;
    for (const auto& entry : entries) {
        if (total_bytes <= max_bytes_)
            break;
        if (entry.path == keep_path)
            continue;
        std::error_code rm_ec;
        if (std::filesystem::remove(entry.path, rm_ec) && !rm_ec) {
            total_bytes = total_bytes >= entry.size ? total_bytes - entry.size : 0;
            removed_bytes += entry.size;
            removed_paths.push_back(entry.path);
            ++evicted;
        }
    }
    if (evicted > 0) {
        const std::scoped_lock<std::mutex> lock(mu_);
        for (const auto& removed_path : removed_paths) {
            erase_ledger_entry(index_, removed_path);
            if (reconcile_in_progress_)
                index_pending_removed_.push_back(removed_path);
        }
        indexed_bytes_ = indexed_bytes_ >= removed_bytes ? indexed_bytes_ - removed_bytes : 0;
        stats_.evictions += evicted;
    }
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
        const auto megabytes = env_size_mb("AURA_JIT_CACHE_MB", ::aura::scale::kBits64);
        return DiskCache(std::move(dir), megabytes * 1024ull * 1024ull);
    }();
    return cache;
}

MmapCodeCache& global_mmap_code_cache() {
    static MmapCodeCache cache = [] {
        const auto base = global_disk_cache().directory();
        const auto megabytes = env_size_mb("AURA_JIT_CACHE_MB", ::aura::scale::kBits64);
        return MmapCodeCache(base / "shared-code", megabytes * 1024ull * 1024ull);
    }();
    return cache;
}

} // namespace aura::compiler::jit_cache
