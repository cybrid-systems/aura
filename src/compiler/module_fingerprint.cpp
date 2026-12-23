#include "core/scale_constants.hh"
// module_fingerprint.cpp - Issue #6103 (I5): Aura source normalization,
// body_hash computation, and atomic cross-process fingerprint index I/O.
#include "compiler/module_fingerprint.hh"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <atomic>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace aura::compiler::fingerprint {

namespace {

    constexpr std::string_view kIndexHeader = "AURA-FP-IDX-v1";
    constexpr std::string_view kHexDigits = "0123456789abcdef";

    bool is_whitespace(char chr) noexcept {
        return chr == ' ' || chr == '\t' || chr == '\r' || chr == '\n';
    }

    bool is_open_delim(char chr) noexcept {
        return chr == '(' || chr == '[';
    }

    bool is_close_delim(char chr) noexcept {
        return chr == ')' || chr == ']';
    }

    std::string escape_field(std::string_view raw) {
        std::string out;
        out.reserve(raw.size());
        for (const char chr : raw) {
            if (chr == '%' || chr == '\t' || chr == '\n' || chr == '\r' || chr == '=' ||
                chr == ',') {
                const auto uval = static_cast<unsigned int>(static_cast<unsigned char>(chr));
                out.push_back('%');
                out.push_back(kHexDigits.at((uval >> 4u) & 0x0fu));
                out.push_back(kHexDigits.at(uval & 0x0fu));
            } else {
                out.push_back(chr);
            }
        }
        return out;
    }

    bool unescape_field(std::string_view enc, std::string& out) {
        out.clear();
        out.reserve(enc.size());
        const auto hex_val = [](char chr) -> int {
            if (chr >= '0' && chr <= '9')
                return chr - '0';
            if (chr >= 'a' && chr <= 'f')
                return 10 + (chr - 'a');
            if (chr >= 'A' && chr <= 'F')
                return 10 + (chr - 'A');
            return -1;
        };
        for (std::size_t idx = 0; idx < enc.size(); ++idx) {
            if (enc[idx] == '%') {
                if (idx + 2 >= enc.size())
                    return false;
                const int high = hex_val(enc[idx + 1]);
                const int low = hex_val(enc[idx + 2]);
                if (high < 0 || low < 0)
                    return false;
                const unsigned int combined =
                    (static_cast<unsigned int>(high) << 4u) | static_cast<unsigned int>(low);
                out.push_back(static_cast<char>(combined));
                idx += 2;
            } else {
                out.push_back(enc[idx]);
            }
        }
        return true;
    }

    bool parse_hex_u64(std::string_view text, std::uint64_t& out) noexcept {
        if (text.empty() || text.size() > ::aura::scale::kBits16)
            return false;
        std::uint64_t val = 0;
        for (const char chr : text) {
            std::uint64_t digit = 0;
            const auto uchr = static_cast<unsigned char>(chr);
            if (chr >= '0' && chr <= '9') {
                digit = static_cast<std::uint64_t>(uchr - static_cast<unsigned char>('0'));
            } else if (chr >= 'a' && chr <= 'f') {
                digit = 10ull + static_cast<std::uint64_t>(uchr - static_cast<unsigned char>('a'));
            } else if (chr >= 'A' && chr <= 'F') {
                digit = 10ull + static_cast<std::uint64_t>(uchr - static_cast<unsigned char>('A'));
            } else {
                return false;
            }
            val = (val << 4u) | digit;
        }
        out = val;
        return true;
    }

    std::string format_hex_u64(std::uint64_t val) {
        std::string out(::aura::scale::kBits16, '0');
        for (std::size_t step = 0; step < ::aura::scale::kBits16; ++step) {
            const std::size_t pos = 15 - step;
            out[pos] = kHexDigits.at(static_cast<std::size_t>(val & 0x0full));
            val >>= 4u;
        }
        return out;
    }

} // namespace

std::string normalize_aura_source(std::string_view source) {
    std::string out;
    out.reserve(source.size());
    bool in_string = false;
    bool escape = false;
    bool pending_space = false;

    for (std::size_t idx = 0; idx < source.size(); ++idx) {
        const char chr = source[idx];

        if (in_string) {
            out.push_back(chr);
            if (escape) {
                escape = false;
            } else if (chr == '\\') {
                escape = true;
            } else if (chr == '"') {
                in_string = false;
            }
            continue;
        }

        // Character literal: #\x or #\space — preserve verbatim so #\; or #\"
        // are never misclassified as comments or string delimiters.
        if (chr == '#' && idx + 2 < source.size() && source[idx + 1] == '\\') {
            if (pending_space && !out.empty() && !is_open_delim(out.back()))
                out.push_back(' ');
            pending_space = false;
            out.push_back('#');
            out.push_back('\\');
            out.push_back(source[idx + 2]);
            idx += 2;
            continue;
        }

        // Line comment: ';' through end of line.
        if (chr == ';') {
            while (idx + 1 < source.size() && source[idx + 1] != '\n')
                ++idx;
            pending_space = !out.empty();
            continue;
        }

        if (is_whitespace(chr)) {
            pending_space = !out.empty();
            continue;
        }

        if (chr == '"') {
            if (pending_space && !out.empty() && !is_open_delim(out.back()))
                out.push_back(' ');
            pending_space = false;
            in_string = true;
            out.push_back(chr);
            continue;
        }

        if (is_close_delim(chr)) {
            pending_space = false;
            out.push_back(chr);
            continue;
        }

        if (pending_space && !out.empty() && !is_open_delim(out.back()))
            out.push_back(' ');
        pending_space = false;
        out.push_back(chr);
    }
    return out;
}

std::uint64_t compute_body_hash(std::string_view source) noexcept {
    const std::string canonical = normalize_aura_source(source);
    std::uint64_t hash = kFnvOffsetBasis;
    mix_bytes(hash, "AURA-BODY-v1");
    mix_bytes(hash, canonical);
    return hash == 0 ? 1ull : hash;
}

bool FingerprintIndex::load(
    const std::string& index_path,
    std::unordered_map<std::string, PersistedFingerprintEntry>& out_entries) {
    out_entries.clear();
    struct stat stat_buf{};
    if (::lstat(index_path.c_str(), &stat_buf) != 0 || !S_ISREG(stat_buf.st_mode))
        return false;
    if (stat_buf.st_uid != static_cast<uid_t>(::geteuid()))
        return false;
    const auto shared_write = static_cast<mode_t>(S_IWGRP) | static_cast<mode_t>(S_IWOTH);
    if ((stat_buf.st_mode & shared_write) != 0)
        return false;

    std::ifstream input(index_path);
    if (!input)
        return false;
    std::string line;
    if (!std::getline(input, line) || line != kIndexHeader)
        return false;

    while (std::getline(input, line)) {
        if (line.empty())
            continue;
        // Format: <escaped_name>\t<iface_hex>\t<body_hex>\t<dep1=hex1,dep2=hex2,...>
        const std::size_t tab1 = line.find('\t');
        if (tab1 == std::string::npos)
            return false;
        const std::size_t tab2 = line.find('\t', tab1 + 1);
        if (tab2 == std::string::npos)
            return false;
        const std::size_t tab3 = line.find('\t', tab2 + 1);
        if (tab3 == std::string::npos)
            return false;

        std::string mod_name;
        if (!unescape_field(std::string_view(line).substr(0, tab1), mod_name))
            return false;
        PersistedFingerprintEntry entry;
        if (!parse_hex_u64(std::string_view(line).substr(tab1 + 1, tab2 - tab1 - 1),
                           entry.interface_hash)) {
            return false;
        }
        if (!parse_hex_u64(std::string_view(line).substr(tab2 + 1, tab3 - tab2 - 1),
                           entry.body_hash)) {
            return false;
        }
        const std::string_view deps_part = std::string_view(line).substr(tab3 + 1);
        if (!deps_part.empty()) {
            std::size_t pos = 0;
            while (pos < deps_part.size()) {
                const std::size_t comma = deps_part.find(',', pos);
                const std::string_view item = comma == std::string_view::npos
                                                  ? deps_part.substr(pos)
                                                  : deps_part.substr(pos, comma - pos);
                const std::size_t eq_pos = item.find('=');
                if (eq_pos == std::string_view::npos)
                    return false;
                std::string dep_name;
                std::uint64_t dep_hash = 0;
                if (!unescape_field(item.substr(0, eq_pos), dep_name) ||
                    !parse_hex_u64(item.substr(eq_pos + 1), dep_hash)) {
                    return false;
                }
                entry.dep_interface_hashes.emplace_back(std::move(dep_name), dep_hash);
                if (comma == std::string_view::npos)
                    break;
                pos = comma + 1;
            }
        }
        out_entries.emplace(std::move(mod_name), std::move(entry));
    }
    return true;
}

bool FingerprintIndex::save(
    const std::string& index_path,
    const std::unordered_map<std::string, PersistedFingerprintEntry>& entries) {
    if (index_path.empty())
        return false;
    std::vector<std::string> keys;
    keys.reserve(entries.size());
    for (const auto& [name, entry] : entries) {
        (void)entry;
        keys.push_back(name);
    }
    std::sort(keys.begin(), keys.end());

    std::ostringstream oss;
    oss << kIndexHeader << '\n';
    for (const auto& name : keys) {
        const auto& entry = entries.at(name);
        oss << escape_field(name) << '\t' << format_hex_u64(entry.interface_hash) << '\t'
            << format_hex_u64(entry.body_hash) << '\t';
        auto sorted_deps = entry.dep_interface_hashes;
        std::sort(sorted_deps.begin(), sorted_deps.end());
        for (std::size_t idx = 0; idx < sorted_deps.size(); ++idx) {
            if (idx > 0)
                oss << ',';
            oss << escape_field(sorted_deps[idx].first) << '='
                << format_hex_u64(sorted_deps[idx].second);
        }
        oss << '\n';
    }
    const std::string payload = oss.str();

    static std::atomic<std::uint64_t> tmp_seq{0};
    const std::string tmp_template =
        index_path + ".tmp." + std::to_string(::getpid()) + "." +
        std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    {
        std::ofstream output(tmp_template, std::ios::binary | std::ios::trunc);
        if (!output)
            return false;
        if (::chmod(tmp_template.c_str(), 0600) != 0) {
            output.close();
            (void)::unlink(tmp_template.c_str());
            return false;
        }
        output.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        output.flush();
        if (!output.good()) {
            output.close();
            (void)::unlink(tmp_template.c_str());
            return false;
        }
    }
    if (::rename(tmp_template.c_str(), index_path.c_str()) != 0) {
        (void)::unlink(tmp_template.c_str());
        return false;
    }
    return true;
}

} // namespace aura::compiler::fingerprint
