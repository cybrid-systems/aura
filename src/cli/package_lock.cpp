// package_lock.cpp — minimal version selection and aura.lock (#5695).
//
// Constraints accumulate the way Go's build list does: every version that
// was required is expanded, including one that a later higher minimum
// replaces, and versions only move upward. The published tag that is
// recorded is the lowest one that satisfies the whole set. See
// package_lock.hh for the catalog layout and the canonical tar.

#include "cli/package_lock.hh"

#include "cli/package_manifest.hh"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <print>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aura::cli {
namespace {

    namespace fs = std::filesystem;

    constexpr std::size_t kMaxFile = std::size_t{32} * 1024 * 1024;
    constexpr std::size_t kMaxTar = std::size_t{64} * 1024 * 1024;

    struct Ver {
        int major = 0;
        int minor = 0;
        int patch = 0;
    };

    struct NativeArt {
        std::string target;
        std::string url;
        std::string sha256;
    };

    struct Release {
        std::string name;
        Ver ver;
        std::string version_text;
        std::string source;
        std::string commit;
        std::string tree_hash;
        std::string signer;
        std::vector<std::string> capabilities;
        std::vector<NativeArt> natives;
        Manifest manifest;
    };

    struct Req {
        std::string name;
        std::string source;
        bool has_constraint = false;
        VersionConstraint constraint;
    };

    struct Catalog {
        std::map<std::string, std::vector<Release>> by_name;
    };

    struct LockFile {
        std::vector<Release> packages;
    };

    int cmp_ver(const Ver& left, const Ver& right) {
        if (left.major != right.major)
            return left.major < right.major ? -1 : 1;
        if (left.minor != right.minor)
            return left.minor < right.minor ? -1 : 1;
        if (left.patch != right.patch)
            return left.patch < right.patch ? -1 : 1;
        return 0;
    }

    std::string format_ver(const Ver& ver) {
        return std::to_string(ver.major) + "." + std::to_string(ver.minor) + "." +
               std::to_string(ver.patch);
    }

    bool parse_number(std::string_view text, std::size_t& index, int& value) {
        if (index >= text.size() || text[index] < '0' || text[index] > '9')
            return false;
        if (text[index] == '0' && index + 1 < text.size() && text[index + 1] >= '0' &&
            text[index + 1] <= '9')
            return false;
        int acc = 0;
        while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
            const int digit = static_cast<int>(text[index] - '0');
            if (acc > (std::numeric_limits<int>::max() - digit) / 10)
                return false;
            acc = acc * 10 + digit;
            ++index;
        }
        value = acc;
        return true;
    }

    bool parse_exact_version(std::string_view text, Ver& out) {
        std::size_t index = 0;
        int parts[3] = {0, 0, 0};
        for (int part = 0; part < 3; ++part) {
            if (part > 0) {
                if (index >= text.size() || text[index] != '.')
                    return false;
                ++index;
            }
            if (!parse_number(text, index, parts[part]))
                return false;
        }
        if (index != text.size())
            return false;
        out.major = parts[0];
        out.minor = parts[1];
        out.patch = parts[2];
        return true;
    }

    Ver floor_of(const VersionConstraint& constraint) {
        Ver floor;
        floor.major = constraint.ver.major;
        floor.minor = constraint.ver.minor;
        floor.patch = constraint.ver.patch < 0 ? 0 : constraint.ver.patch;
        return floor;
    }

    bool bump(int value, int& out) {
        if (value == std::numeric_limits<int>::max())
            return false;
        out = value + 1;
        return true;
    }

    // Cargo caret/tilde bounds. `^0.1` stays below 0.2; `^0.0.3` stays below
    // 0.0.4; `^1.2` stays below 2.0. `~1.2` and `~1.2.3` stay below 1.3.
    bool satisfies(const Ver& ver, const VersionConstraint& constraint, std::string& error) {
        const Ver floor = floor_of(constraint);
        if (cmp_ver(ver, floor) < 0)
            return false;
        if (constraint.op == VersionOp::AtLeast)
            return true;
        if (constraint.op == VersionOp::Exact)
            return cmp_ver(ver, floor) == 0;
        Ver upper;
        upper.major = 0;
        upper.minor = 0;
        upper.patch = 0;
        if (constraint.op == VersionOp::Tilde) {
            if (constraint.ver.components <= 1) {
                if (!bump(floor.major, upper.major)) {
                    error = "error: version bound overflows";
                    return false;
                }
            } else {
                upper.major = floor.major;
                if (!bump(floor.minor, upper.minor)) {
                    error = "error: version bound overflows";
                    return false;
                }
            }
        } else if (floor.major > 0 || constraint.ver.components <= 1) {
            if (!bump(floor.major, upper.major)) {
                error = "error: version bound overflows";
                return false;
            }
        } else if (floor.minor > 0 || constraint.ver.components == 2) {
            if (!bump(floor.minor, upper.minor)) {
                error = "error: version bound overflows";
                return false;
            }
        } else if (!bump(floor.patch, upper.patch)) {
            error = "error: version bound overflows";
            return false;
        }
        if (!error.empty())
            return false;
        return cmp_ver(ver, upper) < 0;
    }

    bool hex_digits(std::string_view text, std::size_t width) {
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

    void lower_ascii(std::string& text) {
        for (char& c : text) {
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        }
    }

    std::string trim_copy(std::string_view text) {
        std::size_t begin = 0;
        while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t' ||
                                       text[begin] == '\n' || text[begin] == '\r'))
            ++begin;
        std::size_t end = text.size();
        while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                               text[end - 1] == '\n' || text[end - 1] == '\r'))
            --end;
        return std::string(text.substr(begin, end - begin));
    }

    bool read_binary(const fs::path& path, std::string& out, std::string& error) {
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

    constexpr std::uint32_t rotr(std::uint32_t value, std::uint32_t bits) {
        return (value >> bits) | (value << (32U - bits));
    }

    struct Sha256 {
        std::array<std::uint32_t, 8> state{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                           0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
        std::uint64_t bits = 0;
        std::array<std::uint8_t, 64> block{};
        std::size_t used = 0;
        bool overflow = false;
    };

    void sha256_block(Sha256& hasher, const std::uint8_t block[64]) {
        static constexpr std::uint32_t k[64] = {
            0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U,
            0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
            0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U,
            0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
            0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
            0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
            0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
            0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
            0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU,
            0x5b9cca4fU, 0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
            0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};
        std::uint32_t word[64];
        for (int index = 0; index < 16; ++index) {
            const std::size_t offset = static_cast<std::size_t>(index) * 4U;
            word[index] = (static_cast<std::uint32_t>(block[offset]) << 24U) |
                          (static_cast<std::uint32_t>(block[offset + 1]) << 16U) |
                          (static_cast<std::uint32_t>(block[offset + 2]) << 8U) |
                          static_cast<std::uint32_t>(block[offset + 3]);
        }
        for (int index = 16; index < 64; ++index) {
            const std::uint32_t small =
                rotr(word[index - 15], 7U) ^ rotr(word[index - 15], 18U) ^ (word[index - 15] >> 3U);
            const std::uint32_t big =
                rotr(word[index - 2], 17U) ^ rotr(word[index - 2], 19U) ^ (word[index - 2] >> 10U);
            word[index] = word[index - 16] + small + word[index - 7] + big;
        }
        std::uint32_t a = hasher.state[0];
        std::uint32_t b = hasher.state[1];
        std::uint32_t c = hasher.state[2];
        std::uint32_t d = hasher.state[3];
        std::uint32_t e = hasher.state[4];
        std::uint32_t f = hasher.state[5];
        std::uint32_t g = hasher.state[6];
        std::uint32_t h = hasher.state[7];
        for (int index = 0; index < 64; ++index) {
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

    bool sha256_update(Sha256& hasher, const std::uint8_t* data, std::size_t size) {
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

    void sha256_raw(Sha256& hasher, const std::uint8_t* data, std::size_t size) {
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

    void sha256_finish(Sha256& hasher, std::uint8_t out[32]) {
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

    bool sha256_string(const std::string& bytes, std::string& hex, std::string& error) {
        Sha256 hasher;
        std::array<std::uint8_t, 64> chunk{};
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
        hex.resize(64);
        for (int index = 0; index < 32; ++index) {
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

    bool split_ustar(const std::string& path, std::string& name, std::string& prefix,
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

    bool write_octal(char* dest, int digits, std::uint64_t value) {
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

    bool append_header(std::string& tar, const HashedFile& file, std::string& error) {
        std::string name;
        std::string prefix;
        if (!split_ustar(file.rel, name, prefix, error))
            return false;
        std::array<char, 512> header{};
        for (int index = 148; index < 156; ++index)
            header[static_cast<std::size_t>(index)] = ' ';
        for (std::size_t index = 0; index < name.size(); ++index)
            header[index] = name[index];
        for (std::size_t index = 0; index < prefix.size(); ++index)
            header[345U + index] = prefix[index];
        const unsigned mode = file.exec ? 0755U : 0644U;
        if (!write_octal(header.data() + 100, 8, mode) || !write_octal(header.data() + 108, 8, 0) ||
            !write_octal(header.data() + 116, 8, 0) ||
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

    bool collect_files(const fs::path& root, const fs::path& dir, bool skip_sidecars,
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

    bool canonical_tree_hash(const fs::path& root, bool skip_sidecars, std::string& hash,
                             std::string& error) {
        std::vector<HashedFile> files;
        if (!collect_files(root, root, skip_sidecars, files, error))
            return false;
        std::sort(files.begin(), files.end(), [](const HashedFile& left, const HashedFile& right) {
            return left.rel < right.rel;
        });
        std::string tar;
        for (const HashedFile& file : files) {
            if (!append_header(tar, file, error))
                return false;
        }
        tar.append(1024, '\0');
        std::string hex;
        if (!sha256_string(tar, hex, error))
            return false;
        hash = "sha256:" + hex;
        return true;
    }

    std::string toml_quote(std::string_view text) {
        std::string out;
        out.push_back('"');
        for (const unsigned char c : text) {
            if (c == '\\' || c == '"') {
                out.push_back('\\');
                out.push_back(static_cast<char>(c));
            } else if (c == '\n') {
                out += "\\n";
            } else if (c == '\t') {
                out += "\\t";
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        out.push_back('"');
        return out;
    }

    std::string format_lock(const std::vector<Release>& packages) {
        std::string out = "version = 1\n";
        for (const Release& package : packages) {
            out += "\n[[package]]\n";
            out += "name = " + toml_quote(package.name) + "\n";
            out += "version = " + toml_quote(package.version_text) + "\n";
            out += "source = " + toml_quote(package.source) + "\n";
            if (!package.commit.empty())
                out += "commit = " + toml_quote(package.commit) + "\n";
            out += "tree-hash = " + toml_quote(package.tree_hash) + "\n";
            if (!package.signer.empty())
                out += "signer = " + toml_quote(package.signer) + "\n";
            if (!package.capabilities.empty()) {
                out += "capabilities = [";
                for (std::size_t index = 0; index < package.capabilities.size(); ++index) {
                    if (index != 0)
                        out += ", ";
                    out += toml_quote(package.capabilities[index]);
                }
                out += "]\n";
            }
            for (const NativeArt& native : package.natives) {
                out += "[[package.native]]\n";
                out += "target = " + toml_quote(native.target) + "\n";
                out += "url = " + toml_quote(native.url) + "\n";
                out += "sha256 = " + toml_quote(native.sha256) + "\n";
            }
        }
        return out;
    }

    class LockParser {
    public:
        LockParser(std::string_view input, std::string path_text)
            : text(input)
            , path(std::move(path_text)) {}

        bool parse(LockFile& out, std::string& error) {
            while (at < text.size()) {
                skip();
                if (at >= text.size())
                    break;
                if (text[at] == '[') {
                    if (!parse_header(out, error))
                        return false;
                    continue;
                }
                std::string key;
                const int key_line = line;
                if (!parse_key(key, error) || !expect('=', error))
                    return false;
                skip();
                if (native_open) {
                    if (!parse_native_key(key, key_line, error))
                        return false;
                } else if (package_open) {
                    if (!parse_package_key(key, key_line, error))
                        return false;
                } else if (key == "version") {
                    if (saw_version) {
                        error = locate(key_line, "duplicate key \"version\"");
                        return false;
                    }
                    if (!parse_lock_version(error))
                        return false;
                    saw_version = true;
                } else {
                    error = locate(key_line, std::format("unknown field \"{}\"", key));
                    return false;
                }
            }
            if (!finish_native(error) || !finish_package(error))
                return false;
            if (!saw_version) {
                error = locate(1, "missing lock version");
                return false;
            }
            if (lock_version != 1) {
                error = locate(version_line, "unsupported lock version");
                return false;
            }
            out.packages = std::move(packages);
            return true;
        }

    private:
        std::string_view text;
        std::string path;
        std::size_t at = 0;
        int line = 1;
        bool saw_version = false;
        int lock_version = 0;
        int version_line = 1;
        bool package_open = false;
        bool native_open = false;
        Release current;
        NativeArt native;
        bool saw_name = false;
        bool saw_pkg_version = false;
        bool saw_source = false;
        bool saw_tree = false;
        bool saw_target = false;
        bool saw_url = false;
        bool saw_sha = false;
        std::vector<Release> packages;

        std::string locate(int at_line, const std::string& message) const {
            return std::format("{}:{}: {}", path, at_line, message);
        }

        void skip() {
            while (at < text.size()) {
                const char c = text[at];
                if (c == ' ' || c == '\t' || c == '\n') {
                    if (c == '\n')
                        ++line;
                    ++at;
                    continue;
                }
                if (c == '#') {
                    while (at < text.size() && text[at] != '\n')
                        ++at;
                    continue;
                }
                break;
            }
        }

        bool expect(char want, std::string& error) {
            skip();
            if (at >= text.size() || text[at] != want) {
                error = locate(line, std::format("expected '{}'", want));
                return false;
            }
            ++at;
            return true;
        }

        bool parse_key(std::string& key, std::string& error) {
            if (at >= text.size()) {
                error = locate(line, "expected a key");
                return false;
            }
            const std::size_t begin = at;
            while (at < text.size()) {
                const char c = text[at];
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '_' || c == '-';
                if (!ok)
                    break;
                ++at;
            }
            if (begin == at) {
                error = locate(line, "expected a key");
                return false;
            }
            key.assign(text.substr(begin, at - begin));
            return true;
        }

        bool parse_string(std::string& value, std::string& error) {
            if (at >= text.size() || text[at] != '"') {
                error = locate(line, "expected a string");
                return false;
            }
            ++at;
            value.clear();
            while (at < text.size() && text[at] != '"') {
                if (text[at] == '\n') {
                    error = locate(line, "unterminated string");
                    return false;
                }
                if (text[at] == '\\') {
                    ++at;
                    if (at >= text.size()) {
                        error = locate(line, "unterminated string");
                        return false;
                    }
                    const char escaped = text[at];
                    if (escaped == '\\' || escaped == '"')
                        value.push_back(escaped);
                    else if (escaped == 'n')
                        value.push_back('\n');
                    else if (escaped == 't')
                        value.push_back('\t');
                    else {
                        error = locate(line, "bad string escape");
                        return false;
                    }
                    ++at;
                    continue;
                }
                value.push_back(text[at]);
                ++at;
            }
            if (at >= text.size() || text[at] != '"') {
                error = locate(line, "unterminated string");
                return false;
            }
            ++at;
            return true;
        }

        bool parse_string_array(std::vector<std::string>& values, std::string& error) {
            if (at >= text.size() || text[at] != '[') {
                error = locate(line, "expected a string array");
                return false;
            }
            ++at;
            values.clear();
            while (true) {
                skip();
                if (at < text.size() && text[at] == ']') {
                    ++at;
                    return true;
                }
                std::string item;
                if (!parse_string(item, error))
                    return false;
                values.push_back(std::move(item));
                skip();
                if (at < text.size() && text[at] == ',') {
                    ++at;
                    continue;
                }
                if (at < text.size() && text[at] == ']') {
                    ++at;
                    return true;
                }
                error = locate(line, "expected ',' or ']'");
                return false;
            }
        }

        bool parse_lock_version(std::string& error) {
            version_line = line;
            std::size_t index = at;
            int value = 0;
            std::string_view rest = text.substr(at);
            std::size_t local = 0;
            if (!parse_number(rest, local, value)) {
                error = locate(line, "lock version must be 1");
                return false;
            }
            index = at + local;
            at = index;
            lock_version = value;
            return true;
        }

        bool parse_header(LockFile& /*out*/, std::string& error) {
            const int header_line = line;
            if (!text.substr(at).starts_with("[[")) {
                error = locate(header_line, "expected [[package]]");
                return false;
            }
            at += 2;
            const std::size_t begin = at;
            while (at < text.size() && text[at] != ']')
                ++at;
            if (at + 1 >= text.size() || text[at] != ']' || text[at + 1] != ']') {
                error = locate(header_line, "unterminated table");
                return false;
            }
            const std::string name(text.substr(begin, at - begin));
            at += 2;
            if (name == "package") {
                if (!finish_native(error) || !finish_package(error))
                    return false;
                current = Release();
                package_open = true;
                saw_name = false;
                saw_pkg_version = false;
                saw_source = false;
                saw_tree = false;
                return true;
            }
            if (name == "package.native") {
                if (!package_open) {
                    error = locate(header_line, "[[package.native]] before [[package]]");
                    return false;
                }
                if (!finish_native(error))
                    return false;
                native = NativeArt();
                native_open = true;
                saw_target = false;
                saw_url = false;
                saw_sha = false;
                return true;
            }
            error = locate(header_line, std::format("unknown table \"{}\"", name));
            return false;
        }

        bool take(bool& flag, const std::string& key, int key_line, std::string& error) {
            if (flag) {
                error = locate(key_line, std::format("duplicate key \"{}\"", key));
                return false;
            }
            flag = true;
            return true;
        }

        bool parse_package_key(const std::string& key, int key_line, std::string& error) {
            if (key == "capabilities") {
                if (!current.capabilities.empty()) {
                    error = locate(key_line, "duplicate key \"capabilities\"");
                    return false;
                }
                return parse_string_array(current.capabilities, error);
            }
            std::string value;
            if (!parse_string(value, error))
                return false;
            if (key == "name") {
                if (!take(saw_name, key, key_line, error))
                    return false;
                current.name = std::move(value);
                return true;
            }
            if (key == "version") {
                if (!take(saw_pkg_version, key, key_line, error))
                    return false;
                Ver ver;
                if (!parse_exact_version(value, ver)) {
                    error = locate(key_line, "package version needs exact X.Y.Z");
                    return false;
                }
                current.ver = ver;
                current.version_text = format_ver(ver);
                return true;
            }
            if (key == "source") {
                if (!take(saw_source, key, key_line, error))
                    return false;
                current.source = std::move(value);
                return true;
            }
            if (key == "commit") {
                if (!current.commit.empty()) {
                    error = locate(key_line, "duplicate key \"commit\"");
                    return false;
                }
                lower_ascii(value);
                if (!hex_digits(value, 40)) {
                    error = locate(key_line, "commit must be 40 hex digits");
                    return false;
                }
                current.commit = std::move(value);
                return true;
            }
            if (key == "tree-hash") {
                if (!take(saw_tree, key, key_line, error))
                    return false;
                lower_ascii(value);
                if (!value.starts_with("sha256:") ||
                    !hex_digits(std::string_view(value).substr(7), 64)) {
                    error = locate(key_line, "tree-hash must be sha256:<64 hex>");
                    return false;
                }
                current.tree_hash = std::move(value);
                return true;
            }
            if (key == "signer") {
                if (!current.signer.empty()) {
                    error = locate(key_line, "duplicate key \"signer\"");
                    return false;
                }
                if (value.empty()) {
                    error = locate(key_line, "signer must be non-empty");
                    return false;
                }
                current.signer = std::move(value);
                return true;
            }
            error = locate(key_line, std::format("unknown field \"{}\"", key));
            return false;
        }

        bool parse_native_key(const std::string& key, int key_line, std::string& error) {
            std::string value;
            if (!parse_string(value, error))
                return false;
            if (key == "target") {
                if (!take(saw_target, key, key_line, error))
                    return false;
                native.target = std::move(value);
                return true;
            }
            if (key == "url") {
                if (!take(saw_url, key, key_line, error))
                    return false;
                native.url = std::move(value);
                return true;
            }
            if (key == "sha256") {
                if (!take(saw_sha, key, key_line, error))
                    return false;
                lower_ascii(value);
                if (value.starts_with("sha256:"))
                    value.erase(0, 7);
                if (!hex_digits(value, 64)) {
                    error = locate(key_line, "sha256 must be 64 hex digits");
                    return false;
                }
                native.sha256 = std::move(value);
                return true;
            }
            error = locate(key_line, std::format("unknown field \"{}\"", key));
            return false;
        }

        bool finish_native(std::string& error) {
            if (!native_open)
                return true;
            if (!saw_target || !saw_url || !saw_sha) {
                error = locate(line, "native entry needs target, url, and sha256");
                return false;
            }
            current.natives.push_back(std::move(native));
            native = NativeArt();
            native_open = false;
            return true;
        }

        bool finish_package(std::string& error) {
            if (!package_open)
                return true;
            if (!saw_name || !saw_pkg_version || !saw_source || !saw_tree) {
                error = locate(line, "package needs name, version, source, and tree-hash");
                return false;
            }
            if (!current.source.starts_with("path+") && current.commit.empty()) {
                error = locate(line, "git or index package needs a commit");
                return false;
            }
            for (const Release& other : packages) {
                if (other.name == current.name) {
                    error = locate(line, std::format("duplicate package \"{}\"", current.name));
                    return false;
                }
            }
            packages.push_back(std::move(current));
            current = Release();
            package_open = false;
            return true;
        }
    };

    bool parse_lock_text(std::string_view text, const fs::path& path, LockFile& out,
                         std::string& error) {
        std::string normalized;
        normalized.reserve(text.size());
        for (const char c : text) {
            if (c != '\r')
                normalized.push_back(c);
        }
        LockParser parser(normalized, path.string());
        return parser.parse(out, error);
    }

    bool push_req(std::vector<Req>& reqs, const Dependency& dep) {
        Req req;
        req.name = dep.name;
        if (dep.kind == DepKind::Git)
            req.source = "git+" + dep.git;
        else if (dep.kind == DepKind::Path)
            req.source = "path+" + dep.path;
        else
            req.source = "index+" + dep.name;
        req.has_constraint = dep.has_version;
        req.constraint = dep.version;
        reqs.push_back(std::move(req));
        return true;
    }

    bool read_optional_line(const fs::path& path, bool& present, std::string& value,
                            std::string& error) {
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            present = false;
            value.clear();
            return true;
        }
        std::string raw;
        if (!read_binary(path, raw, error))
            return false;
        value = trim_copy(raw);
        present = !value.empty();
        if (present && value.find_first_of(" \t\r\n") != std::string::npos) {
            error = std::format("error: {} must be one token", path.string());
            return false;
        }
        return true;
    }

    bool normalize_sha(std::string text, std::string& hex, std::string& error,
                       const fs::path& path) {
        lower_ascii(text);
        if (text.starts_with("sha256:"))
            text.erase(0, 7);
        if (!hex_digits(text, 64)) {
            error = std::format("error: {} must be 64 hex digits", path.string());
            return false;
        }
        hex = std::move(text);
        return true;
    }

    bool load_natives(const fs::path& version_dir, std::vector<NativeArt>& natives,
                      std::string& error) {
        const fs::path dir = version_dir / "native";
        std::error_code ec;
        if (!fs::exists(dir, ec))
            return true;
        if (!fs::is_directory(dir, ec)) {
            error = std::format("error: {} is not a directory", dir.string());
            return false;
        }
        fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
        if (ec) {
            error = std::format("error: cannot read {}: {}", dir.string(), ec.message());
            return false;
        }
        std::vector<fs::path> urls;
        const fs::directory_iterator end;
        while (it != end) {
            const fs::path entry = it->path();
            it.increment(ec);
            if (ec) {
                error = std::format("error: cannot read {}: {}", dir.string(), ec.message());
                return false;
            }
            if (entry.extension() == ".url")
                urls.push_back(entry);
        }
        std::sort(urls.begin(), urls.end());
        for (const fs::path& url_path : urls) {
            NativeArt native;
            native.target = url_path.stem().string();
            if (native.target.empty()) {
                error = std::format("error: {} has an empty target", url_path.string());
                return false;
            }
            std::string raw;
            if (!read_binary(url_path, raw, error))
                return false;
            native.url = trim_copy(raw);
            if (native.url.empty() || native.url.find_first_of(" \t\r\n") != std::string::npos) {
                error = std::format("error: {} must be one url", url_path.string());
                return false;
            }
            const fs::path bin_path = dir / (native.target + ".bin");
            const fs::path sha_path = dir / (native.target + ".sha256");
            if (fs::is_regular_file(bin_path, ec)) {
                std::string bytes;
                if (!read_binary(bin_path, bytes, error))
                    return false;
                if (!sha256_string(bytes, native.sha256, error))
                    return false;
            } else if (fs::is_regular_file(sha_path, ec)) {
                std::string sha_raw;
                if (!read_binary(sha_path, sha_raw, error))
                    return false;
                if (!normalize_sha(trim_copy(sha_raw), native.sha256, error, sha_path))
                    return false;
            } else {
                error =
                    std::format("error: native target \"{}\" has no artifact hash", native.target);
                return false;
            }
            natives.push_back(std::move(native));
        }
        std::sort(natives.begin(), natives.end(),
                  [](const NativeArt& left, const NativeArt& right) {
                      return left.target < right.target;
                  });
        return true;
    }

    bool fill_release_manifest(Release& release, const Manifest& manifest, const std::string& label,
                               std::string& error) {
        if (!manifest.has_package) {
            error = std::format("error: {} needs [package]", label);
            return false;
        }
        Ver ver;
        if (!parse_exact_version(manifest.package.version, ver)) {
            error = std::format("error: {} package version needs exact X.Y.Z", label);
            return false;
        }
        if (manifest.package.name != release.name) {
            error = std::format("error: {} package name is \"{}\"", label, manifest.package.name);
            return false;
        }
        if (cmp_ver(ver, release.ver) != 0) {
            error =
                std::format("error: {} package version is \"{}\"", label, manifest.package.version);
            return false;
        }
        release.version_text = format_ver(ver);
        release.ver = ver;
        if (manifest.package.has_capabilities)
            release.capabilities = manifest.package.capabilities;
        release.manifest = manifest;
        return true;
    }

    bool load_catalog(const fs::path& root, Catalog& catalog, std::string& error) {
        std::error_code ec;
        if (!fs::is_directory(root, ec)) {
            error = std::format("error: local catalog {} does not exist", root.string());
            return false;
        }
        fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        if (ec) {
            error = std::format("error: cannot read {}: {}", root.string(), ec.message());
            return false;
        }
        std::vector<fs::path> packages;
        const fs::directory_iterator end;
        while (it != end) {
            packages.push_back(it->path());
            it.increment(ec);
            if (ec) {
                error = std::format("error: cannot read {}: {}", root.string(), ec.message());
                return false;
            }
        }
        std::sort(packages.begin(), packages.end());
        for (const fs::path& package_dir : packages) {
            const std::string name = package_dir.filename().string();
            if (name.empty() || name[0] == '.')
                continue;
            const fs::file_status st = fs::symlink_status(package_dir, ec);
            if (ec || fs::is_symlink(st) || !fs::is_directory(st)) {
                error = std::format("error: catalog entry \"{}\" is not a directory", name);
                return false;
            }
            fs::directory_iterator versions(package_dir,
                                            fs::directory_options::skip_permission_denied, ec);
            if (ec) {
                error =
                    std::format("error: cannot read {}: {}", package_dir.string(), ec.message());
                return false;
            }
            std::vector<fs::path> version_dirs;
            while (versions != end) {
                version_dirs.push_back(versions->path());
                versions.increment(ec);
                if (ec) {
                    error = std::format("error: cannot read {}: {}", package_dir.string(),
                                        ec.message());
                    return false;
                }
            }
            std::sort(version_dirs.begin(), version_dirs.end());
            for (const fs::path& version_dir : version_dirs) {
                const std::string version_name = version_dir.filename().string();
                if (version_name.empty() || version_name[0] == '.')
                    continue;
                const fs::file_status vst = fs::symlink_status(version_dir, ec);
                if (ec || fs::is_symlink(vst) || !fs::is_directory(vst)) {
                    error = std::format("error: catalog \"{}\" entry \"{}\" is not a directory",
                                        name, version_name);
                    return false;
                }
                Ver ver;
                if (!parse_exact_version(version_name, ver)) {
                    error =
                        std::format("error: catalog \"{}\" entry \"{}\" is not an X.Y.Z version",
                                    name, version_name);
                    return false;
                }
                const bool has_tree = fs::is_directory(version_dir / "tree", ec);
                const fs::path manifest_path =
                    has_tree ? version_dir / "tree" / "aura.toml" : version_dir / "aura.toml";
                const fs::path hash_root = has_tree ? version_dir / "tree" : version_dir;
                std::string toml;
                if (!read_binary(manifest_path, toml, error))
                    return false;
                const ManifestResult parsed = parse_manifest(toml);
                const std::string label = std::format("catalog \"{}\" {}", name, format_ver(ver));
                if (!parsed.ok()) {
                    const ManifestError& err = parsed.errors.front();
                    error = std::format("error: {} aura.toml:{}: {}", label, err.line, err.message);
                    return false;
                }
                Release release;
                release.name = name;
                release.ver = ver;
                release.version_text = format_ver(ver);
                if (!fill_release_manifest(release, parsed.manifest, label, error))
                    return false;
                bool present = false;
                if (!read_optional_line(version_dir / "COMMIT", present, release.commit, error))
                    return false;
                if (!present) {
                    error = std::format("error: {} has no commit", label);
                    return false;
                }
                lower_ascii(release.commit);
                if (!hex_digits(release.commit, 40)) {
                    error = std::format("error: {} commit must be 40 hex digits", label);
                    return false;
                }
                if (!read_optional_line(version_dir / "SOURCE", present, release.source, error))
                    return false;
                if (!read_optional_line(version_dir / "SIGNER", present, release.signer, error))
                    return false;
                if (!canonical_tree_hash(hash_root, !has_tree, release.tree_hash, error))
                    return false;
                if (!load_natives(version_dir, release.natives, error))
                    return false;
                catalog.by_name[name].push_back(std::move(release));
            }
        }
        return true;
    }

    bool load_path_release(const std::string& name, const std::string& source,
                           const fs::path& project, Release& release, std::string& error) {
        const std::string rel = source.substr(std::string("path+").size());
        const fs::path dir = fs::path(rel).is_absolute() ? fs::path(rel) : project / rel;
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) {
            error = std::format("error: path dependency \"{}\" does not exist", name);
            return false;
        }
        const fs::path manifest_path = dir / "aura.toml";
        std::string toml;
        if (!read_binary(manifest_path, toml, error)) {
            error = std::format("error: path dependency \"{}\" has no aura.toml", name);
            return false;
        }
        const ManifestResult parsed = parse_manifest(toml);
        if (!parsed.ok()) {
            const ManifestError& err = parsed.errors.front();
            error = std::format("error: {}:{}: {}", manifest_path.string(), err.line, err.message);
            return false;
        }
        release.name = name;
        release.source = source;
        release.ver = Ver{};
        release.version_text = "0.0.0";
        if (parsed.manifest.has_package) {
            if (parsed.manifest.package.name != name) {
                error = std::format("error: path dependency \"{}\" is package \"{}\"", name,
                                    parsed.manifest.package.name);
                return false;
            }
            Ver ver;
            if (!parse_exact_version(parsed.manifest.package.version, ver)) {
                error =
                    std::format("error: path dependency \"{}\" version needs exact X.Y.Z", name);
                return false;
            }
            release.ver = ver;
            release.version_text = format_ver(ver);
            if (parsed.manifest.package.has_capabilities)
                release.capabilities = parsed.manifest.package.capabilities;
        }
        release.manifest = parsed.manifest;
        if (!canonical_tree_hash(dir, false, release.tree_hash, error))
            return false;
        return true;
    }

    const Release* find_published(const Catalog& catalog, const std::string& name, const Ver& ver) {
        const auto found = catalog.by_name.find(name);
        if (found == catalog.by_name.end())
            return nullptr;
        for (const Release& release : found->second) {
            if (cmp_ver(release.ver, ver) == 0)
                return &release;
        }
        return nullptr;
    }

    bool source_matches(const Release& release, const std::string& source) {
        return release.source.empty() || release.source == source;
    }

    bool select_all(const std::vector<Req>& reqs, const Catalog* catalog, const fs::path& project,
                    std::map<std::string, Release>& path_cache,
                    std::map<std::string, Release>& selected, std::string& error) {
        std::map<std::string, std::vector<const Req*>> groups;
        for (const Req& req : reqs)
            groups[req.name].push_back(&req);
        selected.clear();
        for (const auto& [name, group] : groups) {
            std::string source;
            int pinned = -1;
            for (const Req* req : group) {
                if (source.empty())
                    source = req->source;
                else if (source != req->source) {
                    error = std::format("error: \"{}\" has two sources", name);
                    return false;
                }
                if (!req->has_constraint || req->constraint.op == VersionOp::AtLeast)
                    continue;
                const int major = req->constraint.ver.major;
                if (pinned < 0)
                    pinned = major;
                else if (pinned != major) {
                    const int low = pinned < major ? pinned : major;
                    const int high = pinned < major ? major : pinned;
                    error = std::format("error: two major versions of \"{}\": {} and {}", name, low,
                                        high);
                    return false;
                }
            }
            if (source.starts_with("path+")) {
                if (!path_cache.contains(source)) {
                    Release loaded;
                    if (!load_path_release(name, source, project, loaded, error))
                        return false;
                    path_cache.emplace(source, std::move(loaded));
                }
                Release chosen = path_cache.find(source)->second;
                for (const Req* req : group) {
                    if (!req->has_constraint)
                        continue;
                    std::string bound_error;
                    const bool ok = satisfies(chosen.ver, req->constraint, bound_error);
                    if (!bound_error.empty()) {
                        error = std::move(bound_error);
                        return false;
                    }
                    if (!ok) {
                        error = std::format(
                            "error: no published version of \"{}\" satisfies the constraints",
                            name);
                        return false;
                    }
                }
                selected.emplace(name, std::move(chosen));
                continue;
            }
            if (catalog == nullptr) {
                error = std::format("error: \"{}\" is not in the local catalog", name);
                return false;
            }
            const auto found = catalog->by_name.find(name);
            const Release* best = nullptr;
            if (found != catalog->by_name.end()) {
                for (const Release& release : found->second) {
                    if (!source_matches(release, source))
                        continue;
                    bool fits = true;
                    for (const Req* req : group) {
                        if (!req->has_constraint)
                            continue;
                        std::string bound_error;
                        const bool ok = satisfies(release.ver, req->constraint, bound_error);
                        if (!bound_error.empty()) {
                            error = std::move(bound_error);
                            return false;
                        }
                        if (!ok) {
                            fits = false;
                            break;
                        }
                    }
                    if (!fits)
                        continue;
                    if (best == nullptr || cmp_ver(release.ver, best->ver) < 0)
                        best = &release;
                }
            }
            if (best == nullptr) {
                if (found == catalog->by_name.end())
                    error = std::format("error: \"{}\" is not in the local catalog", name);
                else
                    error = std::format(
                        "error: no published version of \"{}\" satisfies the constraints", name);
                return false;
            }
            Release chosen = *best;
            chosen.source = source;
            selected.emplace(name, std::move(chosen));
        }
        return true;
    }

    bool resolve(const Manifest& manifest, const Catalog* catalog, const fs::path& project,
                 std::vector<Release>& packages, std::string& error) {
        std::vector<Req> reqs;
        for (const Dependency& dep : manifest.deps)
            push_req(reqs, dep);
        std::map<std::string, Release> selected;
        std::map<std::string, Release> path_cache;
        std::set<std::string> expanded;
        for (int pass = 0; pass < 10000; ++pass) {
            std::map<std::string, Release> next;
            if (!select_all(reqs, catalog, project, path_cache, next, error))
                return false;
            bool grew = next.size() != selected.size();
            if (!grew) {
                for (const auto& [sel_name, release] : next) {
                    const auto previous = selected.find(sel_name);
                    if (previous == selected.end() ||
                        previous->second.version_text != release.version_text) {
                        grew = true;
                        break;
                    }
                }
            }
            selected = std::move(next);
            bool added = false;
            for (const auto& [sel_name, release] : selected) {
                const std::string key = sel_name + "\n" + release.version_text;
                if (expanded.contains(key))
                    continue;
                expanded.insert(key);
                added = true;
                for (const Dependency& dep : release.manifest.deps)
                    push_req(reqs, dep);
            }
            if (!grew && !added) {
                packages.clear();
                for (auto& [sel_name, release] : selected)
                    packages.push_back(std::move(release));
                std::sort(packages.begin(), packages.end(),
                          [](const Release& left, const Release& right) {
                              return left.name < right.name;
                          });
                for (Release& package : packages) {
                    std::sort(package.natives.begin(), package.natives.end(),
                              [](const NativeArt& left, const NativeArt& right) {
                                  return left.target < right.target;
                              });
                }
                return true;
            }
        }
        error = "error: resolution did not converge";
        return false;
    }

    bool verify_package(const Release& locked, const Catalog* catalog, const fs::path& project,
                        std::string& error) {
        if (locked.source.starts_with("path+")) {
            const std::string rel = locked.source.substr(std::string("path+").size());
            const fs::path dir = fs::path(rel).is_absolute() ? fs::path(rel) : project / rel;
            std::string actual;
            if (!canonical_tree_hash(dir, false, actual, error))
                return false;
            if (actual != locked.tree_hash) {
                error =
                    std::format("error: tree-hash mismatch for \"{}\" {}\nexpected {}\nactual {}",
                                locked.name, locked.version_text, locked.tree_hash, actual);
                return false;
            }
            return true;
        }
        if (catalog == nullptr)
            return true;
        const Release* published = find_published(*catalog, locked.name, locked.ver);
        if (published == nullptr) {
            error = std::format("error: locked \"{}\" {} is not in the local catalog", locked.name,
                                locked.version_text);
            return false;
        }
        if (!locked.commit.empty() && published->commit != locked.commit) {
            error =
                std::format("error: tag {} of \"{}\" moved\nexpected commit {}\nactual commit {}",
                            locked.version_text, locked.name, locked.commit, published->commit);
            return false;
        }
        if (published->tree_hash != locked.tree_hash) {
            error = std::format("error: tree-hash mismatch for \"{}\" {}\nexpected {}\nactual {}",
                                locked.name, locked.version_text, locked.tree_hash,
                                published->tree_hash);
            return false;
        }
        for (const NativeArt& native : locked.natives) {
            const NativeArt* found = nullptr;
            for (const NativeArt& published_native : published->natives) {
                if (published_native.target == native.target) {
                    found = &published_native;
                    break;
                }
            }
            if (found == nullptr) {
                error = std::format("error: locked native \"{}\" {} {} is not in the local catalog",
                                    locked.name, locked.version_text, native.target);
                return false;
            }
            if (found->sha256 != native.sha256) {
                error = std::format(
                    "error: artifact sha256 mismatch for \"{}\" {} {}\nexpected {}\nactual {}",
                    locked.name, locked.version_text, native.target, native.sha256, found->sha256);
                return false;
            }
        }
        return true;
    }

    bool root_has_remote(const Manifest& manifest) {
        for (const Dependency& dep : manifest.deps) {
            if (dep.kind != DepKind::Path)
                return true;
        }
        return false;
    }

    bool write_lock(const fs::path& dest, const std::string& text, std::string& error) {
        const fs::path tmp = dest.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                error = "error: cannot write aura.lock";
                return false;
            }
            out << text;
            out.close();
            if (!out) {
                error = "error: cannot write aura.lock";
                std::error_code ec;
                fs::remove(tmp, ec);
                return false;
            }
        }
        std::error_code ec;
        fs::rename(tmp, dest, ec);
        if (ec) {
            error = std::format("error: cannot replace aura.lock ({})", ec.message());
            fs::remove(tmp, ec);
            return false;
        }
        return true;
    }

    bool run_lock(const fs::path& project, LockMode mode, std::string& error) {
        const fs::path manifest_path = project / "aura.toml";
        std::string manifest_text;
        if (!read_binary(manifest_path, manifest_text, error))
            return false;
        const ManifestResult parsed = parse_manifest(manifest_text);
        if (!parsed.ok()) {
            const ManifestError& err = parsed.errors.front();
            error = std::format("{}:{}: {}", manifest_path.string(), err.line, err.message);
            return false;
        }
        const char* catalog_env = std::getenv("AURA_PKG_CATALOG");
        const bool catalog_set = catalog_env != nullptr && catalog_env[0] != '\0';
        Catalog catalog;
        const Catalog* catalog_ptr = nullptr;
        if (catalog_set) {
            if (!load_catalog(fs::path(catalog_env), catalog, error))
                return false;
            catalog_ptr = &catalog;
        }
        const fs::path lock_path = project / "aura.lock";
        std::error_code ec;
        const bool lock_exists = fs::exists(lock_path, ec);
        if (lock_exists && !fs::is_regular_file(lock_path, ec)) {
            error = "error: aura.lock is not a file";
            return false;
        }
        std::string lock_bytes;
        LockFile existing;
        if (lock_exists) {
            if (!read_binary(lock_path, lock_bytes, error))
                return false;
            if (!parse_lock_text(lock_bytes, lock_path, existing, error))
                return false;
            for (const Release& package : existing.packages) {
                if (!verify_package(package, catalog_ptr, project, error))
                    return false;
            }
        }
        const bool remote = root_has_remote(parsed.manifest);
        std::vector<Release> resolved;
        if (catalog_ptr != nullptr || !remote) {
            if (!resolve(parsed.manifest, catalog_ptr, project, resolved, error))
                return false;
        } else if (mode == LockMode::Update) {
            return true;
        } else if (!lock_exists) {
            error = mode == LockMode::Frozen ? "error: aura.lock is required by --frozen"
                                             : "error: aura.lock is required by --locked";
            return false;
        } else if (mode == LockMode::Frozen) {
            return true;
        } else {
            error = "error: cannot check aura.lock without a local catalog";
            return false;
        }
        if (resolved.empty() && !lock_exists)
            return true;
        const std::string rendered = format_lock(resolved);
        if (lock_exists && lock_bytes == rendered)
            return true;
        if (!lock_exists && mode == LockMode::Locked) {
            error = "error: aura.lock is required by --locked";
            return false;
        }
        if (!lock_exists && mode == LockMode::Frozen) {
            error = "error: aura.lock is required by --frozen";
            return false;
        }
        if (mode == LockMode::Locked) {
            error = "error: aura.lock does not match the manifest (--locked)";
            return false;
        }
        if (mode == LockMode::Frozen) {
            error = "error: aura.lock does not match the manifest (--frozen does not update it)";
            return false;
        }
        return write_lock(lock_path, rendered, error);
    }

} // namespace

LockCheck check_project_lock(const fs::path& project, LockMode mode) {
    std::string error;
    if (!run_lock(project, mode, error)) {
        std::println(std::cerr, "{}", error);
        return LockCheck::Fail;
    }
    return LockCheck::Ok;
}

} // namespace aura::cli
