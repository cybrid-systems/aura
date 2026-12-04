// package_index.cpp — read a local sparse index and append one publish line.
//
// The directory is a checkout or a mirror. This step does not open a network
// connection and does not open a pull request. docs/pkg/index.md is the format.

#include "cli/package_index.hh"

#include "compiler/package_tree.hh"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aura::cli {
namespace {

    namespace fs = std::filesystem;

    constexpr int kMaxDepth = 16;
    constexpr std::size_t kMaxJson = std::size_t{8} * 1024 * 1024;

    enum class JKind { Null, Bool, Number, String, Array, Object };

    struct JVal {
        JKind kind = JKind::Null;
        bool boolean = false;
        std::string text;
        std::vector<JVal> elements;
        std::vector<std::string> keys;
        std::vector<JVal> values;
    };

    struct Parser {
        std::string_view text;
        std::size_t at = 0;
        std::string error;

        [[nodiscard]] bool fail(std::string message) {
            error = std::move(message);
            return false;
        }

        void skip() {
            while (at < text.size()) {
                const char c = text[at];
                if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
                    break;
                ++at;
            }
        }

        [[nodiscard]] bool consume(char expected) {
            if (at < text.size() && text[at] == expected) {
                ++at;
                return true;
            }
            return false;
        }

        [[nodiscard]] bool keyword(std::string_view word) {
            if (!text.substr(at).starts_with(word))
                return false;
            const std::size_t next = at + word.size();
            if (next < text.size()) {
                const unsigned char c = static_cast<unsigned char>(text[next]);
                const bool ident = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                   (c >= '0' && c <= '9') || c == '_';
                if (ident)
                    return false;
            }
            at = next;
            return true;
        }
    };

    [[nodiscard]] int hex_value(unsigned char c) {
        if (c >= '0' && c <= '9')
            return static_cast<int>(c - '0');
        if (c >= 'a' && c <= 'f')
            return static_cast<int>(c - 'a') + 10;
        if (c >= 'A' && c <= 'F')
            return static_cast<int>(c - 'A') + 10;
        return -1;
    }

    [[nodiscard]] bool append_codepoint(std::string& out, unsigned code) {
        if (code > 0x10FFFFU || (code >= 0xD800U && code <= 0xDFFFU))
            return false;
        if (code <= 0x7FU) {
            out.push_back(static_cast<char>(code));
            return true;
        }
        if (code <= 0x7FFU) {
            out.push_back(static_cast<char>(0xC0U | (code >> 6U)));
            out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
            return true;
        }
        if (code <= 0xFFFFU) {
            out.push_back(static_cast<char>(0xE0U | (code >> 12U)));
            out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
            return true;
        }
        out.push_back(static_cast<char>(0xF0U | (code >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((code >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
        return true;
    }

    [[nodiscard]] bool parse_string(Parser& parser, std::string& out) {
        if (!parser.consume('"'))
            return parser.fail("error: invalid index json");
        out.clear();
        while (parser.at < parser.text.size()) {
            const unsigned char c = static_cast<unsigned char>(parser.text[parser.at]);
            ++parser.at;
            if (c == '"')
                return true;
            if (c < 0x20U)
                return parser.fail("error: invalid index json");
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                if (out.size() > kMaxJson)
                    return parser.fail("error: index json is too large");
                continue;
            }
            if (parser.at >= parser.text.size())
                return parser.fail("error: invalid index json");
            const char esc = parser.text[parser.at];
            ++parser.at;
            char decoded = 0;
            if (esc == '"' || esc == '\\' || esc == '/')
                decoded = esc;
            else if (esc == 'b')
                decoded = '\b';
            else if (esc == 'f')
                decoded = '\f';
            else if (esc == 'n')
                decoded = '\n';
            else if (esc == 'r')
                decoded = '\r';
            else if (esc == 't')
                decoded = '\t';
            else if (esc == 'u') {
                if (parser.at + 4 > parser.text.size())
                    return parser.fail("error: invalid index json");
                unsigned code = 0;
                for (int nibble = 0; nibble < 4; ++nibble) {
                    const int value = hex_value(static_cast<unsigned char>(parser.text[parser.at]));
                    ++parser.at;
                    if (value < 0)
                        return parser.fail("error: invalid index json");
                    code = (code << 4U) | static_cast<unsigned>(value);
                }
                if (!append_codepoint(out, code))
                    return parser.fail("error: invalid index json");
                continue;
            } else {
                return parser.fail("error: invalid index json");
            }
            out.push_back(decoded);
            if (out.size() > kMaxJson)
                return parser.fail("error: index json is too large");
        }
        return parser.fail("error: invalid index json");
    }

    [[nodiscard]] bool parse_number(Parser& parser, JVal& out) {
        const std::size_t start = parser.at;
        if (parser.at < parser.text.size() && parser.text[parser.at] == '-')
            ++parser.at;
        if (parser.at >= parser.text.size() || parser.text[parser.at] < '0' ||
            parser.text[parser.at] > '9')
            return parser.fail("error: invalid index json");
        if (parser.text[parser.at] == '0') {
            ++parser.at;
            if (parser.at < parser.text.size() && parser.text[parser.at] >= '0' &&
                parser.text[parser.at] <= '9')
                return parser.fail("error: invalid index json");
        } else {
            while (parser.at < parser.text.size() && parser.text[parser.at] >= '0' &&
                   parser.text[parser.at] <= '9')
                ++parser.at;
        }
        if (parser.at < parser.text.size() &&
            (parser.text[parser.at] == '.' || parser.text[parser.at] == 'e' ||
             parser.text[parser.at] == 'E'))
            return parser.fail("error: invalid index json");
        out.kind = JKind::Number;
        out.text = std::string(parser.text.substr(start, parser.at - start));
        return true;
    }

    [[nodiscard]] bool parse_value(Parser& parser, JVal& out, int depth);

    [[nodiscard]] bool parse_array(Parser& parser, JVal& out, int depth) {
        if (depth > kMaxDepth)
            return parser.fail("error: index json is too deep");
        if (!parser.consume('['))
            return parser.fail("error: invalid index json");
        out = JVal{};
        out.kind = JKind::Array;
        parser.skip();
        if (parser.consume(']'))
            return true;
        while (out.elements.size() < 4096) {
            JVal child;
            if (!parse_value(parser, child, depth + 1))
                return false;
            out.elements.push_back(std::move(child));
            parser.skip();
            if (parser.consume(']'))
                return true;
            if (!parser.consume(','))
                return parser.fail("error: invalid index json");
            parser.skip();
        }
        return parser.fail("error: index json is too large");
    }

    [[nodiscard]] bool parse_object(Parser& parser, JVal& out, int depth) {
        if (depth > kMaxDepth)
            return parser.fail("error: index json is too deep");
        if (!parser.consume('{'))
            return parser.fail("error: invalid index json");
        out = JVal{};
        out.kind = JKind::Object;
        parser.skip();
        if (parser.consume('}'))
            return true;
        while (out.keys.size() < 64) {
            parser.skip();
            std::string key;
            if (!parse_string(parser, key))
                return false;
            for (const std::string& existing : out.keys) {
                if (existing == key)
                    return parser.fail("error: duplicate json key");
            }
            parser.skip();
            if (!parser.consume(':'))
                return parser.fail("error: invalid index json");
            JVal child;
            if (!parse_value(parser, child, depth + 1))
                return false;
            out.keys.push_back(std::move(key));
            out.values.push_back(std::move(child));
            parser.skip();
            if (parser.consume('}'))
                return true;
            if (!parser.consume(','))
                return parser.fail("error: invalid index json");
        }
        return parser.fail("error: index json is too large");
    }

    bool parse_value(Parser& parser, JVal& out, int depth) {
        parser.skip();
        if (parser.at >= parser.text.size())
            return parser.fail("error: invalid index json");
        const char c = parser.text[parser.at];
        if (c == '{')
            return parse_object(parser, out, depth);
        if (c == '[')
            return parse_array(parser, out, depth);
        if (c == '"') {
            out = JVal{};
            out.kind = JKind::String;
            return parse_string(parser, out.text);
        }
        if (c == 't' || c == 'f') {
            const bool value = c == 't';
            if (!parser.keyword(value ? "true" : "false"))
                return parser.fail("error: invalid index json");
            out = JVal{};
            out.kind = JKind::Bool;
            out.boolean = value;
            return true;
        }
        if (c == 'n') {
            if (!parser.keyword("null"))
                return parser.fail("error: invalid index json");
            out = JVal{};
            out.kind = JKind::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9'))
            return parse_number(parser, out);
        return parser.fail("error: invalid index json");
    }

    // elements_ok is used as a size guard. It lives on Parser so the array
    // loop stays a normal call.
    // (defined below as a free function stand-in — see the method added here)

    [[nodiscard]] bool parse_document(std::string_view text, JVal& out, std::string& error) {
        if (text.size() > kMaxJson) {
            error = "error: index json is too large";
            return false;
        }
        Parser parser;
        parser.text = text;
        if (!parse_value(parser, out, 0)) {
            error = parser.error.empty() ? "error: invalid index json" : parser.error;
            return false;
        }
        parser.skip();
        if (parser.at != parser.text.size()) {
            error = "error: invalid index json";
            return false;
        }
        return true;
    }

    [[nodiscard]] const JVal* find_field(const JVal& object, std::string_view key) {
        for (std::size_t index = 0; index < object.keys.size(); ++index) {
            if (object.keys[index] == key)
                return &object.values[index];
        }
        return nullptr;
    }

    [[nodiscard]] bool package_charset(std::string_view name) {
        if (name.empty())
            return false;
        bool hyphen = true;
        for (const char c : name) {
            const bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
            if (alnum) {
                hyphen = false;
                continue;
            }
            if (c == '-' && !hyphen) {
                hyphen = true;
                continue;
            }
            return false;
        }
        return !hyphen;
    }

    [[nodiscard]] bool parse_components(std::string_view rest, SemVer& ver, int min_count,
                                        int max_count) {
        if (rest.empty() || min_count < 1 || max_count > 3)
            return false;
        int parts[3] = {0, 0, 0};
        int count = 0;
        std::size_t index = 0;
        while (count < max_count && index < rest.size()) {
            if (rest[index] < '0' || rest[index] > '9')
                return false;
            if (rest[index] == '0' && index + 1 < rest.size() && rest[index + 1] >= '0' &&
                rest[index + 1] <= '9')
                return false;
            int value = 0;
            while (index < rest.size() && rest[index] >= '0' && rest[index] <= '9') {
                const int digit = static_cast<int>(rest[index] - '0');
                if (value > (std::numeric_limits<int>::max() - digit) / 10)
                    return false;
                value = value * 10 + digit;
                ++index;
            }
            parts[count] = value;
            ++count;
            if (index == rest.size())
                break;
            if (rest[index] != '.')
                return false;
            ++index;
            if (index == rest.size())
                return false;
        }
        if (index != rest.size() || count < min_count)
            return false;
        ver.major = parts[0];
        ver.minor = count > 1 ? parts[1] : 0;
        ver.patch = count > 2 ? parts[2] : -1;
        ver.components = count;
        return true;
    }

    [[nodiscard]] bool parse_constraint(std::string_view text, VersionConstraint& out) {
        VersionOp op = VersionOp::Exact;
        std::string_view rest = text;
        if (rest.starts_with(">=")) {
            op = VersionOp::AtLeast;
            rest.remove_prefix(2);
        } else if (rest.starts_with('^')) {
            op = VersionOp::Caret;
            rest.remove_prefix(1);
        } else if (rest.starts_with('~')) {
            op = VersionOp::Tilde;
            rest.remove_prefix(1);
        } else if (rest.starts_with('=')) {
            op = VersionOp::Exact;
            rest.remove_prefix(1);
        } else {
            return false;
        }
        SemVer ver;
        if (!parse_components(rest, ver, 1, 3))
            return false;
        out.op = op;
        out.ver = ver;
        return true;
    }

    [[nodiscard]] bool known_cap(std::string_view cap) {
        constexpr std::string_view kCaps[] = {
            "network", "io-read", "io-write", "exec", "ffi", "mutate", "self-evo",
        };
        for (const std::string_view item : kCaps) {
            if (item == cap)
                return true;
        }
        return false;
    }

    [[nodiscard]] bool known_package_field(std::string_view key) {
        constexpr std::string_view kFields[] = {
            "name", "vers", "git",    "commit", "tree",   "deps",
            "aura", "caps", "native", "sig",    "yanked",
        };
        for (const std::string_view item : kFields) {
            if (item == key)
                return true;
        }
        return false;
    }

    [[nodiscard]] bool require_string(const JVal& object, const char* key, std::string& out,
                                      std::string& error) {
        const JVal* field = find_field(object, key);
        if (field == nullptr || field->kind != JKind::String || field->text.empty()) {
            error = std::format("error: index field \"{}\" must be a string", key);
            return false;
        }
        out = field->text;
        return true;
    }

    [[nodiscard]] bool good_git_url(std::string_view url) {
        if (url.empty() || url.find_first_of(" \t\r\n") != std::string_view::npos)
            return false;
        return url.starts_with("git@") || url.find("://") != std::string_view::npos;
    }

    [[nodiscard]] bool index_relpath(std::string_view name, std::string& out) {
        if (!package_charset(name) || name == "aura")
            return false;
        if (name.size() == 1)
            out = std::string("1/") + std::string(name);
        else if (name.size() == 2)
            out = std::string("2/") + std::string(name);
        else if (name.size() == 3)
            out = std::string("3/") + std::string(name.substr(0, 1)) + "/" + std::string(name);
        else
            out = std::string(name.substr(0, 2)) + "/" + std::string(name.substr(2, 2)) + "/" +
                  std::string(name);
        return true;
    }

    [[nodiscard]] bool ed25519_token(std::string text, std::size_t digits, std::string& out) {
        aura::pkg::lower_ascii(text);
        constexpr std::string_view kPrefix = "ed25519:";
        if (!text.starts_with(kPrefix))
            return false;
        if (!aura::pkg::hex_digits(std::string_view(text).substr(kPrefix.size()), digits))
            return false;
        out = std::move(text);
        return true;
    }

    [[nodiscard]] bool release_from_object(const JVal& object, IndexRelease& release,
                                           std::string& error) {
        if (object.kind != JKind::Object) {
            error = "error: index line must be an object";
            return false;
        }
        for (const std::string& key : object.keys) {
            if (!known_package_field(key)) {
                error = std::format("error: unknown field \"{}\"", key);
                return false;
            }
        }
        if (!require_string(object, "name", release.name, error))
            return false;
        if (!package_charset(release.name) || release.name == "aura") {
            error = std::format("error: package name \"{}\" is not valid", release.name);
            return false;
        }
        if (!require_string(object, "vers", release.version, error))
            return false;
        SemVer ver;
        if (!parse_components(release.version, ver, 3, 3) || ver.patch < 0) {
            error = "error: index vers needs exact X.Y.Z";
            return false;
        }
        release.major = ver.major;
        release.minor = ver.minor;
        release.patch = ver.patch;
        if (!require_string(object, "git", release.git, error) || !good_git_url(release.git)) {
            error = "error: index git must be a url";
            return false;
        }
        if (!require_string(object, "commit", release.commit, error) ||
            !aura::pkg::hex_digits(release.commit, 40)) {
            error = "error: index commit must be 40 hex digits";
            return false;
        }
        if (!require_string(object, "tree", release.tree, error) ||
            !release.tree.starts_with("sha256:") ||
            !aura::pkg::hex_digits(std::string_view(release.tree).substr(7), 64)) {
            error = "error: index tree must be sha256 and 64 hex digits";
            return false;
        }
        const JVal* yanked = find_field(object, "yanked");
        if (yanked == nullptr || yanked->kind != JKind::Bool) {
            error = "error: index yanked must be a bool";
            return false;
        }
        release.yanked = yanked->boolean;
        const JVal* aura = find_field(object, "aura");
        if (aura != nullptr) {
            if (aura->kind != JKind::String) {
                error = "error: index aura must be a string";
                return false;
            }
            VersionConstraint constraint;
            if (!parse_constraint(aura->text, constraint)) {
                error = "error: index aura constraint needs ^, ~, =, or >=";
                return false;
            }
        }
        const JVal* sig = find_field(object, "sig");
        if (sig != nullptr) {
            if (sig->kind != JKind::String || !sig->text.starts_with("ed25519:") ||
                !aura::pkg::hex_digits(std::string_view(sig->text).substr(8), 128)) {
                error = "error: index sig must be ed25519 and 128 hex digits";
                return false;
            }
        }
        const JVal* caps = find_field(object, "caps");
        if (caps != nullptr) {
            if (caps->kind != JKind::Array) {
                error = "error: index caps must be an array";
                return false;
            }
            for (const JVal& item : caps->elements) {
                if (item.kind != JKind::String || !known_cap(item.text)) {
                    error = "error: index cap is not recognized";
                    return false;
                }
                release.capabilities.push_back(item.text);
            }
        }
        const JVal* deps = find_field(object, "deps");
        if (deps != nullptr) {
            if (deps->kind != JKind::Array) {
                error = "error: index deps must be an array";
                return false;
            }
            for (const JVal& item : deps->elements) {
                if (item.kind != JKind::Object) {
                    error = "error: index dep must be an object";
                    return false;
                }
                for (const std::string& key : item.keys) {
                    if (key != "name" && key != "req" && key != "optional") {
                        error = std::format("error: unknown field \"{}\"", key);
                        return false;
                    }
                }
                IndexDep dep;
                if (!require_string(item, "name", dep.name, error) || !package_charset(dep.name) ||
                    dep.name == "aura") {
                    error = "error: index dep name is not valid";
                    return false;
                }
                std::string req;
                if (!require_string(item, "req", req, error) ||
                    !parse_constraint(req, dep.version)) {
                    error = "error: index dep req needs ^, ~, =, or >=";
                    return false;
                }
                const JVal* optional = find_field(item, "optional");
                if (optional != nullptr) {
                    if (optional->kind != JKind::Bool) {
                        error = "error: index dep optional must be a bool";
                        return false;
                    }
                    dep.optional = optional->boolean;
                }
                release.deps.push_back(std::move(dep));
            }
        }
        const JVal* native = find_field(object, "native");
        if (native != nullptr) {
            if (native->kind != JKind::Array) {
                error = "error: index native must be an array";
                return false;
            }
            for (const JVal& item : native->elements) {
                if (item.kind != JKind::Object) {
                    error = "error: index native must be an object";
                    return false;
                }
                for (const std::string& key : item.keys) {
                    if (key != "target" && key != "url" && key != "sha256" && key != "sig" &&
                        key != "key") {
                        error = std::format("error: unknown field \"{}\"", key);
                        return false;
                    }
                }
                IndexNative art;
                if (!require_string(item, "target", art.target, error))
                    return false;
                if (!require_string(item, "url", art.url, error))
                    return false;
                if (!require_string(item, "sha256", art.sha256, error) ||
                    !aura::pkg::hex_digits(art.sha256, 64)) {
                    error = "error: index native sha256 must be 64 hex digits";
                    return false;
                }
                const JVal* sig = find_field(item, "sig");
                const JVal* key = find_field(item, "key");
                if ((sig == nullptr) != (key == nullptr)) {
                    error = "error: index native signature needs sig and key";
                    return false;
                }
                if (sig != nullptr) {
                    if (sig->kind != JKind::String || !ed25519_token(sig->text, 128, art.sig)) {
                        error = "error: index native sig must be ed25519 and 128 hex digits";
                        return false;
                    }
                    if (key->kind != JKind::String || !ed25519_token(key->text, 64, art.key)) {
                        error = "error: index native key must be ed25519 and 64 hex digits";
                        return false;
                    }
                }
                release.natives.push_back(std::move(art));
            }
        }
        return true;
    }

    [[nodiscard]] bool check_config(const fs::path& path, std::string& error) {
        std::error_code ec;
        if (!fs::exists(path, ec))
            return true;
        const fs::file_status st = fs::symlink_status(path, ec);
        if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) {
            error = "error: config.json is not a file";
            return false;
        }
        std::string text;
        if (!aura::pkg::read_binary(path, text, error))
            return false;
        JVal root;
        if (!parse_document(text, root, error))
            return false;
        if (root.kind != JKind::Object) {
            error = "error: config.json must be an object";
            return false;
        }
        for (const std::string& key : root.keys) {
            if (key != "version" && key != "dl-mirror" && key != "keys") {
                error = std::format("error: unknown field \"{}\"", key);
                return false;
            }
        }
        const JVal* version = find_field(root, "version");
        if (version == nullptr || version->kind != JKind::Number || version->text != "1") {
            error = "error: config.json version must be 1";
            return false;
        }
        const JVal* mirrors = find_field(root, "dl-mirror");
        if (mirrors != nullptr) {
            if (mirrors->kind != JKind::Array) {
                error = "error: config.json dl-mirror must be an array";
                return false;
            }
            for (const JVal& item : mirrors->elements) {
                if (item.kind != JKind::String) {
                    error = "error: config.json dl-mirror entries must be strings";
                    return false;
                }
            }
        }
        const JVal* keys = find_field(root, "keys");
        if (keys != nullptr) {
            if (keys->kind != JKind::Array) {
                error = "error: config.json keys must be an array";
                return false;
            }
            for (const JVal& item : keys->elements) {
                if (item.kind != JKind::String || !item.text.starts_with("ed25519:") ||
                    !aura::pkg::hex_digits(std::string_view(item.text).substr(8), 64)) {
                    error = "error: config.json key must be ed25519 and 64 hex digits";
                    return false;
                }
            }
        }
        return true;
    }

    [[nodiscard]] bool walk_index(const fs::path& root, const fs::path& dir, int depth,
                                  std::vector<fs::path>& files, std::string& error) {
        if (depth > 8) {
            error = "error: index path is too deep";
            return false;
        }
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
            if (name.empty() || name[0] == '.')
                continue;
            if (dir == root && name == "schema")
                continue;
            if (dir == root && name == "config.json")
                continue;
            const fs::file_status st = fs::symlink_status(entry, ec);
            if (ec) {
                error = std::format("error: cannot stat {}: {}", entry.string(), ec.message());
                return false;
            }
            if (fs::is_symlink(st)) {
                error = std::format("error: symlink \"{}\" is not an index file", name);
                return false;
            }
            if (fs::is_directory(st)) {
                if (!walk_index(root, entry, depth + 1, files, error))
                    return false;
                continue;
            }
            if (!fs::is_regular_file(st)) {
                error = std::format("error: \"{}\" is not an index file", entry.string());
                return false;
            }
            files.push_back(entry);
        }
        return true;
    }

    [[nodiscard]] bool load_lines(const fs::path& root, const fs::path& file,
                                  std::vector<IndexRelease>& out, std::set<std::string>& seen,
                                  std::string& error) {
        std::error_code ec;
        const fs::path rel = fs::relative(file, root, ec);
        if (ec) {
            error = std::format("error: cannot relativize {}", file.string());
            return false;
        }
        const std::string rel_text = rel.generic_string();
        std::string text;
        if (!aura::pkg::read_binary(file, text, error))
            return false;
        std::size_t cursor = 0;
        int line_no = 0;
        while (cursor < text.size()) {
            std::size_t eol = text.find('\n', cursor);
            if (eol == std::string::npos)
                eol = text.size();
            std::string_view line(text.data() + cursor, eol - cursor);
            cursor = eol < text.size() ? eol + 1 : text.size();
            ++line_no;
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            std::size_t begin = 0;
            while (begin < line.size() && (line[begin] == ' ' || line[begin] == '\t'))
                ++begin;
            if (begin == line.size())
                continue;
            JVal object;
            if (!parse_document(line.substr(begin), object, error)) {
                error = std::format("{}:{}: {}", rel_text, line_no, error);
                return false;
            }
            IndexRelease release;
            if (!release_from_object(object, release, error)) {
                error = std::format("{}:{}: {}", rel_text, line_no, error);
                return false;
            }
            std::string expect;
            if (!index_relpath(release.name, expect) || expect != rel_text ||
                file.filename().string() != release.name) {
                error = std::format("error: index path {}", rel_text);
                return false;
            }
            const std::string key = release.name + "\n" + release.version;
            if (!seen.insert(key).second) {
                error = std::format("error: version overwrite \"{}\" {}", release.name,
                                    release.version);
                return false;
            }
            if (!release.yanked)
                out.push_back(std::move(release));
        }
        return true;
    }

    void append_json_string(std::string& out, std::string_view text) {
        out.push_back('"');
        constexpr char kHex[] = "0123456789abcdef";
        for (const unsigned char c : text) {
            if (c == '"')
                out += "\\\"";
            else if (c == '\\')
                out += "\\\\";
            else if (c == '\b')
                out += "\\b";
            else if (c == '\f')
                out += "\\f";
            else if (c == '\n')
                out += "\\n";
            else if (c == '\r')
                out += "\\r";
            else if (c == '\t')
                out += "\\t";
            else if (c < 0x20U) {
                out += "\\u00";
                out.push_back(kHex[c >> 4U]);
                out.push_back(kHex[c & 0x0FU]);
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        out.push_back('"');
    }

    [[nodiscard]] bool run_git(const std::vector<std::string>& args, std::string* output,
                               std::string& error) {
        if (args.empty()) {
            error = "error: empty command";
            return false;
        }
        std::vector<std::string> owned = args;
        std::vector<char*> argv;
        argv.reserve(owned.size() + 1);
        for (std::string& arg : owned)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const fs::path out_path =
            fs::temp_directory_path() /
            std::format("aura-index-{}-{}.out", static_cast<long long>(::getpid()), stamp);
        const fs::path err_path =
            fs::temp_directory_path() /
            std::format("aura-index-{}-{}.err", static_cast<long long>(::getpid()), stamp);
        const pid_t pid = ::fork();
        if (pid < 0) {
            error = "error: cannot fork";
            return false;
        }
        if (pid == 0) {
            ::setenv("GIT_TERMINAL_PROMPT", "0", 1);
            const int out_fd = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            const int err_fd = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out_fd < 0 || err_fd < 0 || ::dup2(out_fd, STDOUT_FILENO) < 0 ||
                ::dup2(err_fd, STDERR_FILENO) < 0)
                ::_exit(127);
            ::close(out_fd);
            ::close(err_fd);
            ::execvp(argv[0], argv.data());
            ::_exit(127);
        }
        int status = 0;
        if (::waitpid(pid, &status, 0) < 0) {
            error = "error: wait failed";
            std::error_code ec;
            fs::remove(out_path, ec);
            fs::remove(err_path, ec);
            return false;
        }
        std::string stdout_text;
        std::string stderr_text;
        std::string ignored;
        aura::pkg::read_binary(out_path, stdout_text, ignored);
        aura::pkg::read_binary(err_path, stderr_text, ignored);
        std::error_code ec;
        fs::remove(out_path, ec);
        fs::remove(err_path, ec);
        if (output != nullptr)
            *output = std::move(stdout_text);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
            return true;
        if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
            error = std::format("error: {} is not installed", args[0]);
        else
            error = std::format("error: {} failed", args[0]);
        return false;
    }

    [[nodiscard]] bool normalize_sig(std::string_view text, std::string& out, std::string& error) {
        constexpr std::string_view kPrefix = "ed25519:";
        std::string_view hex = text;
        if (hex.starts_with(kPrefix))
            hex.remove_prefix(kPrefix.size());
        if (!aura::pkg::hex_digits(hex, 128)) {
            error = "error: --sig needs ed25519 and 128 hex digits";
            return false;
        }
        out = std::string(kPrefix);
        out.append(hex);
        return true;
    }

    [[nodiscard]] bool write_atomic(const fs::path& dest, const std::string& text,
                                    std::string& error) {
        const fs::path tmp = dest.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                error = "error: cannot write the index file";
                return false;
            }
            out << text;
            out.close();
            if (!out) {
                error = "error: cannot write the index file";
                std::error_code ec;
                fs::remove(tmp, ec);
                return false;
            }
        }
        std::error_code ec;
        fs::rename(tmp, dest, ec);
        if (ec) {
            error = std::format("error: cannot replace the index file ({})", ec.message());
            fs::remove(tmp, ec);
            return false;
        }
        return true;
    }

    [[nodiscard]] bool same_snapshot(const fs::path& file, const std::string& name,
                                     const std::string& version, const std::string& commit,
                                     const std::string& tree, bool& same, std::string& error) {
        same = false;
        std::error_code ec;
        if (!fs::is_regular_file(file, ec))
            return true;
        std::string text;
        if (!aura::pkg::read_binary(file, text, error))
            return false;
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            std::size_t eol = text.find('\n', cursor);
            if (eol == std::string::npos)
                eol = text.size();
            std::string_view line(text.data() + cursor, eol - cursor);
            cursor = eol < text.size() ? eol + 1 : text.size();
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            if (line.empty())
                continue;
            JVal object;
            if (!parse_document(line, object, error))
                return false;
            IndexRelease release;
            if (!release_from_object(object, release, error))
                return false;
            if (release.name != name || release.version != version)
                continue;
            if (release.commit == commit && release.tree == tree) {
                same = true;
                return true;
            }
            error = "error: version overwrite";
            return false;
        }
        return true;
    }

} // namespace

bool load_package_index(const fs::path& root, std::vector<IndexRelease>& out, std::string& error) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        error = std::format("error: local index {} does not exist", root.string());
        return false;
    }
    if (!check_config(root / "config.json", error))
        return false;
    std::vector<fs::path> files;
    if (!walk_index(root, root, 0, files, error))
        return false;
    std::set<std::string> seen;
    out.clear();
    for (const fs::path& file : files) {
        if (!load_lines(root, file, out, seen, error))
            return false;
    }
    return true;
}

bool publish_index_line(const fs::path& project, const fs::path& index_root, bool write,
                        std::string_view signature, std::string& line, std::string& error) {
    const fs::path manifest_path = project / "aura.toml";
    std::string manifest_text;
    if (!aura::pkg::read_binary(manifest_path, manifest_text, error))
        return false;
    const ManifestResult parsed = parse_manifest(manifest_text);
    if (!parsed.ok()) {
        const ManifestError& err = parsed.errors.front();
        error = std::format("{}:{}: {}", manifest_path.string(), err.line, err.message);
        return false;
    }
    if (!parsed.manifest.has_package || parsed.manifest.package.name.empty() ||
        parsed.manifest.package.version.empty()) {
        error = "error: aura publish needs [package]";
        return false;
    }
    const std::string name = parsed.manifest.package.name;
    const std::string version = parsed.manifest.package.version;
    std::string toplevel;
    if (!run_git({"git", "-C", project.string(), "rev-parse", "--show-toplevel"}, &toplevel,
                 error)) {
        error = "error: package root is not a git checkout";
        return false;
    }
    std::error_code ec;
    const fs::path canon_top = fs::weakly_canonical(fs::path(aura::pkg::trim_copy(toplevel)), ec);
    const fs::path canon_project = fs::weakly_canonical(project, ec);
    if (ec || canon_top.empty() || canon_top != canon_project) {
        error = "error: package root is not the git toplevel";
        return false;
    }
    std::string porcelain;
    if (!run_git({"git", "-C", project.string(), "status", "--porcelain"}, &porcelain, error))
        return false;
    if (!aura::pkg::trim_copy(porcelain).empty()) {
        error = "error: worktree is not clean";
        return false;
    }
    std::string head;
    if (!run_git({"git", "-C", project.string(), "rev-parse", "HEAD"}, &head, error))
        return false;
    head = aura::pkg::trim_copy(head);
    aura::pkg::lower_ascii(head);
    if (!aura::pkg::hex_digits(head, 40)) {
        error = "error: git rev-parse did not return a commit";
        return false;
    }
    const std::string spec = "v" + version + "^{commit}";
    std::string peeled;
    std::string tag_error;
    if (!run_git({"git", "-C", project.string(), "rev-parse", "--verify", spec}, &peeled,
                 tag_error)) {
        error = std::format("error: tag v{} is missing", version);
        return false;
    }
    peeled = aura::pkg::trim_copy(peeled);
    aura::pkg::lower_ascii(peeled);
    if (peeled != head) {
        error = std::format("error: tag v{} is not the current commit", version);
        return false;
    }
    std::string tree;
    if (!aura::pkg::canonical_tree_hash(project, false, tree, error))
        return false;
    std::string remote;
    std::string remote_error;
    if (!run_git({"git", "-C", project.string(), "remote", "get-url", "origin"}, &remote,
                 remote_error))
        remote.clear();
    remote = aura::pkg::trim_copy(remote);
    if (remote.empty())
        remote = "file://" + canon_project.generic_string();
    std::string sig;
    if (!signature.empty() && !normalize_sig(signature, sig, error))
        return false;

    line.clear();
    line.push_back('{');
    line += "\"name\":";
    append_json_string(line, name);
    line += ",\"vers\":";
    append_json_string(line, version);
    line += ",\"git\":";
    append_json_string(line, remote);
    line += ",\"commit\":";
    append_json_string(line, head);
    line += ",\"tree\":";
    append_json_string(line, tree);
    bool any_dep = false;
    std::string deps;
    deps.push_back('[');
    for (const Dependency& dep : parsed.manifest.deps) {
        if (dep.kind != DepKind::Index || !dep.has_version)
            continue;
        if (any_dep)
            deps.push_back(',');
        any_dep = true;
        deps += "{\"name\":";
        append_json_string(deps, dep.name);
        deps += ",\"req\":";
        append_json_string(deps, dep.version_text);
        deps += ",\"optional\":false}";
    }
    deps.push_back(']');
    if (any_dep) {
        line += ",\"deps\":";
        line += deps;
    }
    if (parsed.manifest.package.has_aura) {
        line += ",\"aura\":";
        append_json_string(line, parsed.manifest.package.aura_text);
    }
    if (parsed.manifest.package.has_capabilities && !parsed.manifest.package.capabilities.empty()) {
        line += ",\"caps\":[";
        for (std::size_t index = 0; index < parsed.manifest.package.capabilities.size(); ++index) {
            if (index != 0)
                line.push_back(',');
            append_json_string(line, parsed.manifest.package.capabilities[index]);
        }
        line.push_back(']');
    }
    if (!sig.empty()) {
        line += ",\"sig\":";
        append_json_string(line, sig);
    }
    line += ",\"yanked\":false}";

    if (!write)
        return true;
    if (index_root.empty()) {
        error = "error: --index needs a directory";
        return false;
    }
    if (fs::exists(index_root, ec) && !fs::is_directory(index_root, ec)) {
        error = "error: --index needs a directory";
        return false;
    }
    fs::create_directories(index_root, ec);
    if (ec) {
        error = "error: cannot create the index directory";
        return false;
    }
    std::string rel;
    if (!index_relpath(name, rel)) {
        error = std::format("error: package name \"{}\" is not valid", name);
        return false;
    }
    const fs::path dest = index_root / rel;
    fs::create_directories(dest.parent_path(), ec);
    if (ec) {
        error = "error: cannot create the index path";
        return false;
    }
    bool same = false;
    if (!same_snapshot(dest, name, version, head, tree, same, error))
        return false;
    if (same)
        return true;
    std::string previous;
    if (fs::is_regular_file(dest, ec)) {
        if (!aura::pkg::read_binary(dest, previous, error))
            return false;
    }
    if (!previous.empty() && previous.back() != '\n')
        previous.push_back('\n');
    previous += line;
    previous.push_back('\n');
    return write_atomic(dest, previous, error);
}

} // namespace aura::cli
