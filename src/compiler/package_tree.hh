#include "core/scale_constants.hh"
// package_tree.hh — canonical source-tree hash shared by aura.lock and the
// package cache. POSIX ustar: regular files, paths sorted by raw bytes, mode
// 0755 when any execute bit is set and 0644 otherwise, mtime uid and gid
// zero, two trailing 512-byte zero blocks, no 10 KiB record pad. `.git` is
// skipped. The digest is `sha256:` plus 64 lowercase hex digits.
#ifndef AURA_COMPILER_PACKAGE_TREE_HH
#define AURA_COMPILER_PACKAGE_TREE_HH

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace aura::pkg {

namespace fs = std::filesystem;

constexpr std::size_t kMaxFile = std::size_t{32} * 1024 * 1024;
constexpr std::size_t kMaxTar = std::size_t{64} * 1024 * 1024;

inline bool hex_digits(std::string_view text, std::size_t width) {
    if (text.size() != width)
        return false;
    for (const char c : text) {
        if (c >= '0' && c <= '9')
            continue;
        if (c >= 'a' && c <= 'f')
            continue;
        return false;
    }
    return true;
}

inline void lower_ascii(std::string& text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
}

inline std::string trim_copy(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t' ||
                                   text[begin] == '\n' || text[begin] == '\r'))
        ++begin;
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\n' ||
                           text[end - 1] == '\r'))
        --end;
    return std::string(text.substr(begin, end - begin));
}

inline bool read_binary(const fs::path& path, std::string& out, std::string& error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = std::format("error: cannot read {}", path.string());
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (in.bad()) {
        error = std::format("error: cannot read {}", path.string());
        return false;
    }
    if (out.size() > kMaxFile) {
        error = std::format("error: {} is too large to hash", path.string());
        return false;
    }
    return true;
}

inline constexpr std::uint32_t rotr(std::uint32_t value, std::uint32_t bits) {
    return (value >> bits) | (value << (32U - bits));
}

struct Sha256 {
    std::array<std::uint32_t, 8> state{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                       0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    std::uint64_t bits = 0;
    std::array<std::uint8_t, ::aura::scale::kBits64> block{};
    std::size_t used = 0;
    bool overflow = false;
};

inline void sha256_block(Sha256& hasher, const std::uint8_t block[64]) {
    static constexpr std::uint32_t k[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
        0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
        0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
        0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
        0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
        0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
        0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
        0xc67178f2U};
    std::uint32_t word[64];
    for (int index = 0; index < ::aura::scale::kBits16; ++index) {
        const std::size_t offset = static_cast<std::size_t>(index) * 4U;
        word[index] = (static_cast<std::uint32_t>(block[offset]) << 24U) |
                      (static_cast<std::uint32_t>(block[offset + 1]) << 16U) |
                      (static_cast<std::uint32_t>(block[offset + 2]) << 8U) |
                      static_cast<std::uint32_t>(block[offset + 3]);
    }
    for (int index = ::aura::scale::kBits16; index < ::aura::scale::kBits64; ++index) {
        const std::uint32_t small =
            rotr(word[index - 15], 7U) ^ rotr(word[index - 15], 18U) ^ (word[index - 15] >> 3U);
        const std::uint32_t big =
            rotr(word[index - 2], 17U) ^ rotr(word[index - 2], 19U) ^ (word[index - 2] >> 10U);
        word[index] = word[index - ::aura::scale::kBits16] + small + word[index - 7] + big;
    }
    std::uint32_t a = hasher.state[0];
    std::uint32_t b = hasher.state[1];
    std::uint32_t c = hasher.state[2];
    std::uint32_t d = hasher.state[3];
    std::uint32_t e = hasher.state[4];
    std::uint32_t f = hasher.state[5];
    std::uint32_t g = hasher.state[6];
    std::uint32_t h = hasher.state[7];
    for (int index = 0; index < ::aura::scale::kBits64; ++index) {
        const std::uint32_t s1 = rotr(e, 6U) ^ rotr(e, 11U) ^ rotr(e, 25U);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t t1 = h + s1 + ch + k[index] + word[index];
        const std::uint32_t s0 = rotr(a, 2U) ^ rotr(a, 13U) ^ rotr(a, 22U);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    hasher.state[0] += a;
    hasher.state[1] += b;
    hasher.state[2] += c;
    hasher.state[3] += d;
    hasher.state[4] += e;
    hasher.state[5] += f;
    hasher.state[6] += g;
    hasher.state[7] += h;
}

inline bool sha256_update(Sha256& hasher, const std::uint8_t* data, std::size_t size) {
    if (size > (std::numeric_limits<std::uint64_t>::max() - hasher.bits) / 8ULL) {
        hasher.overflow = true;
        return false;
    }
    hasher.bits += static_cast<std::uint64_t>(size) * 8ULL;
    while (size > 0) {
        const std::size_t room = 64U - hasher.used;
        const std::size_t take = size < room ? size : room;
        std::memcpy(hasher.block.data() + hasher.used, data, take);
        hasher.used += take;
        data += take;
        size -= take;
        if (hasher.used == 64U) {
            sha256_block(hasher, hasher.block.data());
            hasher.used = 0;
        }
    }
    return true;
}

inline void sha256_raw(Sha256& hasher, const std::uint8_t* data, std::size_t size) {
    while (size > 0) {
        const std::size_t room = 64U - hasher.used;
        const std::size_t take = size < room ? size : room;
        std::memcpy(hasher.block.data() + hasher.used, data, take);
        hasher.used += take;
        data += take;
        size -= take;
        if (hasher.used == 64U) {
            sha256_block(hasher, hasher.block.data());
            hasher.used = 0;
        }
    }
}

inline void sha256_finish(Sha256& hasher, std::uint8_t out[32]) {
    const std::uint64_t bits = hasher.bits;
    const std::uint8_t marker = 0x80U;
    sha256_raw(hasher, &marker, 1);
    const std::uint8_t zero = 0;
    while (hasher.used != 56U)
        sha256_raw(hasher, &zero, 1);
    std::uint8_t length[8];
    for (int index = 0; index < 8; ++index) {
        const unsigned shift = 56U - 8U * static_cast<unsigned>(index);
        length[index] = static_cast<std::uint8_t>((bits >> shift) & 0xffU);
    }
    sha256_raw(hasher, length, 8);
    for (int index = 0; index < 8; ++index) {
        const std::uint32_t word = hasher.state[static_cast<std::size_t>(index)];
        out[index * 4] = static_cast<std::uint8_t>((word >> 24U) & 0xffU);
        out[index * 4 + 1] = static_cast<std::uint8_t>((word >> 16U) & 0xffU);
        out[index * 4 + 2] = static_cast<std::uint8_t>((word >> 8U) & 0xffU);
        out[index * 4 + 3] = static_cast<std::uint8_t>(word & 0xffU);
    }
}

inline bool sha256_string(const std::string& bytes, std::string& hex, std::string& error) {
    Sha256 hasher;
    std::array<std::uint8_t, ::aura::scale::kBits64> chunk{};
    std::size_t filled = 0;
    for (const unsigned char c : bytes) {
        chunk[filled] = static_cast<std::uint8_t>(c);
        ++filled;
        if (filled == chunk.size()) {
            if (!sha256_update(hasher, chunk.data(), chunk.size())) {
                error = "error: hash input is too large";
                return false;
            }
            filled = 0;
        }
    }
    if (filled != 0 && !sha256_update(hasher, chunk.data(), filled)) {
        error = "error: hash input is too large";
        return false;
    }
    std::uint8_t digest[32];
    sha256_finish(hasher, digest);
    if (hasher.overflow) {
        error = "error: hash input is too large";
        return false;
    }
    static constexpr char kDigits[] = "0123456789abcdef";
    hex.clear();
    hex.resize(::aura::scale::kBits64);
    for (int index = 0; index < ::aura::scale::kBits32; ++index) {
        hex[static_cast<std::size_t>(index) * 2U] = kDigits[digest[index] >> 4U];
        hex[static_cast<std::size_t>(index) * 2U + 1U] = kDigits[digest[index] & 0x0fU];
    }
    return true;
}

struct HashedFile {
    std::string rel;
    std::string bytes;
    bool exec = false;
};

inline bool split_ustar(const std::string& path, std::string& name, std::string& prefix,
                        std::string& error) {
    if (path.size() <= 100U) {
        name = path;
        prefix.clear();
        return true;
    }
    std::vector<std::size_t> slash;
    for (std::size_t index = 0; index < path.size(); ++index) {
        if (path[index] == '/')
            slash.push_back(index);
    }
    for (const std::size_t cut : slash) {
        if (cut == 0 || cut + 1 >= path.size())
            continue;
        const std::size_t prefix_len = cut;
        const std::size_t name_len = path.size() - cut - 1U;
        if (prefix_len <= 155U && name_len <= 100U && name_len > 0) {
            prefix = path.substr(0, cut);
            name = path.substr(cut + 1U);
            return true;
        }
    }
    error = std::format("error: path \"{}\" is too long to hash", path);
    return false;
}

inline bool write_octal(char* dest, int digits, std::uint64_t value) {
    const int width = digits - 1;
    std::uint64_t limit = 1;
    for (int index = 0; index < width; ++index) {
        if (limit > (std::numeric_limits<std::uint64_t>::max() / 8ULL))
            return false;
        limit *= 8ULL;
    }
    if (value >= limit)
        return false;
    for (int index = width - 1; index >= 0; --index) {
        dest[index] = static_cast<char>('0' + static_cast<int>(value & 7ULL));
        value >>= 3ULL;
    }
    dest[width] = '\0';
    return true;
}

inline bool append_header(std::string& tar, const HashedFile& file, std::string& error) {
    std::string name;
    std::string prefix;
    if (!split_ustar(file.rel, name, prefix, error))
        return false;
    std::array<char, ::aura::scale::kFiveTwelve> header{};
    for (int index = 148; index < 156; ++index)
        header[static_cast<std::size_t>(index)] = ' ';
    for (std::size_t index = 0; index < name.size(); ++index)
        header[index] = name[index];
    for (std::size_t index = 0; index < prefix.size(); ++index)
        header[345U + index] = prefix[index];
    const unsigned mode = file.exec ? 0755U : 0644U;
    if (!write_octal(header.data() + ::aura::scale::kHundred, 8, mode) ||
        !write_octal(header.data() + 108, 8, 0) || !write_octal(header.data() + 116, 8, 0) ||
        !write_octal(header.data() + 124, 12, static_cast<std::uint64_t>(file.bytes.size())) ||
        !write_octal(header.data() + 136, 12, 0)) {
        error = std::format("error: cannot encode tar header for \"{}\"", file.rel);
        return false;
    }
    header[156] = '0';
    header[257] = 'u';
    header[258] = 's';
    header[259] = 't';
    header[260] = 'a';
    header[261] = 'r';
    header[263] = '0';
    header[264] = '0';
    unsigned sum = 0;
    for (const char byte : header)
        sum += static_cast<unsigned char>(byte);
    if (sum > 0777777U) {
        error = "error: tar checksum overflow";
        return false;
    }
    for (int index = 5; index >= 0; --index) {
        header[static_cast<std::size_t>(148 + index)] =
            static_cast<char>('0' + static_cast<int>(sum & 7U));
        sum >>= 3U;
    }
    header[154] = '\0';
    tar.append(header.data(), header.size());
    tar.append(file.bytes);
    const std::size_t pad = (512U - (file.bytes.size() % 512U)) % 512U;
    tar.append(pad, '\0');
    if (tar.size() > kMaxTar) {
        error = "error: source tree is too large to hash";
        return false;
    }
    return true;
}

inline bool collect_files(const fs::path& root, const fs::path& dir, bool skip_sidecars,
                          std::vector<HashedFile>& files, std::string& error) {
    std::error_code ec;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        error = std::format("error: cannot read {}: {}", dir.string(), ec.message());
        return false;
    }
    std::vector<fs::path> entries;
    const fs::directory_iterator end;
    while (it != end) {
        entries.push_back(it->path());
        it.increment(ec);
        if (ec) {
            error = std::format("error: cannot read {}: {}", dir.string(), ec.message());
            return false;
        }
    }
    std::sort(entries.begin(), entries.end());
    for (const fs::path& entry : entries) {
        const std::string name = entry.filename().string();
        if (name == ".git")
            continue;
        if (skip_sidecars && dir == root &&
            (name == "COMMIT" || name == "SOURCE" || name == "SIGNER" || name == "native"))
            continue;
        const fs::file_status st = fs::symlink_status(entry, ec);
        if (ec) {
            error = std::format("error: cannot stat {}: {}", entry.string(), ec.message());
            return false;
        }
        if (fs::is_symlink(st)) {
            error = std::format("error: symlink \"{}\" is not hashed", name);
            return false;
        }
        if (fs::is_directory(st)) {
            if (!collect_files(root, entry, skip_sidecars, files, error))
                return false;
            continue;
        }
        if (!fs::is_regular_file(st)) {
            error = std::format("error: \"{}\" is not a regular file", entry.string());
            return false;
        }
        const fs::path rel_path = fs::relative(entry, root, ec);
        if (ec) {
            error = std::format("error: cannot relativize {}", entry.string());
            return false;
        }
        HashedFile file;
        file.rel = rel_path.generic_string();
        if (file.rel.empty() || file.rel.starts_with('/') || file.rel == ".." ||
            file.rel.starts_with("../") || file.rel.find("/../") != std::string::npos) {
            error = std::format("error: path \"{}\" is not hashed", file.rel);
            return false;
        }
        const auto exec_bits =
            fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
        file.exec = (st.permissions() & exec_bits) != fs::perms::none;
        if (!read_binary(entry, file.bytes, error))
            return false;
        files.push_back(std::move(file));
    }
    return true;
}

inline bool hash_hashed_files(std::vector<HashedFile>& files, std::string& hash,
                              std::string& error) {
    std::sort(files.begin(), files.end(),
              [](const HashedFile& left, const HashedFile& right) { return left.rel < right.rel; });
    std::string tar;
    for (const HashedFile& file : files) {
        if (!append_header(tar, file, error))
            return false;
    }
    tar.append(::aura::scale::kOneK, '\0');
    std::string hex;
    if (!sha256_string(tar, hex, error))
        return false;
    hash = "sha256:" + hex;
    return true;
}

// Issue #5866: publish must hash the tag's tracked files, not every file in
// the worktree. A built native sidecar or a cache directory is ignored by
// git and absent from a fresh clone, so walking the worktree produced a
// digest the index checker could never reproduce. The caller passes the
// paths from `git ls-tree -r -z HEAD`; this reads their contents and modes
// from the clean checkout, exactly what the checker sees after cloning.
inline bool collect_listed_files(const fs::path& root, std::span<const std::string> rels,
                                 std::vector<HashedFile>& files, std::string& error) {
    const auto exec_bits = fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    for (const std::string& rel_text : rels) {
        if (rel_text.empty() || rel_text.front() == '/' || rel_text == ".." ||
            rel_text.starts_with("../") || rel_text.find("/../") != std::string::npos) {
            error = std::format("error: path \"{}\" is not hashed", rel_text);
            return false;
        }
        const fs::path rel(rel_text);
        const fs::path entry = root / rel;
        std::error_code ec;
        const fs::file_status st = fs::symlink_status(entry, ec);
        if (ec) {
            error = std::format("error: cannot stat {}: {}", entry.string(), ec.message());
            return false;
        }
        if (fs::is_symlink(st)) {
            error = std::format("error: symlink \"{}\" is not hashed", rel_text);
            return false;
        }
        if (!fs::is_regular_file(st)) {
            error = std::format("error: \"{}\" is not a regular file", entry.string());
            return false;
        }
        HashedFile file;
        file.rel = rel.generic_string();
        file.exec = (st.permissions() & exec_bits) != fs::perms::none;
        if (!read_binary(entry, file.bytes, error))
            return false;
        files.push_back(std::move(file));
    }
    return true;
}

inline bool canonical_tree_hash(const fs::path& root, bool skip_sidecars, std::string& hash,
                                std::string& error) {
    std::vector<HashedFile> files;
    if (!collect_files(root, root, skip_sidecars, files, error))
        return false;
    return hash_hashed_files(files, hash, error);
}

inline bool canonical_tree_hash_from_list(const fs::path& root, std::span<const std::string> rels,
                                          std::string& hash, std::string& error) {
    std::vector<HashedFile> files;
    if (!collect_listed_files(root, rels, files, error))
        return false;
    return hash_hashed_files(files, hash, error);
}


} // namespace aura::pkg

#endif // AURA_COMPILER_PACKAGE_TREE_HH
