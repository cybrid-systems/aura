// jit_disk_cache.hh - Issue #6036 (adaptive compilation P12): persistent
// compiled-unit cache key, file format and validation. Issue #6037 (P13)
// adds profile-seed records consumed on a cold start. Issue #6158 adds
// in-memory byte accounting, off-lock LRU eviction, hot-seed deduplication,
// and asynchronous .seed persistence so eval/tick threads never perform
// synchronous disk writes or locked directory scans.
#ifndef AURA_COMPILER_JIT_DISK_CACHE_HH
#define AURA_COMPILER_JIT_DISK_CACHE_HH

#include <atomic>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__clang__)
#ifndef contract_assert
#define contract_assert(expr) ((void)0)
#endif
#ifndef pre
#define pre(...)
#endif
#ifndef post
#define post(...)
#endif
#endif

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
    // Issue #6168: function-level two-level incremental hashes.
    std::uint64_t interface_hash = 0;
    std::uint64_t body_hash = 0;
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
    // Issue #6158 observability counters.
    std::uint64_t dir_scans = 0;
    std::uint64_t locked_scan_ns = 0;
    std::uint64_t seed_sync_writes = 0;
    std::uint64_t seed_async_writes = 0;
    std::uint64_t seed_dedup_skips = 0;
    std::uint64_t seed_async_drops = 0;
};

struct DirEntryInfo {
    std::filesystem::path path;
    std::uint64_t size = 0;
    std::filesystem::file_time_type mtime{};
};

template <typename Policy>
concept EvictionOrderPolicy =
    requires(const Policy& policy, const DirEntryInfo& lhs, const DirEntryInfo& rhs) {
        { policy(lhs, rhs) } -> std::convertible_to<bool>;
    };

struct LruMtimeOrder {
    [[nodiscard]] bool operator()(const DirEntryInfo& lhs, const DirEntryInfo& rhs) const noexcept {
        return lhs.mtime < rhs.mtime;
    }
};

static_assert(EvictionOrderPolicy<LruMtimeOrder>);

class DiskCache {
public:
    static constexpr std::size_t kMaxAsyncSeedQueue = 256;
    static constexpr std::size_t kMaxSeedMemoEntries = 4096;

    explicit DiskCache(std::filesystem::path dir,
                       std::uint64_t max_bytes = 64ull * 1024ull * 1024ull);
    ~DiskCache();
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

    // Issue #6158: asynchronous .seed persistence for eval/tick threads.
    // Returns true if deduplicated or enqueued; false if disabled or dropped.
    bool enqueue_profile_seed(std::uint64_t key, std::string_view profile_seed);
    bool enqueue_hot_profile_seed(std::string_view fn_name, std::uint32_t config_bits,
                                  std::string_view profile_desc);
    // Waits until all currently queued async .seed writes complete.
    void flush_async_writes();

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return dir_; }
    [[nodiscard]] std::uint64_t max_bytes() const noexcept { return max_bytes_; }
    [[nodiscard]] std::uint64_t accounted_bytes() const noexcept;
    [[nodiscard]] Stats stats() const noexcept;
    void reset_stats_for_test() noexcept;

private:
    struct HotSeedMemoEntry {
        bool exists = false;
        bool has_hash = false;
        std::uint64_t content_hash = 0;
    };

    bool store_record(std::uint64_t key, std::string_view payload, std::uint32_t flags,
                      bool cacheable, const char* extension, bool is_async_seed = false);
    bool read_record(std::string& payload, std::uint64_t key, const char* extension,
                     std::uint32_t flags);
    void ensure_ledger_initialized_unlocked() noexcept;
    template <EvictionOrderPolicy OrderPolicy = LruMtimeOrder>
    std::uint64_t evict_to_limit_unlocked(OrderPolicy order = {}) noexcept
        post(r : r <= max_bytes() || max_bytes() == 0);
    bool enqueue_seed_task(std::uint64_t key, std::string_view payload);
    void async_worker_loop() noexcept;

    std::filesystem::path dir_;
    std::uint64_t max_bytes_ = 0;
    mutable std::mutex mu_;
    Stats stats_{};
    std::uint64_t accounted_bytes_ = 0;
    bool ledger_initialized_ = false;
    bool ledger_init_in_progress_ = false;
    bool eviction_in_progress_ = false;
    std::uint64_t write_delta_during_init_ = 0;
    std::uint64_t write_delta_during_evict_ = 0;
    // In-memory directory index so eviction does not rescan the cache
    // directory on every write once the byte ledger is over max_bytes_.
    std::vector<DirEntryInfo> ledger_entries_;
    std::vector<DirEntryInfo> ledger_pending_;
    bool ledger_index_ready_ = false;
    bool ledger_reconcile_in_progress_ = false;
    std::vector<std::filesystem::path> ledger_pending_removed_;
    std::uint32_t stores_since_reconcile_ = 0;
    std::unordered_map<std::uint64_t, HotSeedMemoEntry> hot_seed_memo_;
    std::unordered_map<std::uint64_t, std::uint64_t> seed_memo_;

    // Dedicated background writer for async .seed persistence.
    // Lock ordering invariant: mu_ and async_mu_ are NEVER held simultaneously.
    mutable std::mutex async_mu_;
    std::condition_variable async_cv_;
    std::condition_variable async_idle_cv_;
    std::deque<std::uint64_t> async_order_;
    std::unordered_map<std::uint64_t, std::string> async_pending_;
    bool async_stop_ = false;
    bool async_in_flight_ = false;
    bool async_started_ = false;
    std::thread async_thread_;
};

// Issue #6168: ABI / LLVM / CPU target compatibility stamp stored in the
// shared read-only mmap code cache header. A mismatch is a safe miss
// (recompile) and never a crash.
inline constexpr std::uint32_t kCodeCacheAbiVersion = 4;

struct CodeCacheCompat {
    std::uint32_t abi_version = 0;
    std::uint64_t llvm_version_hash = 0;
    std::uint64_t cpu_features_hash = 0;
    std::uint64_t target_triple_hash = 0;
};

struct MmapCodeCacheStats {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t corrupt = 0;
    std::uint64_t version_mismatch = 0;
    std::uint64_t writes = 0;
    std::uint64_t bytes = 0;
    std::uint64_t evictions = 0;
    // Directory scans performed by quota enforcement (observability).
    std::uint64_t dir_scans = 0;
};

struct CodeCacheKey {
    std::uint64_t cache_key = 0;
    std::uint64_t interface_hash = 0;
    std::uint64_t body_hash = 0;
};

// Issue #6168: cross-process mmap-shareable read-only code cache for
// relocatable native objects. Each file is a fixed 96-byte self-describing
// header (magic, version, ABI, LLVM version hash, CPU feature hash, target
// triple hash, interface/body hashes, payload size, content checksum)
// followed by the object bytes. Files are written temp+rename (atomic) and
// read via mmap(MAP_SHARED, PROT_READ); corruption or compatibility
// mismatch returns false so the caller recompiles safely.
class MmapCodeCache {
public:
    static constexpr std::size_t kHeaderSize = 96;
    static constexpr std::size_t kDefaultMaxBytes = 64ULL * 1024ULL * 1024ULL;

    explicit MmapCodeCache(std::filesystem::path dir, std::size_t max_bytes = kDefaultMaxBytes);
    ~MmapCodeCache() = default;
    MmapCodeCache(const MmapCodeCache&) = delete;
    MmapCodeCache& operator=(const MmapCodeCache&) = delete;

    [[nodiscard]] bool lookup(const CodeCacheKey& key, const CodeCacheCompat& compat,
                              std::string& out_object) noexcept;
    bool store(const CodeCacheKey& key, const CodeCacheCompat& compat,
               std::string_view object_bytes);

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return dir_; }
    [[nodiscard]] std::size_t max_bytes() const noexcept { return max_bytes_; }
    [[nodiscard]] MmapCodeCacheStats stats() const noexcept;
    void reset_stats_for_test() noexcept;

private:
    void evict_if_needed(const std::filesystem::path& keep_path);

    std::filesystem::path dir_;
    std::size_t max_bytes_ = kDefaultMaxBytes;
    mutable std::mutex mu_;
    MmapCodeCacheStats stats_{};
    // In-memory index of .ausc files. Built by one directory scan, then
    // updated on each local store/eviction so quota checks do not walk the
    // directory on every write.
    std::vector<DirEntryInfo> index_;
    std::uint64_t indexed_bytes_ = 0;
    bool index_ready_ = false;
    bool reconcile_in_progress_ = false;
    std::vector<DirEntryInfo> index_pending_;
    std::vector<std::filesystem::path> index_pending_removed_;
    std::uint32_t stores_since_reconcile_ = 0;
};

[[nodiscard]] const char* code_cache_llvm_version() noexcept;
[[nodiscard]] CodeCacheCompat current_code_cache_compat() noexcept;
[[nodiscard]] bool mmap_code_cache_enabled() noexcept;
MmapCodeCache& global_mmap_code_cache();

[[nodiscard]] bool disk_cache_enabled() noexcept;
DiskCache& global_disk_cache();

} // namespace aura::compiler::jit_cache

#endif // AURA_COMPILER_JIT_DISK_CACHE_HH
