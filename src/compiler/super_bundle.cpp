// super_bundle.cpp - Issue #6104 (I6): Co-Load Super-Bundle (.abfb single-file
// contiguous mmap) + offload:* wave-parallel pre-decoding & read-only deploy.
#include "compiler/super_bundle.hh"
#include "offload/offload_pool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <limits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <ios>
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
    constexpr std::size_t kHeaderBytes = 80;
    constexpr std::size_t kChecksumFieldOffset = 64;
    constexpr std::size_t kMaxBuildShaLen = 256;
    constexpr std::size_t kMaxEntryCount = 65536;
    constexpr std::size_t kMaxPathLen = 4096;
    constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
    constexpr std::uint64_t kFnvPrime = 1099511628211ull;

    std::uint64_t fnv1a_update(std::uint64_t hash, std::span<const std::uint8_t> bytes) noexcept {
        for (const std::uint8_t byte : bytes) {
            hash ^= static_cast<std::uint64_t>(byte);
            hash *= kFnvPrime;
        }
        return hash;
    }

    std::uint64_t fnv1a_bytes(std::span<const std::uint8_t> bytes) noexcept {
        return fnv1a_update(kFnvOffsetBasis, bytes);
    }

    std::uint64_t compute_bundle_checksum(std::span<const std::uint8_t> bytes) noexcept {
        if (bytes.size() < kHeaderBytes)
            return 0;
        std::uint64_t hash = fnv1a_update(kFnvOffsetBasis, bytes.subspan(0, kChecksumFieldOffset));
        const std::size_t after_off = kChecksumFieldOffset + 8;
        if (bytes.size() > after_off)
            hash = fnv1a_update(hash, bytes.subspan(after_off));
        return hash;
    }

    void put_u32_le(std::vector<std::uint8_t>& out, std::uint32_t val) {
        out.push_back(static_cast<std::uint8_t>(val & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((val >> 8u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((val >> 16u) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((val >> 24u) & 0xFFu));
    }

    void put_u64_le(std::vector<std::uint8_t>& out, std::uint64_t val) {
        for (unsigned shift = 0; shift < 64; shift += 8)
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
                        bool read_only_deploy) {
    if (bundle_path.empty() || records.empty() || build_sha.size() > kMaxBuildShaLen)
        return false;
    if (!parent_dir_trusted(bundle_path, /*allow_root_readonly=*/false,
                            /*require_writable=*/true)) {
        return false;
    }

    // Deduplicate by module_path (keep last) and sort by (wave, load_order).
    std::unordered_map<std::string, CoLoadRecord> dedup;
    dedup.reserve(records.size());
    for (const auto& rec : records) {
        if (!rec.module_path.empty() && !rec.abfc_path.empty())
            dedup[rec.module_path] = rec;
    }
    std::vector<CoLoadRecord> ordered;
    ordered.reserve(dedup.size());
    for (auto& [key, rec] : dedup) {
        (void)key;
        ordered.push_back(std::move(rec));
    }
    std::sort(ordered.begin(), ordered.end(), [](const CoLoadRecord& lhs, const CoLoadRecord& rhs) {
        if (lhs.wave != rhs.wave)
            return lhs.wave < rhs.wave;
        if (lhs.load_order != rhs.load_order)
            return lhs.load_order < rhs.load_order;
        return lhs.module_path < rhs.module_path;
    });

    struct LoadedSlice {
        CoLoadRecord rec;
        std::vector<std::uint8_t> bytes;
        std::uint64_t checksum = 0;
        std::uint64_t blob_offset = 0;
    };
    std::vector<LoadedSlice> slices;
    slices.reserve(ordered.size());
    std::uint32_t max_wave = 0;
    for (auto& rec : ordered) {
        if (rec.module_path.size() > kMaxPathLen)
            continue;
        std::vector<std::uint8_t> bytes;
        if (!read_trusted_abfc_file(rec.abfc_path, bytes))
            continue;
        LoadedSlice slice;
        slice.checksum = fnv1a_bytes(bytes);
        if (rec.wave > max_wave)
            max_wave = rec.wave;
        slice.rec = std::move(rec);
        slice.bytes = std::move(bytes);
        slices.push_back(std::move(slice));
        if (slices.size() >= kMaxEntryCount)
            break;
    }
    if (slices.empty())
        return false;

    const std::uint32_t wave_count = max_wave + 1;
    const std::uint32_t flags = read_only_deploy ? kFlagReadOnlyDeploy : 0u;

    // Precompute section sizes and payload offsets (all 8-byte aligned).
    const std::size_t sha_padded = (build_sha.size() + 7u) & ~std::size_t{7u};
    const std::uint64_t index_offset = kHeaderBytes + sha_padded;

    std::size_t index_bytes = 0;
    for (const auto& slice : slices) {
        const std::size_t path_padded = (slice.rec.module_path.size() + 7u) & ~std::size_t{7u};
        index_bytes += 56 + path_padded; // 4*4 + 5*8 = 56 bytes fixed per entry + padded path
    }
    const std::uint64_t payload_offset = (index_offset + index_bytes + 7u) & ~std::uint64_t{7u};

    std::uint64_t cur_payload = payload_offset;
    for (auto& slice : slices) {
        slice.blob_offset = cur_payload;
        cur_payload = (cur_payload + slice.bytes.size() + 7u) & ~std::uint64_t{7u};
    }
    const std::uint64_t payload_size = cur_payload - payload_offset;
    const std::uint64_t total_size = cur_payload;

    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(total_size));

    // Header (80 bytes)
    put_u32_le(out, kSuperBundleMagic);
    put_u32_le(out, kSuperBundleVersion);
    put_u32_le(out, flags);
    put_u32_le(out, config_bits);
    put_u32_le(out, static_cast<std::uint32_t>(slices.size()));
    put_u32_le(out, wave_count);
    put_u64_le(out, index_offset);
    put_u64_le(out, static_cast<std::uint64_t>(index_bytes));
    put_u64_le(out, payload_offset);
    put_u64_le(out, payload_size);
    put_u64_le(out, total_size);
    put_u64_le(out, 0); // overall_checksum placeholder at offset 64
    put_u32_le(out, static_cast<std::uint32_t>(build_sha.size()));
    put_u32_le(out, 0); // reserved

    // Build SHA (padded to 8 bytes)
    out.insert(out.end(), build_sha.begin(), build_sha.end());
    pad_align8(out);

    // Index table
    for (const auto& slice : slices) {
        put_u32_le(out, static_cast<std::uint32_t>(slice.rec.module_path.size()));
        put_u32_le(out, slice.rec.wave);
        put_u32_le(out, 0); // entry flags
        put_u32_le(out, 0); // reserved
        put_u64_le(out, slice.rec.body_hash);
        put_u64_le(out, slice.rec.interface_hash);
        put_u64_le(out, slice.blob_offset);
        put_u64_le(out, static_cast<std::uint64_t>(slice.bytes.size()));
        put_u64_le(out, slice.checksum);
        out.insert(out.end(), slice.rec.module_path.begin(), slice.rec.module_path.end());
        pad_align8(out);
    }
    pad_align8(out);

    // Contiguous .abfc payloads
    for (const auto& slice : slices) {
        out.insert(out.end(), slice.bytes.begin(), slice.bytes.end());
        pad_align8(out);
    }

    if (out.size() != static_cast<std::size_t>(total_size))
        return false;

    const std::uint64_t overall = compute_bundle_checksum(out);
    write_u64_le_at(out, kChecksumFieldOffset, overall);

    const mode_t file_mode =
        read_only_deploy ? static_cast<mode_t>(0444) : static_cast<mode_t>(0600);
    return atomic_write_bytes(bundle_path, out, file_mode);
}

// ---- SuperBundleReader ------------------------------------------------------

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
    entries_.clear();
    mmap_pin_.reset();
    base_ = nullptr;
    file_size_ = 0;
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

    const std::uint32_t magic = get_u32_le(bytes, 0);
    const std::uint32_t version = get_u32_le(bytes, 4);
    const std::uint32_t flags = get_u32_le(bytes, 8);
    const std::uint32_t config_bits = get_u32_le(bytes, 12);
    const std::uint32_t entry_count = get_u32_le(bytes, 16);
    const std::uint32_t wave_count = get_u32_le(bytes, 20);
    const std::uint64_t index_offset = get_u64_le(bytes, 24);
    const std::uint64_t index_size = get_u64_le(bytes, 32);
    const std::uint64_t payload_offset = get_u64_le(bytes, 40);
    const std::uint64_t payload_size = get_u64_le(bytes, 48);
    const std::uint64_t total_size = get_u64_le(bytes, 56);
    const std::uint64_t overall_checksum = get_u64_le(bytes, 64);
    const std::uint32_t build_sha_len = get_u32_le(bytes, 72);

    if (magic != kSuperBundleMagic || version != kSuperBundleVersion ||
        config_bits != expected_config_bits || entry_count == 0 || entry_count > kMaxEntryCount ||
        total_size != fsize || build_sha_len > kMaxBuildShaLen) {
        return false;
    }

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

    if (compute_bundle_checksum(bytes) != overall_checksum) {
        checksum_failures_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    std::vector<SuperBundleEntryMeta> parsed;
    parsed.reserve(entry_count);
    std::unordered_map<std::string, std::size_t> by_path;
    by_path.reserve(entry_count);

    auto pos = static_cast<std::size_t>(index_offset);
    const auto index_end = static_cast<std::size_t>(index_offset + index_size);
    for (std::uint32_t idx = 0; idx < entry_count; ++idx) {
        if (pos + 56 > index_end)
            return false;
        const std::uint32_t path_len = get_u32_le(bytes, pos);
        const std::uint32_t wave = get_u32_le(bytes, pos + 4);
        const std::uint32_t eflags = get_u32_le(bytes, pos + 8);
        const std::uint64_t body_hash = get_u64_le(bytes, pos + 16);
        const std::uint64_t interface_hash = get_u64_le(bytes, pos + 24);
        const std::uint64_t blob_offset = get_u64_le(bytes, pos + 32);
        const std::uint64_t blob_size = get_u64_le(bytes, pos + 40);
        const std::uint64_t blob_checksum = get_u64_le(bytes, pos + 48);
        pos += 56;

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

        by_path[meta.module_path] = parsed.size();
        parsed.push_back(std::move(meta));
    }

    mmap_pin_ = std::move(region);
    base_ = raw_ptr;
    file_size_ = fsize;
    read_only_ =
        parent_ro || ((flags & kFlagReadOnlyDeploy) != 0) || ((stat_buf.st_mode & S_IWUSR) == 0);
    wave_count_ = wave_count;
    entries_ = std::move(parsed);
    by_path_ = std::move(by_path);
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
    cfg.queue_cap = std::max<std::size_t>(256, entries_.size() + 16);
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
                const std::span<const std::uint8_t> mapped_all(base_, file_size_);
                const auto slice = mapped_all.subspan(static_cast<std::size_t>(meta.blob_offset),
                                                      static_cast<std::size_t>(meta.blob_size));
                if (fnv1a_bytes(slice) != meta.blob_checksum) {
                    checksum_failures_.fetch_add(1, std::memory_order_relaxed);
                    return res;
                }
                auto decoded = (*shared_decoder)(slice.data(), slice.size(), mmap_pin_);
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
    const auto found = by_path_.find(std::string(module_path));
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
    const std::span<const std::uint8_t> mapped_all(base_, file_size_);
    const auto slice = mapped_all.subspan(static_cast<std::size_t>(meta.blob_offset),
                                          static_cast<std::size_t>(meta.blob_size));
    if (fnv1a_bytes(slice) != meta.blob_checksum) {
        checksum_failures_.fetch_add(1, std::memory_order_relaxed);
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (!fallback_decoder) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    auto decoded = fallback_decoder(slice.data(), slice.size(), mmap_pin_);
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
    const auto found = by_path_.find(std::string(module_path));
    if (found == by_path_.end())
        return false;
    return entries_[found->second].body_hash == expected_body_hash;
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
