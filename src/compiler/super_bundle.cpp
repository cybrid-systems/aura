#include "core/scale_constants.hh"
// super_bundle.cpp - Issue #6104 (I6): Co-Load Super-Bundle (.abfb single-file
// contiguous mmap) + offload:* wave-parallel pre-decoding & read-only deploy.
// Issue #6118: fast 4-lane checksums, zero-copy slice reuse, and O(changed)
// atomic .abfb.delta overlays for low-latency single-module edits on exit.
#include "compiler/super_bundle.hh"
#include "core/transparent_string_hash.hh"
#include "offload/offload_pool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" int aura_open_readonly_nofollow(const char* path) noexcept;

namespace aura::compiler::bundle {

namespace {

    std::atomic<std::uint64_t> g_tmp_seq{0};

    constexpr std::uint32_t kSuperBundleMagic = 0x42464241u; // "ABFB" little-endian
    constexpr std::size_t kHeaderBytes = 88;
    constexpr std::size_t kChecksumFieldOffset = 64;
    constexpr std::size_t kMaxBuildShaLen = 256;
    constexpr std::size_t kMaxEntryCount = 65536;
    constexpr std::size_t kMaxPathLen = 4096;

    constexpr std::uint64_t kHashPrime1 = 0x9E3779B185EBCA87ull;
    constexpr std::uint64_t kHashPrime2 = 0xC2B2AE3D27D4EB4Full;
    constexpr std::uint64_t kHashPrime3 = 0x165667B19E3779F9ull;
    constexpr std::uint64_t kHashPrime4 = 0x85EBCA77C2B2AE63ull;
    constexpr std::uint64_t kHashFinal1 = 0xFF51AFD7ED558CCDull;
    constexpr std::uint64_t kHashFinal2 = 0xC4CEB9FE1A85EC53ull;

    std::uint64_t fast_hash_bytes(std::span<const std::uint8_t> bytes) noexcept {
        std::uint64_t lane0 = kHashPrime1 ^ static_cast<std::uint64_t>(bytes.size());
        std::uint64_t lane1 = kHashPrime2;
        std::uint64_t lane2 = kHashPrime3;
        std::uint64_t lane3 = kHashPrime4;

        std::size_t off = 0;
        const std::size_t len = bytes.size();
        while (off + ::aura::scale::kBits32 <= len) {
            std::uint64_t word0 = 0;
            std::uint64_t word1 = 0;
            std::uint64_t word2 = 0;
            std::uint64_t word3 = 0;
            std::memcpy(&word0, bytes.subspan(off, 8).data(), 8);
            std::memcpy(&word1, bytes.subspan(off + 8, 8).data(), 8);
            std::memcpy(&word2, bytes.subspan(off + ::aura::scale::kBits16, 8).data(), 8);
            std::memcpy(&word3, bytes.subspan(off + ::aura::scale::kTwentyFour, 8).data(), 8);
            lane0 = (lane0 ^ word0) * kHashPrime1;
            lane1 = (lane1 ^ word1) * kHashPrime2;
            lane2 = (lane2 ^ word2) * kHashPrime3;
            lane3 = (lane3 ^ word3) * kHashPrime4;
            off += ::aura::scale::kBits32;
        }
        while (off + 8 <= len) {
            std::uint64_t word = 0;
            std::memcpy(&word, bytes.subspan(off, 8).data(), 8);
            lane0 = (lane0 ^ word) * kHashPrime1;
            off += 8;
        }
        if (off < len) {
            std::uint64_t tail = 0;
            const std::size_t rem = len - off;
            std::memcpy(&tail, bytes.subspan(off, rem).data(), rem);
            lane1 = (lane1 ^ tail) * kHashPrime2;
        }

        std::uint64_t hash = (lane0 ^ (lane0 >> 33u)) ^ ((lane1 ^ (lane1 >> 31u)) * kHashPrime3) ^
                             ((lane2 ^ (lane2 >> 29u)) * kHashPrime4) ^
                             ((lane3 ^ (lane3 >> 27u)) * kHashPrime1);
        hash ^= hash >> 33u;
        hash *= kHashFinal1;
        hash ^= hash >> 33u;
        hash *= kHashFinal2;
        hash ^= hash >> 33u;
        return hash;
    }

    std::uint64_t compute_metadata_checksum(std::span<const std::uint8_t> meta_bytes) noexcept {
        if (meta_bytes.size() < kHeaderBytes)
            return 0;
        const std::uint64_t head_hash =
            fast_hash_bytes(meta_bytes.subspan(0, kChecksumFieldOffset));
        const std::size_t after_off = kChecksumFieldOffset + 8;
        const std::uint64_t tail_hash = fast_hash_bytes(meta_bytes.subspan(after_off));
        std::uint64_t combined = head_hash ^ ((tail_hash + kHashPrime2) * kHashPrime1);
        combined ^= combined >> 33u;
        combined *= kHashFinal1;
        combined ^= combined >> 33u;
        return combined;
    }

    bool all_zero_bytes(std::span<const std::uint8_t> bytes) noexcept {
        return std::all_of(bytes.begin(), bytes.end(),
                           [](const std::uint8_t val) { return val == 0; });
    }

    void put_u32_le(std::vector<std::uint8_t>& out, std::uint32_t val) {
        out.push_back(static_cast<std::uint8_t>(val & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((val >> 8u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((val >> 16u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((val >> 24u) & 0xFFu));
    }

    void put_u64_le(std::vector<std::uint8_t>& out, std::uint64_t val) {
        for (unsigned shift = 0; shift < ::aura::scale::kBits64; shift += 8)
            out.push_back(static_cast<std::uint8_t>((val >> shift) & 0xFFu));
    }

    void write_u64_le_at(std::vector<std::uint8_t>& out, std::size_t off, std::uint64_t val) {
        for (unsigned idx = 0; idx < 8; ++idx)
            out[off + idx] = static_cast<std::uint8_t>((val >> (idx * 8u)) & 0xFFu);
    }

    void pad_align8(std::vector<std::uint8_t>& out) {
        while ((out.size() & 7u) != 0)
            out.push_back(0);
    }

    std::uint32_t get_u32_le(std::span<const std::uint8_t> bytes, std::size_t off) noexcept {
        return static_cast<std::uint32_t>(bytes[off]) |
               (static_cast<std::uint32_t>(bytes[off + 1]) << 8u) |
               (static_cast<std::uint32_t>(bytes[off + 2]) << 16u) |
               (static_cast<std::uint32_t>(bytes[off + 3]) << 24u);
    }

    std::uint64_t get_u64_le(std::span<const std::uint8_t> bytes, std::size_t off) noexcept {
        std::uint64_t val = 0;
        for (unsigned idx = 0; idx < 8; ++idx)
            val |= static_cast<std::uint64_t>(bytes[off + idx]) << (idx * 8u);
        return val;
    }

    std::string parent_dir_of(const std::string& path) {
        const auto slash = path.find_last_of('/');
        if (slash == std::string::npos)
            return ".";
        if (slash == 0)
            return "/";
        return path.substr(0, slash);
    }

    bool parent_dir_trusted(const std::string& path, bool allow_root_readonly,
                            bool require_writable, bool* out_readonly = nullptr) {
        const std::string dir = parent_dir_of(path);
        struct stat stat_buf{};
        if (::lstat(dir.c_str(), &stat_buf) != 0)
            return false;
        if (!S_ISDIR(stat_buf.st_mode))
            return false;
        const auto shared_write = static_cast<mode_t>(S_IWGRP) | static_cast<mode_t>(S_IWOTH);
        if ((stat_buf.st_mode & shared_write) != 0)
            return false;
        const uid_t my_uid = ::geteuid();
        const bool owner_ok =
            (stat_buf.st_uid == my_uid) || (allow_root_readonly && stat_buf.st_uid == 0);
        if (!owner_ok)
            return false;
        const bool dir_readonly =
            ((stat_buf.st_mode & S_IWUSR) == 0) || (::access(dir.c_str(), W_OK) != 0);
        if (out_readonly != nullptr)
            *out_readonly = dir_readonly;
        if (require_writable && (stat_buf.st_uid != my_uid || dir_readonly))
            return false;
        return true;
    }

    bool atomic_write_bytes(const std::string& target_path, std::span<const std::uint8_t> bytes,
                            mode_t mode) {
        if (target_path.empty())
            return false;
        if (!parent_dir_trusted(target_path, /*allow_root_readonly=*/false,
                                /*require_writable=*/true)) {
            return false;
        }
        const auto seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
        const std::string tmp_path =
            target_path + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(seq);
        {
            std::ofstream out_file(tmp_path, std::ios::binary | std::ios::trunc);
            if (!out_file.is_open())
                return false;
            if (!bytes.empty()) {
                out_file.write(reinterpret_cast<const char*>(bytes.data()),
                               static_cast<std::streamsize>(bytes.size()));
            }
            out_file.flush();
            if (!out_file.good()) {
                out_file.close();
                ::unlink(tmp_path.c_str());
                return false;
            }
        }
        if (::chmod(tmp_path.c_str(), mode) != 0) {
            ::unlink(tmp_path.c_str());
            return false;
        }
        if (std::rename(tmp_path.c_str(), target_path.c_str()) != 0) {
            ::unlink(tmp_path.c_str());
            return false;
        }
        return true;
    }

    struct LoadedSlice {
        CoLoadRecord rec;
        std::vector<std::uint8_t> owned_bytes;
        const std::uint8_t* data_ptr = nullptr;
        std::size_t data_size = 0;
        std::shared_ptr<const void> backing_pin;
        std::uint64_t checksum = 0;
        std::uint64_t blob_offset = 0;
    };

    bool atomic_write_bundle_stream(const std::string& target_path,
                                    std::span<const std::uint8_t> meta_bytes,
                                    const std::vector<LoadedSlice>& slices, mode_t mode) {
        if (target_path.empty())
            return false;
        if (!parent_dir_trusted(target_path, /*allow_root_readonly=*/false,
                                /*require_writable=*/true)) {
            return false;
        }
        const auto seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
        const std::string tmp_path =
            target_path + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(seq);
        constexpr std::array<char, 8> kZeroPad{};
        {
            std::ofstream out_file(tmp_path, std::ios::binary | std::ios::trunc);
            if (!out_file.is_open())
                return false;
            if (!meta_bytes.empty()) {
                out_file.write(reinterpret_cast<const char*>(meta_bytes.data()),
                               static_cast<std::streamsize>(meta_bytes.size()));
            }
            for (const auto& slice : slices) {
                if (slice.data_size > 0 && slice.data_ptr != nullptr) {
                    out_file.write(reinterpret_cast<const char*>(slice.data_ptr),
                                   static_cast<std::streamsize>(slice.data_size));
                }
                const std::size_t pad = (8u - (slice.data_size & 7u)) & 7u;
                if (pad > 0) {
                    out_file.write(kZeroPad.data(), static_cast<std::streamsize>(pad));
                }
            }
            out_file.flush();
            if (!out_file.good()) {
                out_file.close();
                ::unlink(tmp_path.c_str());
                return false;
            }
        }
        if (::chmod(tmp_path.c_str(), mode) != 0) {
            ::unlink(tmp_path.c_str());
            return false;
        }
        if (std::rename(tmp_path.c_str(), target_path.c_str()) != 0) {
            ::unlink(tmp_path.c_str());
            return false;
        }
        return true;
    }

    bool read_trusted_abfc_file(const std::string& path, std::vector<std::uint8_t>& out) {
        out.clear();
        if (path.empty())
            return false;
        if (!parent_dir_trusted(path, /*allow_root_readonly=*/true, /*require_writable=*/false))
            return false;
        const int file_fd = aura_open_readonly_nofollow(path.c_str());
        if (file_fd < 0)
            return false;
        struct stat fstat_buf{};
        if (::fstat(file_fd, &fstat_buf) != 0) {
            ::close(file_fd);
            return false;
        }
        const auto shared_write = static_cast<mode_t>(S_IWGRP) | static_cast<mode_t>(S_IWOTH);
        const uid_t my_uid = ::geteuid();
        const bool owner_ok = (fstat_buf.st_uid == my_uid) || (fstat_buf.st_uid == 0);
        if (!S_ISREG(fstat_buf.st_mode) || !owner_ok || (fstat_buf.st_mode & shared_write) != 0 ||
            fstat_buf.st_size <= 0) {
            ::close(file_fd);
            return false;
        }
        const auto file_size = static_cast<std::size_t>(fstat_buf.st_size);
        out.resize(file_size);
        std::size_t offset = 0;
        while (offset < file_size) {
            const auto dst = std::span<std::uint8_t>(out).subspan(offset);
            const ssize_t got = ::read(file_fd, dst.data(), dst.size());
            if (got < 0) {
                if (errno == EINTR)
                    continue;
                ::close(file_fd);
                out.clear();
                return false;
            }
            if (got == 0)
                break;
            offset += static_cast<std::size_t>(got);
        }
        ::close(file_fd);
        if (offset != file_size) {
            out.clear();
            return false;
        }
        return true;
    }

    template <typename T> bool parse_uint(std::string_view text, T& out) noexcept {
        if (text.empty())
            return false;
        T acc = 0;
        for (const char chr : text) {
            if (chr < '0' || chr > '9')
                return false;
            const auto digit = static_cast<T>(chr - '0');
            if (acc > (std::numeric_limits<T>::max() - digit) / T{10})
                return false;
            acc = static_cast<T>(acc * T{10} + digit);
        }
        out = acc;
        return true;
    }

    struct BundleBuildOptions {
        std::string_view build_sha;
        std::uint32_t config_bits = 0;
        std::uint32_t flags = 0;
        std::uint64_t base_checksum = 0;
        mode_t file_mode = static_cast<mode_t>(0600);
        const SuperBundleReader* reuse_reader = nullptr;
    };

    bool build_bundle_impl(const std::string& target_path, const std::vector<CoLoadRecord>& records,
                           const BundleBuildOptions& opts) {
        const std::string_view build_sha = opts.build_sha;
        const std::uint32_t config_bits = opts.config_bits;
        const std::uint32_t flags = opts.flags;
        const std::uint64_t base_checksum = opts.base_checksum;
        const mode_t file_mode = opts.file_mode;
        const SuperBundleReader* reuse_reader = opts.reuse_reader;
        if (target_path.empty() || records.empty() || build_sha.size() > kMaxBuildShaLen)
            return false;
        if (!parent_dir_trusted(target_path, /*allow_root_readonly=*/false,
                                /*require_writable=*/true)) {
            return false;
        }

        // Deduplicate by module_path (keep last) and sort by (wave, load_order).
        std::unordered_map<std::string, CoLoadRecord> dedup;
        dedup.reserve(records.size());
        for (const auto& rec : records) {
            if (!rec.module_path.empty())
                dedup[rec.module_path] = rec;
        }
        std::vector<CoLoadRecord> ordered;
        ordered.reserve(dedup.size());
        for (auto& [key, rec] : dedup) {
            (void)key;
            ordered.push_back(std::move(rec));
        }
        std::sort(ordered.begin(), ordered.end(),
                  [](const CoLoadRecord& lhs, const CoLoadRecord& rhs) {
                      if (lhs.wave != rhs.wave)
                          return lhs.wave < rhs.wave;
                      if (lhs.load_order != rhs.load_order)
                          return lhs.load_order < rhs.load_order;
                      return lhs.module_path < rhs.module_path;
                  });

        std::vector<LoadedSlice> slices;
        slices.reserve(ordered.size());
        std::uint32_t max_wave = 0;
        for (auto& rec : ordered) {
            if (rec.module_path.size() > kMaxPathLen)
                continue;
            LoadedSlice slice;
            ReusableSlice reused;
            if (reuse_reader != nullptr && reuse_reader->find_reusable_slice(rec, reused) &&
                reused.data != nullptr && reused.size > 0) {
                slice.data_ptr = reused.data;
                slice.data_size = reused.size;
                slice.backing_pin = std::move(reused.backing_pin);
                slice.checksum = reused.checksum;
            } else {
                if (rec.abfc_path.empty() ||
                    !read_trusted_abfc_file(rec.abfc_path, slice.owned_bytes))
                    continue;
                slice.data_ptr = slice.owned_bytes.data();
                slice.data_size = slice.owned_bytes.size();
                slice.checksum = fast_hash_bytes(slice.owned_bytes);
            }
            if (rec.wave > max_wave)
                max_wave = rec.wave;
            slice.rec = std::move(rec);
            slices.push_back(std::move(slice));
            if (slices.size() >= kMaxEntryCount)
                break;
        }
        if (slices.empty())
            return false;

        const std::uint32_t wave_count = max_wave + 1;

        // Precompute section sizes and payload offsets (all 8-byte aligned).
        const std::size_t sha_padded = (build_sha.size() + 7u) & ~std::size_t{7u};
        const std::uint64_t index_offset = kHeaderBytes + sha_padded;

        std::size_t index_bytes = 0;
        for (const auto& slice : slices) {
            const std::size_t path_padded = (slice.rec.module_path.size() + 7u) & ~std::size_t{7u};
            index_bytes += ::aura::scale::kFiftySix +
                           path_padded; // 4*4 + 5*8 = 56 bytes fixed per entry + padded path
        }
        const std::uint64_t payload_offset = (index_offset + index_bytes + 7u) & ~std::uint64_t{7u};

        std::uint64_t cur_payload = payload_offset;
        for (auto& slice : slices) {
            slice.blob_offset = cur_payload;
            cur_payload = (cur_payload + slice.data_size + 7u) & ~std::uint64_t{7u};
        }
        const std::uint64_t payload_size = cur_payload - payload_offset;
        const std::uint64_t total_size = cur_payload;

        std::vector<std::uint8_t> meta_buf;
        meta_buf.reserve(static_cast<std::size_t>(payload_offset));

        // Header (88 bytes)
        put_u32_le(meta_buf, kSuperBundleMagic);
        put_u32_le(meta_buf, kSuperBundleVersion);
        put_u32_le(meta_buf, flags);
        put_u32_le(meta_buf, config_bits);
        put_u32_le(meta_buf, static_cast<std::uint32_t>(slices.size()));
        put_u32_le(meta_buf, wave_count);
        put_u64_le(meta_buf, index_offset);
        put_u64_le(meta_buf, static_cast<std::uint64_t>(index_bytes));
        put_u64_le(meta_buf, payload_offset);
        put_u64_le(meta_buf, payload_size);
        put_u64_le(meta_buf, total_size);
        put_u64_le(meta_buf, 0); // overall_checksum placeholder at offset 64
        put_u32_le(meta_buf, static_cast<std::uint32_t>(build_sha.size()));
        put_u32_le(meta_buf, 0); // reserved
        put_u64_le(meta_buf, base_checksum);

        // Build SHA (padded to 8 bytes)
        meta_buf.insert(meta_buf.end(), build_sha.begin(), build_sha.end());
        pad_align8(meta_buf);

        // Index table
        for (const auto& slice : slices) {
            put_u32_le(meta_buf, static_cast<std::uint32_t>(slice.rec.module_path.size()));
            put_u32_le(meta_buf, slice.rec.wave);
            put_u32_le(meta_buf, 0); // entry flags
            put_u32_le(meta_buf, 0); // reserved
            put_u64_le(meta_buf, slice.rec.body_hash);
            put_u64_le(meta_buf, slice.rec.interface_hash);
            put_u64_le(meta_buf, slice.blob_offset);
            put_u64_le(meta_buf, static_cast<std::uint64_t>(slice.data_size));
            put_u64_le(meta_buf, slice.checksum);
            meta_buf.insert(meta_buf.end(), slice.rec.module_path.begin(),
                            slice.rec.module_path.end());
            pad_align8(meta_buf);
        }
        pad_align8(meta_buf);

        if (meta_buf.size() != static_cast<std::size_t>(payload_offset))
            return false;

        const std::uint64_t overall = compute_metadata_checksum(meta_buf);
        write_u64_le_at(meta_buf, kChecksumFieldOffset, overall);

        return atomic_write_bundle_stream(target_path, meta_buf, slices, file_mode);
    }

} // namespace

struct SuperBundleReader::MmapRegion {
public:
    MmapRegion(void* addr, std::size_t size) noexcept
        : addr_(addr)
        , size_(size) {}
    ~MmapRegion() {
        if (addr_ != nullptr && size_ > 0)
            ::munmap(addr_, size_);
    }
    MmapRegion(const MmapRegion&) = delete;
    MmapRegion& operator=(const MmapRegion&) = delete;
    MmapRegion(MmapRegion&&) = delete;
    MmapRegion& operator=(MmapRegion&&) = delete;

private:
    void* addr_ = nullptr;
    std::size_t size_ = 0;
};

struct SuperBundleReader::PredecodeSink final : aura::offload::CompletionSink {
public:
    explicit PredecodeSink(std::atomic<std::uint64_t>& counter) noexcept
        : pending_(counter) {}

    void on_complete(std::shared_ptr<aura::offload::Ticket> /*ticket*/) noexcept override {
        const auto prev = pending_.fetch_sub(1, std::memory_order_acq_rel);
        if (prev == 1)
            pending_.notify_all();
    }

private:
    std::atomic<std::uint64_t>& pending_;
};

std::string delta_bundle_path(const std::string& base_bundle_path) {
    if (base_bundle_path.empty())
        return {};
    return base_bundle_path + ".delta";
}

// ---- Co-Load Profile I/O ----------------------------------------------------

bool save_coload_profile(const std::string& profile_path,
                         const std::vector<CoLoadRecord>& records) {
    if (profile_path.empty())
        return false;
    std::ostringstream oss;
    oss << "AURA_COLOAD_PROFILE_V1\n";
    for (const auto& rec : records) {
        if (rec.module_path.empty() || rec.module_path.find('\t') != std::string::npos ||
            rec.module_path.find('\n') != std::string::npos ||
            rec.abfc_path.find('\t') != std::string::npos ||
            rec.abfc_path.find('\n') != std::string::npos) {
            continue;
        }
        oss << rec.wave << '\t' << rec.load_order << '\t' << rec.body_hash << '\t'
            << rec.interface_hash << '\t' << rec.module_path << '\t' << rec.abfc_path << '\n';
    }
    const std::string text = oss.str();
    const std::span<const std::uint8_t> raw_bytes(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    return atomic_write_bytes(profile_path, raw_bytes, static_cast<mode_t>(0600));
}

bool load_coload_profile(const std::string& profile_path, std::vector<CoLoadRecord>& out_records) {
    out_records.clear();
    if (profile_path.empty())
        return false;
    if (!parent_dir_trusted(profile_path, /*allow_root_readonly=*/true,
                            /*require_writable=*/false)) {
        return false;
    }
    std::ifstream input(profile_path);
    if (!input.is_open())
        return false;
    std::string header;
    if (!std::getline(input, header) || header != "AURA_COLOAD_PROFILE_V1")
        return false;
    std::string line;
    while (std::getline(input, line)) {
        if (line.empty())
            continue;
        std::array<std::string_view, 6> cols{};
        std::size_t col = 0;
        std::size_t start = 0;
        const std::string_view line_view(line);
        while (col < 5) {
            const auto tab = line_view.find('\t', start);
            if (tab == std::string_view::npos)
                break;
            cols.at(col) = line_view.substr(start, tab - start);
            ++col;
            start = tab + 1;
        }
        if (col != 5)
            continue;
        cols.at(5) = line_view.substr(start);
        CoLoadRecord rec;
        if (!parse_uint(cols.at(0), rec.wave) || !parse_uint(cols.at(1), rec.load_order) ||
            !parse_uint(cols.at(2), rec.body_hash) || !parse_uint(cols.at(3), rec.interface_hash)) {
            continue;
        }
        rec.module_path = std::string(cols.at(4));
        rec.abfc_path = std::string(cols.at(5));
        if (!rec.module_path.empty())
            out_records.push_back(std::move(rec));
    }
    return true;
}

// ---- CoLoadTracker ----------------------------------------------------------

void CoLoadTracker::enter_module() {
    const std::scoped_lock lock(mtx_);
    depth_max_child_wave_.push_back(0);
}

void CoLoadTracker::leave_module() {
    const std::scoped_lock lock(mtx_);
    if (!depth_max_child_wave_.empty())
        depth_max_child_wave_.pop_back();
}

void CoLoadTracker::record(const std::string& module_path, const std::string& abfc_path,
                           std::uint64_t body_hash, std::uint64_t interface_hash) {
    if (module_path.empty())
        return;
    const std::scoped_lock lock(mtx_);
    std::uint32_t wave = 0;
    if (!depth_max_child_wave_.empty()) {
        wave = depth_max_child_wave_.back();
        if (depth_max_child_wave_.size() >= 2) {
            auto& parent_wave = depth_max_child_wave_[depth_max_child_wave_.size() - 2];
            if (wave + 1 > parent_wave)
                parent_wave = wave + 1;
        }
    }
    const auto found = index_.find(module_path);
    if (found != index_.end()) {
        auto& existing = records_[found->second];
        if (existing.abfc_path != abfc_path || existing.body_hash != body_hash ||
            existing.interface_hash != interface_hash || existing.wave != wave) {
            existing.abfc_path = abfc_path;
            existing.body_hash = body_hash;
            existing.interface_hash = interface_hash;
            existing.wave = wave;
            dirty_ = true;
        }
        return;
    }
    CoLoadRecord rec;
    rec.module_path = module_path;
    rec.abfc_path = abfc_path;
    rec.body_hash = body_hash;
    rec.interface_hash = interface_hash;
    rec.wave = wave;
    rec.load_order = next_order_++;
    index_.emplace(module_path, records_.size());
    records_.push_back(std::move(rec));
    dirty_ = true;
}

std::vector<CoLoadRecord> CoLoadTracker::snapshot() const {
    const std::scoped_lock lock(mtx_);
    return records_;
}

void CoLoadTracker::clear() {
    const std::scoped_lock lock(mtx_);
    index_.clear();
    records_.clear();
    depth_max_child_wave_.clear();
    next_order_ = 0;
    dirty_ = false;
}

// ---- .abfb Builder ----------------------------------------------------------

bool build_super_bundle(const std::string& bundle_path, const std::vector<CoLoadRecord>& records,
                        std::string_view build_sha, std::uint32_t config_bits,
                        bool read_only_deploy, const SuperBundleReader* reuse_reader) {
    const BundleBuildOptions opts{
        .build_sha = build_sha,
        .config_bits = config_bits,
        .flags = read_only_deploy ? kFlagReadOnlyDeploy : 0u,
        .base_checksum = 0,
        .file_mode = read_only_deploy ? static_cast<mode_t>(0444) : static_cast<mode_t>(0600),
        .reuse_reader = reuse_reader,
    };
    const bool built = build_bundle_impl(bundle_path, records, opts);
    if (built && !read_only_deploy) {
        const std::string dpath = delta_bundle_path(bundle_path);
        if (!dpath.empty())
            ::unlink(dpath.c_str());
    }
    return built;
}

bool build_super_bundle_delta(const std::string& base_bundle_path,
                              const std::vector<CoLoadRecord>& delta_records,
                              std::string_view build_sha, std::uint32_t config_bits,
                              std::uint64_t base_checksum, const SuperBundleReader* reuse_reader) {
    if (base_bundle_path.empty() || base_checksum == 0 || delta_records.empty())
        return false;
    const std::string dpath = delta_bundle_path(base_bundle_path);
    const BundleBuildOptions opts{
        .build_sha = build_sha,
        .config_bits = config_bits,
        .flags = kFlagDeltaOverlay,
        .base_checksum = base_checksum,
        .file_mode = static_cast<mode_t>(0600),
        .reuse_reader = reuse_reader,
    };
    return build_bundle_impl(dpath, delta_records, opts);
}

// ---- SuperBundleReader ------------------------------------------------------

namespace {

    struct ParsedBundleMmap {
        const std::uint8_t* raw_ptr = nullptr;
        std::size_t file_size = 0;
        std::uint32_t flags = 0;
        std::uint32_t wave_count = 0;
        std::uint64_t overall_checksum = 0;
        std::uint64_t base_checksum = 0;
        bool file_readonly = false;
        std::vector<SuperBundleEntryMeta> entries;
    };

    bool parse_and_verify_bundle_bytes(std::span<const std::uint8_t> bytes,
                                       std::string_view expected_build_sha,
                                       std::uint32_t expected_config_bits, bool expect_delta,
                                       std::uint64_t expected_base_checksum,
                                       std::atomic<std::uint64_t>& checksum_failures,
                                       ParsedBundleMmap& out) {
        const std::size_t fsize = bytes.size();
        if (fsize < kHeaderBytes)
            return false;

        const std::uint32_t magic = get_u32_le(bytes, 0);
        const std::uint32_t version = get_u32_le(bytes, 4);
        const std::uint32_t flags = get_u32_le(bytes, 8);
        const std::uint32_t config_bits = get_u32_le(bytes, 12);
        const std::uint32_t entry_count = get_u32_le(bytes, ::aura::scale::kBits16);
        const std::uint32_t wave_count = get_u32_le(bytes, ::aura::scale::kTwenty);
        const std::uint64_t index_offset = get_u64_le(bytes, ::aura::scale::kTwentyFour);
        const std::uint64_t index_size = get_u64_le(bytes, ::aura::scale::kBits32);
        const std::uint64_t payload_offset = get_u64_le(bytes, ::aura::scale::kForty);
        const std::uint64_t payload_size = get_u64_le(bytes, ::aura::scale::kFortyEight);
        const std::uint64_t total_size = get_u64_le(bytes, ::aura::scale::kFiftySix);
        const std::uint64_t overall_checksum = get_u64_le(bytes, ::aura::scale::kBits64);
        const std::uint32_t build_sha_len = get_u32_le(bytes, 72);
        const std::uint64_t base_checksum = get_u64_le(bytes, ::aura::scale::kEighty);

        const bool is_delta = (flags & kFlagDeltaOverlay) != 0;
        if (magic != kSuperBundleMagic || version != kSuperBundleVersion ||
            is_delta != expect_delta || config_bits != expected_config_bits || entry_count == 0 ||
            entry_count > kMaxEntryCount || total_size != fsize ||
            build_sha_len > kMaxBuildShaLen) {
            return false;
        }
        if (expect_delta && (base_checksum == 0 || base_checksum != expected_base_checksum))
            return false;

        const std::uint64_t sha_padded = (static_cast<std::uint64_t>(build_sha_len) + 7u) & ~7ull;
        if (index_offset != kHeaderBytes + sha_padded || index_offset > fsize ||
            index_size > fsize - index_offset || payload_offset < index_offset + index_size ||
            payload_offset > fsize || payload_size > fsize - payload_offset ||
            (payload_offset & 7u) != 0) {
            return false;
        }

        const auto sha_slice = bytes.subspan(kHeaderBytes, build_sha_len);
        const std::string_view file_sha(reinterpret_cast<const char*>(sha_slice.data()),
                                        sha_slice.size());
        if (file_sha != expected_build_sha)
            return false;

        if (compute_metadata_checksum(bytes.subspan(0, static_cast<std::size_t>(payload_offset))) !=
            overall_checksum) {
            checksum_failures.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        std::vector<SuperBundleEntryMeta> parsed;
        parsed.reserve(entry_count);

        auto pos = static_cast<std::size_t>(index_offset);
        const auto index_end = static_cast<std::size_t>(index_offset + index_size);
        for (std::uint32_t idx = 0; idx < entry_count; ++idx) {
            if (pos + ::aura::scale::kFiftySix > index_end)
                return false;
            const std::uint32_t path_len = get_u32_le(bytes, pos);
            const std::uint32_t wave = get_u32_le(bytes, pos + 4);
            const std::uint32_t eflags = get_u32_le(bytes, pos + 8);
            const std::uint64_t body_hash = get_u64_le(bytes, pos + ::aura::scale::kBits16);
            const std::uint64_t interface_hash =
                get_u64_le(bytes, pos + ::aura::scale::kTwentyFour);
            const std::uint64_t blob_offset = get_u64_le(bytes, pos + ::aura::scale::kBits32);
            const std::uint64_t blob_size = get_u64_le(bytes, pos + ::aura::scale::kForty);
            const std::uint64_t blob_checksum = get_u64_le(bytes, pos + ::aura::scale::kFortyEight);
            pos += ::aura::scale::kFiftySix;

            if (path_len == 0 || path_len > kMaxPathLen)
                return false;
            const std::size_t path_padded =
                (static_cast<std::size_t>(path_len) + 7u) & ~std::size_t{7u};
            if (pos + path_padded > index_end)
                return false;
            if (blob_offset < payload_offset || (blob_offset & 7u) != 0 || blob_offset > fsize ||
                blob_size == 0 || blob_size > fsize - blob_offset) {
                return false;
            }

            const auto slice = bytes.subspan(static_cast<std::size_t>(blob_offset),
                                             static_cast<std::size_t>(blob_size));
            if (fast_hash_bytes(slice) != blob_checksum) {
                checksum_failures.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            const std::size_t pad = (8u - (static_cast<std::size_t>(blob_size) & 7u)) & 7u;
            const std::size_t pad_off =
                static_cast<std::size_t>(blob_offset) + static_cast<std::size_t>(blob_size);
            if (pad > 0 &&
                (pad_off + pad > fsize || !all_zero_bytes(bytes.subspan(pad_off, pad)))) {
                checksum_failures.fetch_add(1, std::memory_order_relaxed);
                return false;
            }

            const auto path_slice = bytes.subspan(pos, path_len);
            SuperBundleEntryMeta meta;
            meta.module_path.assign(reinterpret_cast<const char*>(path_slice.data()),
                                    path_slice.size());
            meta.body_hash = body_hash;
            meta.interface_hash = interface_hash;
            meta.wave = wave;
            meta.flags = eflags;
            meta.blob_offset = blob_offset;
            meta.blob_size = blob_size;
            meta.blob_checksum = blob_checksum;
            pos += path_padded;
            parsed.push_back(std::move(meta));
        }

        out.raw_ptr = bytes.data();
        out.file_size = fsize;
        out.flags = flags;
        out.wave_count = wave_count;
        out.overall_checksum = overall_checksum;
        out.base_checksum = base_checksum;
        out.entries = std::move(parsed);
        return true;
    }

} // namespace

SuperBundleReader::SuperBundleReader() = default;

SuperBundleReader::~SuperBundleReader() {
    close();
}

void SuperBundleReader::close() {
    if (pool_) {
        pool_->shutdown();
        pool_.reset();
    }
    pending_jobs_.store(0, std::memory_order_release);
    pending_jobs_.notify_all();
    predecode_sink_.reset();
    slots_.clear();
    by_path_.clear();
    base_hashes_.clear();
    entries_.clear();
    entry_from_delta_.clear();
    delta_mmap_pin_.reset();
    delta_base_ = nullptr;
    delta_file_size_ = 0;
    delta_entry_count_ = 0;
    mmap_pin_.reset();
    base_ = nullptr;
    file_size_ = 0;
    base_checksum_ = 0;
    base_file_size_ = 0;
    read_only_ = false;
    wave_count_ = 0;
}

bool SuperBundleReader::open(const std::string& bundle_path, std::string_view expected_build_sha,
                             std::uint32_t expected_config_bits, bool allow_readonly_deploy) {
    close();
    if (bundle_path.empty())
        return false;

    bool parent_ro = false;
    if (!parent_dir_trusted(bundle_path, allow_readonly_deploy, /*require_writable=*/false,
                            &parent_ro)) {
        return false;
    }

    const int file_fd = aura_open_readonly_nofollow(bundle_path.c_str());
    if (file_fd < 0)
        return false;

    struct stat stat_buf{};
    if (::fstat(file_fd, &stat_buf) != 0) {
        ::close(file_fd);
        return false;
    }

    const auto shared_write = static_cast<mode_t>(S_IWGRP) | static_cast<mode_t>(S_IWOTH);
    const uid_t my_uid = ::geteuid();
    const bool owner_ok =
        (stat_buf.st_uid == my_uid) || (allow_readonly_deploy && stat_buf.st_uid == 0);
    if (!S_ISREG(stat_buf.st_mode) || !owner_ok || (stat_buf.st_mode & shared_write) != 0 ||
        stat_buf.st_size < static_cast<off_t>(kHeaderBytes)) {
        ::close(file_fd);
        return false;
    }

    const auto fsize = static_cast<std::size_t>(stat_buf.st_size);
    void* mapped = ::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE, file_fd, 0);
    ::close(file_fd);
    if (mapped == MAP_FAILED)
        return false;

    // Hint kernel to read ahead sequentially for contiguous super-bundle access.
    (void)::madvise(mapped, fsize, MADV_WILLNEED);

    auto region = std::make_shared<MmapRegion>(mapped, fsize);
    const auto* raw_ptr = static_cast<const std::uint8_t*>(mapped);
    const std::span<const std::uint8_t> bytes(raw_ptr, fsize);

    ParsedBundleMmap base_parsed;
    if (!parse_and_verify_bundle_bytes(bytes, expected_build_sha, expected_config_bits,
                                       /*expect_delta=*/false, /*expected_base_checksum=*/0,
                                       checksum_failures_, base_parsed)) {
        return false;
    }

    const bool is_ro = parent_ro || ((base_parsed.flags & kFlagReadOnlyDeploy) != 0) ||
                       ((stat_buf.st_mode & S_IWUSR) == 0);

    std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash, std::equal_to<>>
        by_path;
    by_path.reserve(base_parsed.entries.size());
    std::unordered_map<std::string, std::pair<std::uint64_t, std::uint64_t>> base_hashes;
    base_hashes.reserve(base_parsed.entries.size());
    std::vector<std::uint8_t> from_delta(base_parsed.entries.size(), 0);
    for (std::size_t idx = 0; idx < base_parsed.entries.size(); ++idx) {
        const auto& meta = base_parsed.entries[idx];
        by_path[meta.module_path] = idx;
        base_hashes[meta.module_path] = {meta.body_hash, meta.interface_hash};
    }

    std::uint32_t combined_waves = base_parsed.wave_count;
    std::shared_ptr<MmapRegion> delta_region;
    const std::uint8_t* delta_ptr = nullptr;
    std::size_t delta_size = 0;
    std::size_t delta_count = 0;

    // Load optional companion .abfb.delta overlay in writable mode.
    if (!is_ro) {
        const std::string dpath = delta_bundle_path(bundle_path);
        const int delta_fd = aura_open_readonly_nofollow(dpath.c_str());
        if (delta_fd >= 0) {
            struct stat delta_stat{};
            const bool stat_ok = (::fstat(delta_fd, &delta_stat) == 0);
            const bool delta_trust_ok = stat_ok && S_ISREG(delta_stat.st_mode) &&
                                        delta_stat.st_uid == my_uid &&
                                        (delta_stat.st_mode & shared_write) == 0 &&
                                        delta_stat.st_size >= static_cast<off_t>(kHeaderBytes);
            if (delta_trust_ok) {
                const auto dfsize = static_cast<std::size_t>(delta_stat.st_size);
                void* dmapped = ::mmap(nullptr, dfsize, PROT_READ, MAP_PRIVATE, delta_fd, 0);
                ::close(delta_fd);
                if (dmapped != MAP_FAILED) {
                    (void)::madvise(dmapped, dfsize, MADV_WILLNEED);
                    auto dregion = std::make_shared<MmapRegion>(dmapped, dfsize);
                    const auto* draw_ptr = static_cast<const std::uint8_t*>(dmapped);
                    ParsedBundleMmap delta_parsed;
                    if (parse_and_verify_bundle_bytes(
                            std::span<const std::uint8_t>(draw_ptr, dfsize), expected_build_sha,
                            expected_config_bits, /*expect_delta=*/true,
                            base_parsed.overall_checksum, checksum_failures_, delta_parsed)) {
                        delta_region = std::move(dregion);
                        delta_ptr = draw_ptr;
                        delta_size = dfsize;
                        delta_count = delta_parsed.entries.size();
                        if (delta_parsed.wave_count > combined_waves)
                            combined_waves = delta_parsed.wave_count;
                        for (auto& dmeta : delta_parsed.entries) {
                            const auto existing = by_path.find(dmeta.module_path);
                            if (existing != by_path.end()) {
                                base_parsed.entries[existing->second] = std::move(dmeta);
                                from_delta[existing->second] = 1;
                            } else {
                                const std::size_t new_idx = base_parsed.entries.size();
                                by_path[dmeta.module_path] = new_idx;
                                base_parsed.entries.push_back(std::move(dmeta));
                                from_delta.push_back(1);
                            }
                        }
                        mmap_count_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            } else {
                ::close(delta_fd);
            }
        }
    }

    mmap_pin_ = std::move(region);
    base_ = raw_ptr;
    file_size_ = fsize;
    base_checksum_ = base_parsed.overall_checksum;
    base_file_size_ = fsize;
    read_only_ = is_ro;
    wave_count_ = combined_waves;
    delta_mmap_pin_ = std::move(delta_region);
    delta_base_ = delta_ptr;
    delta_file_size_ = delta_size;
    delta_entry_count_ = delta_count;
    entries_ = std::move(base_parsed.entries);
    entry_from_delta_ = std::move(from_delta);
    by_path_ = std::move(by_path);
    base_hashes_ = std::move(base_hashes);
    slots_.clear();
    slots_.reserve(entries_.size());
    for (std::size_t idx = 0; idx < entries_.size(); ++idx)
        slots_.push_back(std::make_unique<PredecodeSlot>());
    mmap_count_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void SuperBundleReader::start_wave_predecode(DecodeFn decoder, std::size_t max_threads) {
    if (!valid() || !decoder || entries_.empty())
        return;
    if (pool_)
        return;

    aura::offload::OffloadPool::Config cfg;
    if (max_threads > 0) {
        cfg.threads = max_threads;
    } else {
        const auto hw_threads = static_cast<std::size_t>(std::thread::hardware_concurrency());
        cfg.threads = std::clamp<std::size_t>(hw_threads, 2, 8);
    }
    cfg.queue_cap = std::max<std::size_t>(::aura::scale::kTwoHundredFiftySix,
                                          entries_.size() + ::aura::scale::kBits16);
    cfg.class_queue_cap = cfg.queue_cap;

    predecode_sink_ = std::make_unique<PredecodeSink>(pending_jobs_);
    pool_ = std::make_unique<aura::offload::OffloadPool>(cfg);

    const auto shared_decoder = std::make_shared<DecodeFn>(std::move(decoder));
    const auto empty_input = std::make_shared<aura::offload::SnapshotInput>();

    // Entries are already ordered by (wave, load_order), so submitting in order
    // pre-decodes wave 0 first, then wave 1, etc. across offload:* workers.
    for (std::size_t idx = 0; idx < entries_.size(); ++idx) {
        pending_jobs_.fetch_add(1, std::memory_order_acq_rel);
        const auto ticket = std::make_shared<aura::offload::Ticket>();
        const auto status = pool_->try_submit(
            [this, idx, shared_decoder](const aura::offload::SnapshotInput& /*in*/,
                                        const std::stop_token& stop) -> aura::offload::Result {
                aura::offload::Result res;
                if (stop.stop_requested())
                    return res;
                auto& slot = *slots_[idx];
                const std::scoped_lock lock(slot.mtx);
                if (slot.attempted)
                    return res;
                slot.attempted = true;
                const auto& meta = entries_[idx];
                const bool use_delta = (entry_from_delta_[idx] != 0);
                const std::span<const std::uint8_t> mapped_all(
                    use_delta ? delta_base_ : base_, use_delta ? delta_file_size_ : file_size_);
                const auto slice = mapped_all.subspan(static_cast<std::size_t>(meta.blob_offset),
                                                      static_cast<std::size_t>(meta.blob_size));
                const auto& backing = use_delta ? delta_mmap_pin_ : mmap_pin_;
                auto decoded = (*shared_decoder)(slice.data(), slice.size(), backing);
                if (decoded != nullptr) {
                    slot.decoded = std::move(decoded);
                    predecoded_ready_.fetch_add(1, std::memory_order_relaxed);
                }
                return res;
            },
            empty_input, ticket, predecode_sink_.get(), aura::offload::OffloadClass::Compile);
        if (status != aura::offload::SubmitStatus::Accepted) {
            const auto prev = pending_jobs_.fetch_sub(1, std::memory_order_acq_rel);
            if (prev == 1)
                pending_jobs_.notify_all();
        }
    }
    // Issue #6342: predecode submits one finite batch. Keep startup
    // asynchronous, but do not retain eight idle workers for the reader's
    // lifetime. The pool object remains non-null to preserve start idempotency.
    pool_->drain_and_exit();
}

void SuperBundleReader::wait_predecode_idle() {
    while (const auto rem = pending_jobs_.load(std::memory_order_acquire)) {
        pending_jobs_.wait(rem, std::memory_order_acquire);
    }
}

std::shared_ptr<void> SuperBundleReader::lookup(std::string_view module_path,
                                                std::uint64_t expected_body_hash,
                                                const DecodeFn& fallback_decoder,
                                                bool* out_was_predecoded) {
    if (out_was_predecoded != nullptr)
        *out_was_predecoded = false;
    if (!valid()) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const auto found = by_path_.find(module_path);
    if (found == by_path_.end()) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const std::size_t idx = found->second;
    const auto& meta = entries_[idx];
    if (meta.body_hash != expected_body_hash) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    auto& slot = *slots_[idx];
    const std::scoped_lock lock(slot.mtx);
    if (slot.attempted) {
        if (slot.decoded != nullptr) {
            hits_.fetch_add(1, std::memory_order_relaxed);
            predecoded_hits_.fetch_add(1, std::memory_order_relaxed);
            if (out_was_predecoded != nullptr)
                *out_was_predecoded = true;
            return slot.decoded;
        }
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    slot.attempted = true;
    const bool use_delta = (entry_from_delta_[idx] != 0);
    const std::span<const std::uint8_t> mapped_all(use_delta ? delta_base_ : base_,
                                                   use_delta ? delta_file_size_ : file_size_);
    const auto slice = mapped_all.subspan(static_cast<std::size_t>(meta.blob_offset),
                                          static_cast<std::size_t>(meta.blob_size));
    if (!fallback_decoder) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const auto& backing = use_delta ? delta_mmap_pin_ : mmap_pin_;
    auto decoded = fallback_decoder(slice.data(), slice.size(), backing);
    if (decoded == nullptr) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    slot.decoded = decoded;
    hits_.fetch_add(1, std::memory_order_relaxed);
    return decoded;
}

bool SuperBundleReader::contains_matching(std::string_view module_path,
                                          std::uint64_t expected_body_hash) const {
    if (!valid())
        return false;
    const auto found = by_path_.find(module_path);
    if (found == by_path_.end())
        return false;
    return entries_[found->second].body_hash == expected_body_hash;
}

bool SuperBundleReader::find_reusable_slice(const CoLoadRecord& rec, ReusableSlice& out) const {
    if (!valid() || rec.module_path.empty())
        return false;
    const auto found = by_path_.find(rec.module_path);
    if (found == by_path_.end())
        return false;
    const std::size_t idx = found->second;
    const auto& meta = entries_[idx];
    if (meta.body_hash != rec.body_hash || meta.interface_hash != rec.interface_hash)
        return false;
    const bool use_delta = (entry_from_delta_[idx] != 0);
    const std::span<const std::uint8_t> mapped_all(use_delta ? delta_base_ : base_,
                                                   use_delta ? delta_file_size_ : file_size_);
    if (meta.blob_offset > mapped_all.size() ||
        meta.blob_size > mapped_all.size() - meta.blob_offset)
        return false;
    const auto slice = mapped_all.subspan(static_cast<std::size_t>(meta.blob_offset),
                                          static_cast<std::size_t>(meta.blob_size));
    out.data = slice.data();
    out.size = slice.size();
    out.checksum = meta.blob_checksum;
    out.backing_pin = use_delta ? delta_mmap_pin_ : mmap_pin_;
    return true;
}

bool SuperBundleReader::matches_base_entry(const CoLoadRecord& rec) const {
    if (!valid() || rec.module_path.empty())
        return false;
    const auto found = base_hashes_.find(rec.module_path);
    if (found == base_hashes_.end())
        return false;
    return found->second.first == rec.body_hash && found->second.second == rec.interface_hash;
}

std::vector<CoLoadRecord> SuperBundleReader::delta_records() const {
    std::vector<CoLoadRecord> out;
    if (!valid() || delta_entry_count_ == 0)
        return out;
    out.reserve(delta_entry_count_);
    std::uint32_t order = 0;
    for (std::size_t idx = 0; idx < entries_.size(); ++idx) {
        if (entry_from_delta_[idx] == 0)
            continue;
        const auto& meta = entries_[idx];
        CoLoadRecord rec;
        rec.module_path = meta.module_path;
        rec.body_hash = meta.body_hash;
        rec.interface_hash = meta.interface_hash;
        rec.wave = meta.wave;
        rec.load_order = order++;
        out.push_back(std::move(rec));
    }
    return out;
}

SuperBundleStats SuperBundleReader::stats() const {
    SuperBundleStats stats_out;
    stats_out.open = valid();
    stats_out.read_only = read_only_;
    stats_out.mmap_count = mmap_count_.load(std::memory_order_relaxed);
    stats_out.entry_count = entries_.size();
    stats_out.wave_count = wave_count_;
    stats_out.hits = hits_.load(std::memory_order_relaxed);
    stats_out.misses = misses_.load(std::memory_order_relaxed);
    stats_out.predecoded_ready = predecoded_ready_.load(std::memory_order_relaxed);
    stats_out.predecoded_hits = predecoded_hits_.load(std::memory_order_relaxed);
    stats_out.checksum_failures = checksum_failures_.load(std::memory_order_relaxed);
    return stats_out;
}

} // namespace aura::compiler::bundle
