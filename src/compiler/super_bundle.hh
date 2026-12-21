// super_bundle.hh - Issue #6104 (I6): Co-Load Super-Bundle (.abfb single-file
// contiguous mmap) + offload:* wave-parallel pre-decoding & read-only deploy.
// Issue #6118: fast 4-lane checksums, zero-copy slice reuse, and O(changed)
// atomic .abfb.delta overlays for low-latency single-module edits on exit.
#ifndef AURA_COMPILER_SUPER_BUNDLE_HH
#define AURA_COMPILER_SUPER_BUNDLE_HH

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include "core/transparent_string_hash.hh"
#include <unordered_map>
#include <utility>
#include <vector>

namespace aura::offload {
class OffloadPool;
}

namespace aura::compiler::bundle {

inline constexpr std::uint32_t kSuperBundleVersion = 2;
inline constexpr std::uint32_t kFlagReadOnlyDeploy = 1u << 0u;
inline constexpr std::uint32_t kFlagDeltaOverlay = 1u << 1u;

struct CoLoadRecord {
    std::string module_path;
    std::string abfc_path;
    std::uint64_t body_hash = 0;
    std::uint64_t interface_hash = 0;
    std::uint32_t wave = 0;
    std::uint32_t load_order = 0;
};

struct SuperBundleStats {
    bool open = false;
    bool read_only = false;
    std::uint64_t mmap_count = 0;
    std::uint64_t entry_count = 0;
    std::uint64_t wave_count = 0;
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t predecoded_ready = 0;
    std::uint64_t predecoded_hits = 0;
    std::uint64_t checksum_failures = 0;
};

struct SuperBundleEntryMeta {
    std::string module_path;
    std::uint64_t body_hash = 0;
    std::uint64_t interface_hash = 0;
    std::uint32_t wave = 0;
    std::uint32_t flags = 0;
    std::uint64_t blob_offset = 0;
    std::uint64_t blob_size = 0;
    std::uint64_t blob_checksum = 0;
};

struct ReusableSlice {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::uint64_t checksum = 0;
    std::shared_ptr<const void> backing_pin;
};

class SuperBundleReader;

// Returns the companion atomic delta overlay path for a base .abfb bundle.
[[nodiscard]] std::string delta_bundle_path(const std::string& base_bundle_path);

// Writes a lightweight co-load profile text file (atomic mkstemp + rename).
// Returns false without writing when parent directory is not writable/trusted.
bool save_coload_profile(const std::string& profile_path, const std::vector<CoLoadRecord>& records);

// Loads a previously saved co-load profile.
bool load_coload_profile(const std::string& profile_path, std::vector<CoLoadRecord>& out_records);

// Builds an .abfb super-bundle atomically from co-loaded modules' .abfc v7
// files, ordered by (wave, load_order) with 8-byte aligned payload slices.
// When reuse_reader is non-null, unchanged module slices are reused directly
// from its existing mmap(s) without re-reading or re-hashing loose .abfc files.
// Removes any companion .abfb.delta file after atomic replacement succeeds.
// Returns false if no valid .abfc inputs exist or target dir is not writable.
bool build_super_bundle(const std::string& bundle_path, const std::vector<CoLoadRecord>& records,
                        std::string_view build_sha, std::uint32_t config_bits,
                        bool read_only_deploy = false,
                        const SuperBundleReader* reuse_reader = nullptr);

// Builds an atomic .abfb.delta overlay bound to base_checksum, containing only
// the changed/added modules. Reuses slices from reuse_reader when available.
bool build_super_bundle_delta(const std::string& base_bundle_path,
                              const std::vector<CoLoadRecord>& delta_records,
                              std::string_view build_sha, std::uint32_t config_bits,
                              std::uint64_t base_checksum,
                              const SuperBundleReader* reuse_reader = nullptr);

// Thread-safe session tracker for co-loaded modules and topological waves.
class CoLoadTracker {
public:
    void enter_module();
    void leave_module();

    void record(const std::string& module_path, const std::string& abfc_path,
                std::uint64_t body_hash, std::uint64_t interface_hash);

    [[nodiscard]] bool dirty() const noexcept { return dirty_; }
    void mark_clean() noexcept { dirty_ = false; }
    [[nodiscard]] std::vector<CoLoadRecord> snapshot() const;
    void clear();

private:
    mutable std::mutex mtx_;
    std::unordered_map<std::string, std::size_t> index_;
    std::vector<CoLoadRecord> records_;
    std::vector<std::uint32_t> depth_max_child_wave_;
    std::uint32_t next_order_ = 0;
    bool dirty_ = false;
};

// Single-mmap .abfb reader (plus optional writable .abfb.delta overlay) with
// optional offload:* wave-parallel pre-decoding.
class SuperBundleReader {
public:
    using DecodeFn = std::function<std::shared_ptr<void>(const void* data, std::size_t size,
                                                         std::shared_ptr<const void> backing_pin)>;

    SuperBundleReader();
    ~SuperBundleReader();

    SuperBundleReader(const SuperBundleReader&) = delete;
    SuperBundleReader& operator=(const SuperBundleReader&) = delete;
    SuperBundleReader(SuperBundleReader&&) = delete;
    SuperBundleReader& operator=(SuperBundleReader&&) = delete;

    // Opens and validates an .abfb super-bundle using mmap +
    // madvise(MADV_WILLNEED). Enforces #5213 trust boundaries (no symlinks,
    // regular file, no group/other write, owner check, checksum, build_sha,
    // config_bits). When writable, also loads any valid companion .abfb.delta.
    bool open(const std::string& bundle_path, std::string_view expected_build_sha,
              std::uint32_t expected_config_bits, bool allow_readonly_deploy = true);

    void close();

    [[nodiscard]] bool valid() const noexcept { return mmap_pin_ != nullptr; }
    [[nodiscard]] bool is_read_only() const noexcept { return read_only_; }
    [[nodiscard]] std::size_t entry_count() const noexcept { return entries_.size(); }
    [[nodiscard]] std::uint32_t wave_count() const noexcept { return wave_count_; }
    [[nodiscard]] std::uint64_t base_checksum() const noexcept { return base_checksum_; }
    [[nodiscard]] std::size_t base_file_size() const noexcept { return base_file_size_; }
    [[nodiscard]] std::size_t delta_entry_count() const noexcept { return delta_entry_count_; }
    [[nodiscard]] std::size_t delta_file_size() const noexcept { return delta_file_size_; }

    // Starts background wave-ordered pre-decoding on an offload:* pool.
    void start_wave_predecode(DecodeFn decoder, std::size_t max_threads = 0);

    // Waits for any queued pre-decode work to finish (for deterministic tests
    // and clean teardown).
    void wait_predecode_idle();

    // Looks up a module by path + expected_body_hash. Returns nullptr on miss
    // or hash mismatch (leaving all other modules in the bundle unaffected).
    std::shared_ptr<void> lookup(std::string_view module_path, std::uint64_t expected_body_hash,
                                 const DecodeFn& fallback_decoder,
                                 bool* out_was_predecoded = nullptr);

    [[nodiscard]] bool contains_matching(std::string_view module_path,
                                         std::uint64_t expected_body_hash) const;

    // Zero-copy slice reuse for fast full compaction or delta re-emission.
    [[nodiscard]] bool find_reusable_slice(const CoLoadRecord& rec, ReusableSlice& out) const;

    // True when rec matches the entry stored in the base .abfb (ignoring delta).
    [[nodiscard]] bool matches_base_entry(const CoLoadRecord& rec) const;

    // Returns records currently provided by the companion .abfb.delta overlay.
    [[nodiscard]] std::vector<CoLoadRecord> delta_records() const;

    [[nodiscard]] SuperBundleStats stats() const;

private:
    struct MmapRegion;
    struct PredecodeSink;
    struct PredecodeSlot {
        std::mutex mtx;
        bool attempted = false;
        std::shared_ptr<void> decoded;
    };

    std::shared_ptr<const MmapRegion> mmap_pin_;
    const std::uint8_t* base_ = nullptr;
    std::size_t file_size_ = 0;
    std::uint64_t base_checksum_ = 0;
    std::size_t base_file_size_ = 0;
    bool read_only_ = false;
    std::uint32_t wave_count_ = 0;

    std::shared_ptr<const MmapRegion> delta_mmap_pin_;
    const std::uint8_t* delta_base_ = nullptr;
    std::size_t delta_file_size_ = 0;
    std::size_t delta_entry_count_ = 0;

    std::vector<SuperBundleEntryMeta> entries_;
    std::vector<std::uint8_t> entry_from_delta_;
    std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash, std::equal_to<>>
        by_path_;
    std::unordered_map<std::string, std::pair<std::uint64_t, std::uint64_t>> base_hashes_;
    std::vector<std::unique_ptr<PredecodeSlot>> slots_;

    std::atomic<std::uint64_t> pending_jobs_{0};
    std::unique_ptr<PredecodeSink> predecode_sink_;
    std::unique_ptr<aura::offload::OffloadPool> pool_;

    std::atomic<std::uint64_t> mmap_count_{0};
    std::atomic<std::uint64_t> hits_{0};
    std::atomic<std::uint64_t> misses_{0};
    std::atomic<std::uint64_t> predecoded_ready_{0};
    std::atomic<std::uint64_t> predecoded_hits_{0};
    std::atomic<std::uint64_t> checksum_failures_{0};
};

} // namespace aura::compiler::bundle

#endif // AURA_COMPILER_SUPER_BUNDLE_HH
