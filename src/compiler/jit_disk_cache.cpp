// jit_disk_cache.cpp - Issue #6036: persistent JIT cache format/key/locking.
#include "compiler/jit_disk_cache.hh"

#include "compiler/adaptive_jit.hh"
#include "compiler/hash_meta.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-vararg,cppcoreguidelines-owning-memory,cppcoreguidelines-pro-bounds-array-to-pointer-decay,cert-err33-c,readability-identifier-length,readability-implicit-bool-conversion,bugprone-unchecked-string-to-number-conversion,bugprone-easily-swappable-parameters)
namespace aura::compiler::jit_cache {

namespace {

    constexpr unsigned char kMagic[8] = {'A', 'U', 'R', 'A', 'J', 'I', 'T', '1'};
    constexpr std::uint32_t kFormatVersion = 1;
    constexpr std::uint32_t kFlagProfileSeed = 2;
    constexpr std::size_t kHeaderSize = 36;

    void put32(std::string& out, std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<char>((v >> (i * 8)) & 0xffu));
    }

    void put64(std::string& out, std::uint64_t v) {
        for (int i = 0; i < 8; ++i)
            out.push_back(static_cast<char>((v >> (i * 8)) & 0xffu));
    }

    std::uint32_t get32(const unsigned char* p) noexcept {
        return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
               (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
    }

    std::uint64_t get64(const unsigned char* p) noexcept {
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i)
            v |= static_cast<std::uint64_t>(p[i]) << (i * 8);
        return v;
    }

    void mix_bytes(std::uint64_t& hash, std::string_view bytes) noexcept {
        for (const unsigned char c : bytes) {
            hash ^= c;
            hash *= ::aura::compiler::hash::kFnvPrime;
        }
    }

    std::string hex_key(std::uint64_t key) {
        char buf[17];
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(key));
        return std::string(buf);
    }

    bool write_all(int fd, const char* data, std::size_t size) noexcept {
        std::size_t off = 0;
        while (off < size) {
            const auto n = ::write(fd, data + off, size - off);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            off += static_cast<std::size_t>(n);
        }
        return true;
    }

    std::string make_header(std::uint32_t flags, std::uint64_t key, std::uint32_t len,
                            std::string_view payload) {
        std::uint64_t checksum = ::aura::compiler::hash::kFnvOffsetBasis;
        mix_bytes(checksum, std::string_view(reinterpret_cast<const char*>(kMagic), 8));
        std::string meta;
        put32(meta, kFormatVersion);
        put32(meta, flags);
        put64(meta, key);
        put32(meta, len);
        mix_bytes(checksum, meta);
        mix_bytes(checksum, payload);
        std::string out(reinterpret_cast<const char*>(kMagic), 8);
        out += meta;
        put64(out, checksum);
        return out;
    }

    std::uint64_t env_size_mb(const char* name, std::uint64_t fallback_mb) {
        const char* e = std::getenv(name);
        if (!e || !e[0])
            return fallback_mb;
        const long long v = std::atoll(e);
        return v <= 0 ? 0 : static_cast<std::uint64_t>(v);
    }

} // namespace

std::string normalize_ast(std::string_view source) {
    std::string out;
    out.reserve(source.size());
    bool in_string = false;
    bool escape = false;
    bool pending_space = false;
    for (std::size_t i = 0; i < source.size(); ++i) {
        const char c = source[i];
        if (!in_string && c == ';') {
            while (i + 1 < source.size() && source[i + 1] != '\n')
                ++i;
            pending_space = !out.empty();
            continue;
        }
        if (in_string) {
            out.push_back(c);
            if (escape) {
                escape = false;
            } else if (c == '\\') {
                escape = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            if (pending_space && !out.empty())
                out.push_back(' ');
            pending_space = false;
            in_string = true;
            out.push_back(c);
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space && !out.empty())
            out.push_back(' ');
        pending_space = false;
        out.push_back(c);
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
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    const auto s = dir_.string();
    if (!s.empty())
        ::chmod(s.c_str(), 0700);
}

Stats DiskCache::stats() const noexcept {
    std::scoped_lock lock(mu_);
    return stats_;
}

void DiskCache::reset_stats_for_test() noexcept {
    std::scoped_lock lock(mu_);
    stats_ = Stats{};
}

bool DiskCache::store_record(std::uint64_t key, std::string_view payload, std::uint32_t flags,
                             bool cacheable, const char* extension) {
    if (!cacheable) {
        std::scoped_lock lock(mu_);
        ++stats_.not_cacheable;
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    if (!std::filesystem::is_directory(dir_, ec))
        return false;
    const auto dir_s = dir_.string();
    ::chmod(dir_s.c_str(), 0700);
    const auto target = dir_ / (hex_key(key) + extension);
    static std::atomic<std::uint64_t> nonce{0};
    const auto temp =
        dir_ / ("." + hex_key(key) + ".tmp." + std::to_string(::getpid()) + "." +
                std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + "." +
                std::to_string(nonce.fetch_add(1)));
    const std::string header =
        make_header(flags, key, static_cast<std::uint32_t>(payload.size()), payload);
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return false;
    const bool ok = write_all(fd, header.data(), header.size()) &&
                    write_all(fd, payload.data(), payload.size());
    if (ok)
        (void)::fsync(fd);
    ::close(fd);
    if (!ok) {
        ::unlink(temp.c_str());
        return false;
    }
    if (::rename(temp.c_str(), target.c_str()) != 0) {
        ::unlink(temp.c_str());
        return false;
    }
    std::scoped_lock lock(mu_);
    ++stats_.writes;
    stats_.bytes += header.size() + payload.size();
    enforce_limits_locked();
    return true;
}

bool DiskCache::read_record(std::uint64_t key, std::uint32_t expected_flags, std::string& payload,
                            const char* extension) {
    const auto path = dir_ / (hex_key(key) + extension);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        std::scoped_lock lock(mu_);
        ++stats_.misses;
        ::aura::compiler::adaptive::note_disk_miss();
        return false;
    }
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        std::scoped_lock lock(mu_);
        ++stats_.misses;
        ::aura::compiler::adaptive::note_disk_miss();
        return false;
    }
    std::string bytes;
    char buf[4096];
    while (true) {
        const auto n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0)
            bytes.append(buf, n);
        if (n < sizeof(buf))
            break;
    }
    std::fclose(f);
    bool corrupt = bytes.size() < kHeaderSize || std::memcmp(bytes.data(), kMagic, 8) != 0;
    std::uint32_t flags = 0;
    std::uint32_t len = 0;
    std::uint64_t file_key = 0;
    std::uint64_t checksum = 0;
    std::string_view body;
    if (!corrupt) {
        const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
        const std::uint32_t version = get32(p + 8);
        flags = get32(p + 12);
        file_key = get64(p + 16);
        len = get32(p + 24);
        checksum = get64(p + 28);
        const std::size_t body_off = kHeaderSize;
        if (version != kFormatVersion || file_key != key || len != bytes.size() - body_off) {
            corrupt = true;
        } else {
            body = std::string_view(bytes.data() + body_off, len);
            std::uint64_t calc = ::aura::compiler::hash::kFnvOffsetBasis;
            mix_bytes(calc, std::string_view(bytes.data(), 8));
            mix_bytes(calc, std::string_view(bytes.data() + 8, 20));
            mix_bytes(calc, body);
            if (calc != checksum)
                corrupt = true;
        }
    }
    if (corrupt || flags != expected_flags) {
        std::error_code rm_ec;
        std::filesystem::remove(path, rm_ec);
        std::scoped_lock lock(mu_);
        ++stats_.corrupt;
        ++stats_.misses;
        ::aura::compiler::adaptive::note_disk_corrupt();
        ::aura::compiler::adaptive::note_disk_miss();
        return false;
    }
    payload.assign(body.data(), body.size());
    std::scoped_lock lock(mu_);
    ++stats_.hits;
    ::aura::compiler::adaptive::note_disk_hit();
    return true;
}

bool DiskCache::lookup(std::uint64_t key, std::string& artifact) {
    return read_record(key, 0, artifact, ".auc");
}

bool DiskCache::store(std::uint64_t key, std::string_view artifact, bool cacheable) {
    return store_record(key, artifact, 0, cacheable, ".auc");
}

bool DiskCache::lookup_profile_seed(std::uint64_t key, std::string& profile_seed) {
    return read_record(key, kFlagProfileSeed, profile_seed, ".seed");
}

bool DiskCache::store_profile_seed(std::uint64_t key, std::string_view profile_seed) {
    return store_record(key, profile_seed, kFlagProfileSeed, true, ".seed");
}

void DiskCache::enforce_limits_locked() noexcept {
    if (max_bytes_ == 0)
        return;
    std::error_code ec;
    struct Entry {
        std::filesystem::path path;
        std::uintmax_t size = 0;
        std::filesystem::file_time_type mtime{};
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    for (const auto& de : std::filesystem::directory_iterator(dir_, ec)) {
        if (ec || !de.is_regular_file(ec))
            continue;
        const auto name = de.path().filename().string();
        if (name.empty() || name[0] == '.')
            continue;
        Entry e;
        e.path = de.path();
        e.size = de.file_size(ec);
        e.mtime = de.last_write_time(ec);
        total += static_cast<std::uint64_t>(e.size);
        entries.push_back(std::move(e));
    }
    if (total <= max_bytes_) {
        stats_.bytes = total;
        return;
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });
    for (const auto& e : entries) {
        if (total <= max_bytes_)
            break;
        std::error_code rm_ec;
        if (std::filesystem::remove(e.path, rm_ec)) {
            total -= static_cast<std::uint64_t>(e.size);
            ++stats_.evictions;
        }
    }
    stats_.bytes = total;
}

bool disk_cache_enabled() noexcept {
    const char* e = std::getenv("AURA_JIT_CACHE");
    return !(e && e[0] == '0');
}

DiskCache& global_disk_cache() {
    static DiskCache cache = [] {
        std::filesystem::path dir;
        if (const char* e = std::getenv("AURA_JIT_CACHE_DIR"); e && e[0])
            dir = e;
        else if (const char* x = std::getenv("XDG_CACHE_HOME"); x && x[0])
            dir = std::filesystem::path(x) / "aura" / "jit";
        else if (const char* h = std::getenv("HOME"); h && h[0])
            dir = std::filesystem::path(h) / ".cache" / "aura" / "jit";
        else
            dir = std::filesystem::temp_directory_path() / "aura-jit";
        const auto mb = env_size_mb("AURA_JIT_CACHE_MB", 64);
        return DiskCache(std::move(dir), mb * 1024ull * 1024ull);
    }();
    return cache;
}

// NOLINTEND
} // namespace aura::compiler::jit_cache
