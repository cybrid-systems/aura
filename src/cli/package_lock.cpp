#include "core/scale_constants.hh"
// package_lock.cpp — minimal version selection and aura.lock (#5695).
//
// Constraints accumulate the way Go's build list does: every version that
// was required is expanded, including one that a later higher minimum
// replaces, and versions only move upward. The published tag that is
// recorded is the lowest one that satisfies the whole set. See
// package_lock.hh for the catalog layout and the canonical tar.

#include "cli/package_lock.hh"

#include "compiler/package_tree.hh"

#include "cli/package_index.hh"
#include "cli/package_manifest.hh"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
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
#include <unistd.h>
#include <utility>
#include <vector>

namespace aura::cli {
namespace {

    namespace fs = std::filesystem;

    struct Ver {
        int major = 0;
        int minor = 0;
        int patch = 0;
    };

    struct NativeArt {
        std::string target;
        std::string url;
        std::string sha256;
        std::string sig;
        std::string key;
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
        bool yanked = false;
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
        return aura::pkg::hex_digits(text, width);
    }

    void lower_ascii(std::string& text) {
        aura::pkg::lower_ascii(text);
    }

    std::string trim_copy(std::string_view text) {
        return aura::pkg::trim_copy(text);
    }

    bool read_binary(const fs::path& path, std::string& out, std::string& error) {
        return aura::pkg::read_binary(path, out, error);
    }

    bool sha256_string(const std::string& bytes, std::string& hex, std::string& error) {
        return aura::pkg::sha256_string(bytes, hex, error);
    }

    bool canonical_tree_hash(const fs::path& root, bool skip_sidecars, std::string& hash,
                             std::string& error) {
        return aura::pkg::canonical_tree_hash(root, skip_sidecars, hash, error);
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
                if (!native.sig.empty())
                    out += "sig = " + toml_quote(native.sig) + "\n";
                if (!native.key.empty())
                    out += "key = " + toml_quote(native.key) + "\n";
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
        bool saw_sig = false;
        bool saw_key = false;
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
                saw_sig = false;
                saw_key = false;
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
                if (!hex_digits(value, ::aura::scale::kForty)) {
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
                    !hex_digits(std::string_view(value).substr(7), ::aura::scale::kBits64)) {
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
                if (!hex_digits(value, ::aura::scale::kBits64)) {
                    error = locate(key_line, "sha256 must be 64 hex digits");
                    return false;
                }
                native.sha256 = std::move(value);
                return true;
            }
            if (key == "sig" || key == "key") {
                const bool signature = key == "sig";
                if (!take(signature ? saw_sig : saw_key, key, key_line, error))
                    return false;
                lower_ascii(value);
                constexpr std::string_view kPrefix = "ed25519:";
                const std::size_t digits =
                    signature ? ::aura::scale::kOneTwentyEight : ::aura::scale::kBits64;
                if (!value.starts_with(kPrefix) ||
                    !hex_digits(std::string_view(value).substr(kPrefix.size()), digits)) {
                    error = locate(key_line, signature ? "sig must be ed25519 and 128 hex digits"
                                                       : "key must be ed25519 and 64 hex digits");
                    return false;
                }
                if (signature)
                    native.sig = std::move(value);
                else
                    native.key = std::move(value);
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
            if (native.sig.empty() != native.key.empty()) {
                error = locate(line, "native entry needs sig and key together");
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
        if (!hex_digits(text, ::aura::scale::kBits64)) {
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
            bool have_sig = false;
            bool have_key = false;
            std::string sig;
            std::string key;
            if (!read_optional_line(dir / (native.target + ".sig"), have_sig, sig, error) ||
                !read_optional_line(dir / (native.target + ".key"), have_key, key, error))
                return false;
            if (have_sig != have_key) {
                error = std::format("error: native target \"{}\" needs sig and key", native.target);
                return false;
            }
            if (have_sig) {
                lower_ascii(sig);
                lower_ascii(key);
                constexpr std::string_view kPrefix = "ed25519:";
                if (!sig.starts_with(kPrefix) ||
                    !hex_digits(std::string_view(sig).substr(kPrefix.size()),
                                ::aura::scale::kOneTwentyEight)) {
                    error = std::format(
                        "error: native target \"{}\" sig must be ed25519 and 128 hex digits",
                        native.target);
                    return false;
                }
                if (!key.starts_with(kPrefix) ||
                    !hex_digits(std::string_view(key).substr(kPrefix.size()),
                                ::aura::scale::kBits64)) {
                    error = std::format(
                        "error: native target \"{}\" key must be ed25519 and 64 hex digits",
                        native.target);
                    return false;
                }
                native.sig = std::move(sig);
                native.key = std::move(key);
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
                    const ManifestError& err = parsed.errors().front();
                    error = std::format("error: {} aura.toml:{}: {}", label, err.line, err.message);
                    return false;
                }
                Release release;
                release.name = name;
                release.ver = ver;
                release.version_text = format_ver(ver);
                if (!fill_release_manifest(release, parsed.manifest(), label, error))
                    return false;
                bool present = false;
                if (!read_optional_line(version_dir / "COMMIT", present, release.commit, error))
                    return false;
                if (!present) {
                    error = std::format("error: {} has no commit", label);
                    return false;
                }
                lower_ascii(release.commit);
                if (!hex_digits(release.commit, ::aura::scale::kForty)) {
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
            const ManifestError& err = parsed.errors().front();
            error = std::format("error: {}:{}: {}", manifest_path.string(), err.line, err.message);
            return false;
        }
        release.name = name;
        release.source = source;
        release.ver = Ver{};
        release.version_text = "0.0.0";
        if (parsed.manifest().has_package) {
            if (parsed.manifest().package.name != name) {
                error = std::format("error: path dependency \"{}\" is package \"{}\"", name,
                                    parsed.manifest().package.name);
                return false;
            }
            Ver ver;
            if (!parse_exact_version(parsed.manifest().package.version, ver)) {
                error =
                    std::format("error: path dependency \"{}\" version needs exact X.Y.Z", name);
                return false;
            }
            release.ver = ver;
            release.version_text = format_ver(ver);
            if (parsed.manifest().package.has_capabilities)
                release.capabilities = parsed.manifest().package.capabilities;
        }
        release.manifest = parsed.manifest();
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
        if (release.source.empty() || release.source == source)
            return true;
        // An index requirement names the package. The published line carries
        // the git URL the fetcher needs, so the two describe one source.
        constexpr std::string_view kIndex = "index+";
        return source.starts_with(kIndex) && release.source.starts_with("git+") &&
               source.substr(kIndex.size()) == release.name;
    }

    bool select_all(const std::vector<Req>& reqs, const Catalog* catalog, const fs::path& project,
                    std::map<std::string, Release>& path_cache,
                    std::map<std::string, Release>& selected, std::string& error,
                    const std::set<std::string>* allow_yanked) {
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
                    if (release.yanked) {
                        const std::string key = release.name + "\n" + release.version_text;
                        if (allow_yanked == nullptr || !allow_yanked->contains(key))
                            continue;
                    }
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
            const bool indexed = source.starts_with("index+") && chosen.source.starts_with("git+");
            if (!indexed)
                chosen.source = source;
            selected.emplace(name, std::move(chosen));
        }
        return true;
    }

    bool resolve(const Manifest& manifest, const Catalog* catalog, const fs::path& project,
                 std::vector<Release>& packages, std::string& error,
                 const std::set<std::string>* allow_yanked) {
        std::vector<Req> reqs;
        for (const Dependency& dep : manifest.deps)
            push_req(reqs, dep);
        std::map<std::string, Release> selected;
        std::map<std::string, Release> path_cache;
        std::set<std::string> expanded;
        for (int pass = 0; pass < ::aura::scale::kTenThousand; ++pass) {
            std::map<std::string, Release> next;
            if (!select_all(reqs, catalog, project, path_cache, next, error, allow_yanked))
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

    // Unique name plus O_EXCL so two writers never share aura.lock.tmp.
    bool write_lock(const fs::path& dest, const std::string& text, std::string& error) {
        std::error_code ec;
        for (int attempt = 0; attempt < 8; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            const fs::path tmp =
                dest.string() + std::format(".tmp-{}-{}", static_cast<long long>(::getpid()),
                                            static_cast<long long>(stamp) + attempt);
            const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd < 0) {
                if (errno == EEXIST)
                    continue;
                error = "error: cannot write aura.lock";
                return false;
            }
            std::string_view rest(text);
            bool wrote = true;
            while (!rest.empty()) {
                const ssize_t n = ::write(fd, rest.data(), rest.size());
                if (n < 0) {
                    if (errno == EINTR)
                        continue;
                    wrote = false;
                    break;
                }
                rest.remove_prefix(static_cast<std::size_t>(n));
            }
            if (wrote && ::close(fd) != 0)
                wrote = false;
            else if (!wrote)
                ::close(fd);
            if (!wrote) {
                fs::remove(tmp, ec);
                error = "error: cannot write aura.lock";
                return false;
            }
            fs::rename(tmp, dest, ec);
            if (ec) {
                fs::remove(tmp, ec);
                error = std::format("error: cannot replace aura.lock ({})", ec.message());
                return false;
            }
            return true;
        }
        error = "error: cannot write aura.lock";
        return false;
    }

    bool merge_index(const fs::path& root, Catalog& catalog, std::string& error) {
        std::vector<IndexRelease> releases;
        if (!load_package_index(root, releases, error, true))
            return false;
        for (const IndexRelease& item : releases) {
            Ver ver;
            ver.major = item.major;
            ver.minor = item.minor;
            ver.patch = item.patch;
            std::vector<Release>& bucket = catalog.by_name[item.name];
            for (const Release& existing : bucket) {
                if (cmp_ver(existing.ver, ver) == 0) {
                    error = std::format("error: index \"{}\" {} duplicates a catalog entry",
                                        item.name, item.version);
                    return false;
                }
            }
            Release release;
            release.name = item.name;
            release.ver = ver;
            release.version_text = item.version;
            release.source = "git+" + item.git;
            release.commit = item.commit;
            release.tree_hash = item.tree;
            release.capabilities = item.capabilities;
            release.yanked = item.yanked;
            for (const IndexNative& native : item.natives) {
                NativeArt art;
                art.target = native.target;
                art.url = native.url;
                art.sha256 = native.sha256;
                art.sig = native.sig;
                art.key = native.key;
                release.natives.push_back(std::move(art));
            }
            release.manifest.has_package = true;
            release.manifest.package.name = item.name;
            release.manifest.package.version = item.version;
            for (const IndexDep& edge : item.deps) {
                if (edge.optional)
                    continue;
                Dependency dep;
                dep.name = edge.name;
                dep.kind = DepKind::Index;
                dep.has_version = true;
                dep.version = edge.version;
                dep.version_text = edge.req;
                release.manifest.deps.push_back(std::move(dep));
            }
            bucket.push_back(std::move(release));
        }
        return true;
    }

    // AURA_PKG_CATALOG, then the local index or the already-cached remote index.
    // A remote source with no cached config.json leaves catalog_ptr unchanged.
    // This function does not fetch.
    bool load_env_catalog(Catalog& catalog, const Catalog*& catalog_ptr, std::string& error) {
        const char* catalog_env = std::getenv("AURA_PKG_CATALOG");
        if (catalog_env != nullptr && catalog_env[0] != '\0') {
            if (!load_catalog(fs::path(catalog_env), catalog, error))
                return false;
            catalog_ptr = &catalog;
        }
        fs::path index_root;
        bool index_present = false;
        if (!package_index_root(index_root, index_present, error))
            return false;
        if (index_present) {
            if (!merge_index(index_root, catalog, error))
                return false;
            catalog_ptr = &catalog;
        }
        return true;
    }

    // What run_lock did to aura.lock, for the run/test hints (#5703).
    enum class LockNote : std::uint8_t { None, Wrote, Created, NoCatalog };

    bool same_selection(const LockFile& existing, const std::vector<Release>& resolved) {
        if (existing.packages.size() != resolved.size())
            return false;
        std::map<std::string, std::string> locked;
        for (const Release& package : existing.packages)
            locked.emplace(package.name, package.version_text);
        for (const Release& package : resolved) {
            const auto found = locked.find(package.name);
            if (found == locked.end() || found->second != package.version_text)
                return false;
        }
        return true;
    }

    bool run_lock(const fs::path& project, LockMode mode, std::string& error,
                  LockNote* note = nullptr, bool keep_yanked = false,
                  bool* unresolved_remote = nullptr) {
        fs::path index_root;
        bool index_present = false;
        if (!package_index_root(index_root, index_present, error))
            return false;
        if (index_present && !apply_index_official_names(index_root, error))
            return false;
        const fs::path manifest_path = project / "aura.toml";
        std::string manifest_text;
        if (!read_binary(manifest_path, manifest_text, error))
            return false;
        const ManifestResult parsed = parse_manifest(manifest_text);
        if (!parsed.ok()) {
            const ManifestError& err = parsed.errors().front();
            error = std::format("{}:{}: {}", manifest_path.string(), err.line, err.message);
            return false;
        }
        Catalog catalog;
        const Catalog* catalog_ptr = nullptr;
        if (!load_env_catalog(catalog, catalog_ptr, error))
            return false;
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
        const bool remote = root_has_remote(parsed.manifest());
        std::set<std::string> allow_yanked;
        if (keep_yanked && lock_exists && catalog_ptr != nullptr) {
            for (const Release& package : existing.packages) {
                const Release* published = find_published(*catalog_ptr, package.name, package.ver);
                if (published != nullptr && published->yanked)
                    allow_yanked.insert(package.name + "\n" + package.version_text);
            }
        }
        std::vector<Release> resolved;
        if (catalog_ptr != nullptr || !remote) {
            if (!allow_yanked.empty()) {
                std::vector<Release> kept;
                std::string kept_error;
                if (resolve(parsed.manifest(), catalog_ptr, project, kept, kept_error,
                            &allow_yanked) &&
                    same_selection(existing, kept))
                    return true;
            }
            if (!resolve(parsed.manifest(), catalog_ptr, project, resolved, error, nullptr))
                return false;
        } else if (mode == LockMode::Update) {
            if (note != nullptr && !lock_exists)
                *note = LockNote::NoCatalog;
            // Issue #5843: nothing was resolved and aura.lock is untouched.
            if (unresolved_remote != nullptr)
                *unresolved_remote = true;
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
        if (note != nullptr)
            *note = lock_exists ? LockNote::Wrote : LockNote::Created;
        return write_lock(lock_path, rendered, error);
    }

    // Read-only view of aura.toml, aura.lock, and a local index (#5813).
    // Missing vendor or cache manifests contribute no edges. An invalid
    // manifest is an error. This does not fetch and does not write the lock.
    struct ObservedEdge {
        std::string from;
        std::string to;
        std::string req;
        bool has = false;
        VersionConstraint constraint;
    };

    struct Observation {
        bool index_known = false;
        std::string root;
        Manifest manifest;
        LockFile lock;
        std::vector<IndexRelease> index;
        std::map<std::string, std::size_t> index_by_key;
        std::vector<ObservedEdge> edges;
    };

    void add_manifest_edges(Observation& obs, const std::string& from, const Manifest& manifest) {
        for (const Dependency& dep : manifest.deps) {
            ObservedEdge edge;
            edge.from = from;
            edge.to = dep.name;
            edge.req = dep.version_text;
            edge.has = dep.has_version;
            edge.constraint = dep.version;
            obs.edges.push_back(std::move(edge));
        }
    }

    bool add_edges_from_file(Observation& obs, const std::string& from, const fs::path& file,
                             std::string& error) {
        std::error_code ec;
        if (!fs::is_regular_file(file, ec))
            return true;
        std::string text;
        if (!read_binary(file, text, error))
            return false;
        const ManifestResult parsed = parse_manifest(text);
        if (!parsed.ok()) {
            const ManifestError& err = parsed.errors().front();
            error = std::format("{}:{}: {}", file.string(), err.line, err.message);
            return false;
        }
        add_manifest_edges(obs, from, parsed.manifest());
        return true;
    }

    const IndexRelease* index_line(const Observation& obs, std::string_view name,
                                   std::string_view version) {
        const auto found = obs.index_by_key.find(std::string(name) + "\n" + std::string(version));
        if (found == obs.index_by_key.end())
            return nullptr;
        return &obs.index[found->second];
    }

    const Release* find_locked(const Observation& obs, const std::string& name) {
        for (const Release& package : obs.lock.packages)
            if (package.name == name)
                return &package;
        return nullptr;
    }

    std::string origin_of(const Release& package, const IndexRelease* line) {
        if (package.source.starts_with("path+"))
            return "path";
        if (line != nullptr)
            return "index";
        if (package.source.starts_with("git+"))
            return "git";
        return "index";
    }

    YankState yank_of(bool index_known, const IndexRelease* line) {
        if (!index_known)
            return YankState::Unknown;
        if (line != nullptr && line->yanked)
            return YankState::Yes;
        return YankState::No;
    }

    bool cache_manifest(const Release& package, fs::path& out) {
        constexpr std::string_view kPrefix = "sha256:";
        if (!package.tree_hash.starts_with(kPrefix) ||
            package.tree_hash.size() != kPrefix.size() + ::aura::scale::kBits64)
            return false;
        const char* home = std::getenv("HOME");
        if (home == nullptr || home[0] == '\0')
            return false;
        const std::string prefix = package.tree_hash.substr(kPrefix.size(), 8);
        out = fs::path(home) / ".aura" / "pkg" / package.name /
              (package.version_text + "-" + prefix) / "aura.toml";
        return true;
    }

    bool load_observation(const fs::path& project, Observation& obs, std::string& error) {
        obs = Observation{};
        const fs::path manifest_path = project / "aura.toml";
        std::string manifest_text;
        if (!read_binary(manifest_path, manifest_text, error))
            return false;
        const ManifestResult parsed = parse_manifest(manifest_text);
        if (!parsed.ok()) {
            const ManifestError& err = parsed.errors().front();
            error = std::format("{}:{}: {}", manifest_path.string(), err.line, err.message);
            return false;
        }
        obs.manifest = parsed.manifest();
        obs.root = obs.manifest.name.empty() ? std::string("app") : obs.manifest.name;
        const fs::path lock_path = project / "aura.lock";
        std::error_code ec;
        if (fs::is_regular_file(lock_path, ec)) {
            std::string bytes;
            if (!read_binary(lock_path, bytes, error) ||
                !parse_lock_text(bytes, lock_path, obs.lock, error))
                return false;
        } else if (fs::exists(lock_path, ec)) {
            error = "error: aura.lock is not a file";
            return false;
        }
        fs::path index_root;
        if (!package_index_root(index_root, obs.index_known, error))
            return false;
        if (obs.index_known) {
            if (!load_package_index(index_root, obs.index, error, true))
                return false;
            for (std::size_t i = 0; i < obs.index.size(); ++i)
                obs.index_by_key.emplace(obs.index[i].name + "\n" + obs.index[i].version, i);
        }
        add_manifest_edges(obs, obs.root, obs.manifest);
        for (const Release& package : obs.lock.packages) {
            const IndexRelease* line = index_line(obs, package.name, package.version_text);
            if (line != nullptr) {
                for (const IndexDep& dep : line->deps) {
                    if (dep.optional)
                        continue;
                    ObservedEdge edge;
                    edge.from = package.name;
                    edge.to = dep.name;
                    edge.req = dep.req;
                    edge.has = true;
                    edge.constraint = dep.version;
                    obs.edges.push_back(std::move(edge));
                }
                continue;
            }
            if (package.source.starts_with("path+")) {
                const std::string rel = package.source.substr(std::string("path+").size());
                const fs::path dir = fs::path(rel).is_absolute() ? fs::path(rel) : project / rel;
                if (!add_edges_from_file(obs, package.name, dir / "aura.toml", error))
                    return false;
                continue;
            }
            const fs::path vendored = project / "vendor" / package.name / "aura.toml";
            if (fs::is_regular_file(vendored, ec)) {
                if (!add_edges_from_file(obs, package.name, vendored, error))
                    return false;
                continue;
            }
            fs::path cached;
            if (cache_manifest(package, cached) &&
                !add_edges_from_file(obs, package.name, cached, error))
                return false;
        }
        return true;
    }

    void append_tree_node(const Observation& obs, const Release& package, const std::string& from,
                          int level, bool duplicate, std::vector<TreeNode>& nodes) {
        const IndexRelease* line = index_line(obs, package.name, package.version_text);
        TreeNode node;
        node.name = package.name;
        node.version = package.version_text;
        node.origin = origin_of(package, line);
        node.capabilities = package.capabilities;
        node.native = !package.natives.empty();
        node.yanked = yank_of(obs.index_known, line);
        node.duplicate = duplicate;
        node.depth = level;
        node.from = from;
        nodes.push_back(std::move(node));
    }

    void walk_tree(const Observation& obs, const std::string& from, int level, int depth,
                   std::set<std::string>& expanded, std::vector<TreeNode>& nodes) {
        for (const ObservedEdge& edge : obs.edges) {
            if (edge.from != from)
                continue;
            const Release* package = find_locked(obs, edge.to);
            if (package == nullptr)
                continue;
            if (depth >= 0 && level > depth)
                continue;
            const bool duplicate = expanded.contains(package->name);
            append_tree_node(obs, *package, from, level, duplicate, nodes);
            if (duplicate)
                continue;
            expanded.insert(package->name);
            if (depth < 0 || level < depth)
                walk_tree(obs, package->name, level + 1, depth, expanded, nodes);
        }
    }

    void walk_why(const Observation& obs, const std::string& at, const std::string& target,
                  std::vector<std::string>& path, std::vector<std::vector<std::string>>& paths) {
        for (const ObservedEdge& edge : obs.edges) {
            if (edge.from != at)
                continue;
            if (find_locked(obs, edge.to) == nullptr)
                continue;
            if (std::find(path.begin(), path.end(), edge.to) != path.end())
                continue;
            path.push_back(edge.to);
            if (edge.to == target)
                paths.push_back(path);
            else
                walk_why(obs, edge.to, target, path, paths);
            path.pop_back();
        }
    }

    Ver ver_of(const IndexRelease& release) {
        Ver ver;
        ver.major = release.major;
        ver.minor = release.minor;
        ver.patch = release.patch;
        return ver;
    }

    bool index_version_matches(const IndexRelease& release, const Release& locked) {
        if (locked.source.starts_with("path+"))
            return false;
        if (locked.source == "git+" + release.git)
            return true;
        return locked.source == "index+" + release.name;
    }

    // false only when a bound overflows. fits is false when a bound excludes ver.
    bool version_fits(const Ver& ver, const std::vector<const ObservedEdge*>& bounds, bool& fits,
                      std::string& error) {
        fits = true;
        for (const ObservedEdge* edge : bounds) {
            std::string bound_error;
            const bool ok = satisfies(ver, edge->constraint, bound_error);
            if (!bound_error.empty()) {
                error = std::move(bound_error);
                return false;
            }
            if (!ok)
                fits = false;
        }
        return true;
    }

} // namespace

bool run_project_lock(const fs::path& project, LockMode mode, std::string& error,
                      bool* unresolved_remote) {
    return run_lock(project, mode, error, nullptr, false, unresolved_remote);
}

bool read_locked_versions(const fs::path& project, std::vector<LockedVersion>& out,
                          std::string& error) {
    const fs::path lock_path = project / "aura.lock";
    std::error_code ec;
    if (!fs::exists(lock_path, ec))
        return true;
    std::string bytes;
    LockFile lock;
    if (!read_binary(lock_path, bytes, error) || !parse_lock_text(bytes, lock_path, lock, error))
        return false;
    for (const Release& package : lock.packages)
        out.push_back({package.name, package.version_text, package.source});
    return true;
}

bool newest_published(const Dependency& dep, std::string& version, std::string& error) {
    version.clear();
    Catalog catalog;
    const Catalog* catalog_ptr = nullptr;
    if (!load_env_catalog(catalog, catalog_ptr, error))
        return false;
    if (catalog_ptr == nullptr || !dep.has_version || dep.kind == DepKind::Path)
        return true;
    const auto found = catalog.by_name.find(dep.name);
    if (found == catalog.by_name.end())
        return true;
    std::vector<Req> reqs;
    (void)push_req(reqs, dep);
    const Release* best = nullptr;
    for (const Release& release : found->second) {
        if (release.yanked)
            continue;
        if (!source_matches(release, reqs.front().source))
            continue;
        if (!satisfies(release.ver, dep.version, error)) {
            if (!error.empty())
                return false;
            continue;
        }
        if (best == nullptr || cmp_ver(best->ver, release.ver) < 0)
            best = &release;
    }
    if (best != nullptr)
        version = format_ver(best->ver);
    return true;
}

bool yanked_locks(const fs::path& project, std::vector<YankHit>& out, bool& index_known,
                  std::string& error) {
    out.clear();
    Observation obs;
    if (!load_observation(project, obs, error))
        return false;
    index_known = obs.index_known;
    if (!index_known)
        return true;
    for (const Release& package : obs.lock.packages) {
        const IndexRelease* line = index_line(obs, package.name, package.version_text);
        if (line != nullptr && line->yanked)
            out.push_back(YankHit{package.name, package.version_text});
    }
    return true;
}

void warn_yanked(const std::vector<YankHit>& hits) {
    for (const YankHit& hit : hits) {
        std::println(std::cerr, "note: {} {} is yanked", hit.name, hit.version);
        std::println(std::cerr, "hint: aura update {}", hit.name);
    }
}

bool dependency_tree(const fs::path& project, int depth, TreeReport& out, std::string& error) {
    Observation obs;
    if (!load_observation(project, obs, error))
        return false;
    out = TreeReport{};
    out.root = obs.root;
    out.index_known = obs.index_known;
    std::set<std::string> expanded;
    walk_tree(obs, obs.root, 1, depth, expanded, out.nodes);
    return true;
}

bool explain_package(const fs::path& project, std::string_view name, WhyReport& out,
                     std::string& error) {
    Observation obs;
    if (!load_observation(project, obs, error))
        return false;
    out = WhyReport{};
    out.name = std::string(name);
    out.index_known = obs.index_known;
    const Release* locked = find_locked(obs, out.name);
    if (locked == nullptr) {
        out.found = false;
        return true;
    }
    out.found = true;
    out.version = locked->version_text;
    const IndexRelease* line = index_line(obs, locked->name, locked->version_text);
    out.origin = origin_of(*locked, line);
    out.yanked = yank_of(obs.index_known, line);
    std::vector<std::string> path;
    path.push_back(obs.root);
    walk_why(obs, obs.root, out.name, path, out.paths);
    std::sort(out.paths.begin(), out.paths.end());
    Ver best_floor;
    bool any_floor = false;
    for (const ObservedEdge& edge : obs.edges) {
        if (edge.to != out.name || !edge.has)
            continue;
        const Ver floor = floor_of(edge.constraint);
        if (!any_floor || cmp_ver(floor, best_floor) > 0) {
            any_floor = true;
            best_floor = floor;
            out.bounds.clear();
        } else if (cmp_ver(floor, best_floor) != 0) {
            continue;
        }
        WhyBound bound;
        bound.from = edge.from;
        bound.req = edge.req;
        out.bounds.push_back(std::move(bound));
    }
    return true;
}

bool outdated_packages(const fs::path& project, OutdatedReport& out, std::string& error) {
    Observation obs;
    if (!load_observation(project, obs, error))
        return false;
    out = OutdatedReport{};
    out.index_known = obs.index_known;
    for (const Release& package : obs.lock.packages) {
        OutdatedRow row;
        row.name = package.name;
        row.locked = package.version_text;
        row.index_known = obs.index_known;
        if (obs.index_known) {
            std::vector<const ObservedEdge*> bounds;
            for (const ObservedEdge& edge : obs.edges) {
                if (edge.to == package.name && edge.has)
                    bounds.push_back(&edge);
            }
            const IndexRelease* best_any = nullptr;
            const IndexRelease* best_allowed = nullptr;
            for (const IndexRelease& release : obs.index) {
                if (release.name != package.name || release.yanked)
                    continue;
                if (!index_version_matches(release, package))
                    continue;
                const Ver ver = ver_of(release);
                if (best_any == nullptr || cmp_ver(ver_of(*best_any), ver) < 0)
                    best_any = &release;
                bool fits = false;
                if (!version_fits(ver, bounds, fits, error))
                    return false;
                if (!fits)
                    continue;
                if (best_allowed == nullptr || cmp_ver(ver_of(*best_allowed), ver) < 0)
                    best_allowed = &release;
            }
            if (best_any != nullptr)
                row.newest = best_any->version;
            if (best_allowed != nullptr)
                row.newest_allowed = best_allowed->version;
        }
        out.packages.push_back(std::move(row));
    }
    return true;
}

// aura run / aura test: resolution reads only the local directory or the
// cached index, so nothing here goes to the network. A rewritten or
// missing lock is reported with the next step instead of passing silently.
// A locked version that was later yanked stays in the file; one note names it.
LockCheck check_project_lock(const fs::path& project, LockMode mode) {
    std::string error;
    LockNote note = LockNote::None;
    if (!run_lock(project, mode, error, &note, true)) {
        std::println(std::cerr, "{}", error);
        if (mode != LockMode::Update)
            std::println(std::cerr, "hint: 'aura update' or 'aura add' rewrites aura.lock; "
                                    "commit it, then rerun");
        return LockCheck::Fail;
    }
    switch (note) {
        case LockNote::Created:
            std::println(std::cerr, "note: aura.lock was missing; wrote it from the local index");
            std::println(std::cerr, "hint: commit aura.lock; --locked fails instead of writing");
            break;
        case LockNote::Wrote:
            std::println(std::cerr,
                         "note: aura.lock did not match aura.toml; rewrote it from the local "
                         "index");
            std::println(std::cerr, "hint: commit aura.lock; --locked fails instead of writing");
            break;
        case LockNote::NoCatalog:
            std::println(std::cerr, "note: no aura.lock and no package index; remote dependencies "
                                    "are not resolved");
            std::println(std::cerr, "hint: aura index update");
            break;
        case LockNote::None:
            break;
    }
    std::vector<YankHit> hits;
    bool index_known = false;
    if (!yanked_locks(project, hits, index_known, error)) {
        std::println(std::cerr, "{}", error);
        return LockCheck::Fail;
    }
    if (index_known)
        warn_yanked(hits);
    return LockCheck::Ok;
}

} // namespace aura::cli
