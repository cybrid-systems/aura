#include "core/scale_constants.hh"
// package_index.cpp — sparse index, one publish line, and the remote client.
//
// A local directory is read in place. An http(s) URL, or no AURA_PKG_INDEX,
// is cached under ~/.aura/index/<sha256>/ and revalidated with ETag.
// aura run and aura test never fetch. docs/pkg/index.md is the format.
// This file does not open a pull request.

#include "cli/package_index.hh"

#include "compiler/package_fetch_guard.hh"
#include "compiler/package_lint.hh"
#include "compiler/package_tree.hh"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <print>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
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
        while (out.elements.size() < ::aura::scale::kFourK) {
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
        while (out.keys.size() < ::aura::scale::kBits64) {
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
            !aura::pkg::hex_digits(release.commit, ::aura::scale::kForty)) {
            error = "error: index commit must be 40 hex digits";
            return false;
        }
        if (!require_string(object, "tree", release.tree, error) ||
            !release.tree.starts_with("sha256:") ||
            !aura::pkg::hex_digits(std::string_view(release.tree).substr(7),
                                   ::aura::scale::kBits64)) {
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
                !aura::pkg::hex_digits(std::string_view(sig->text).substr(8),
                                       ::aura::scale::kOneTwentyEight)) {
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
                if (!require_string(item, "req", dep.req, error) ||
                    !parse_constraint(dep.req, dep.version)) {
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
                    !aura::pkg::hex_digits(art.sha256, ::aura::scale::kBits64)) {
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
                    if (sig->kind != JKind::String ||
                        !ed25519_token(sig->text, ::aura::scale::kOneTwentyEight, art.sig)) {
                        error = "error: index native sig must be ed25519 and 128 hex digits";
                        return false;
                    }
                    if (key->kind != JKind::String ||
                        !ed25519_token(key->text, ::aura::scale::kBits64, art.key)) {
                        error = "error: index native key must be ed25519 and 64 hex digits";
                        return false;
                    }
                }
                release.natives.push_back(std::move(art));
            }
        }
        return true;
    }

    struct IndexConfig {
        std::vector<std::string> keys;
        std::vector<std::string> packages;
        bool has_packages = false;
    };

    [[nodiscard]] bool config_from_text(const std::string& text, IndexConfig& out,
                                        std::string& error) {
        out = {};
        JVal root;
        if (!parse_document(text, root, error)) {
            error = "error: index response is truncated or not JSON";
            return false;
        }
        if (root.kind != JKind::Object) {
            error = "error: config.json must be an object";
            return false;
        }
        for (const std::string& key : root.keys) {
            if (key != "version" && key != "dl-mirror" && key != "keys" && key != "packages") {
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
                    !aura::pkg::hex_digits(std::string_view(item.text).substr(8),
                                           ::aura::scale::kBits64)) {
                    error = "error: config.json key must be ed25519 and 64 hex digits";
                    return false;
                }
                out.keys.push_back(item.text);
            }
        }
        const JVal* packages = find_field(root, "packages");
        if (packages != nullptr) {
            if (packages->kind != JKind::Array) {
                error = "error: config.json packages must be an array";
                return false;
            }
            out.has_packages = true;
            for (const JVal& item : packages->elements) {
                if (item.kind != JKind::String || !package_charset(item.text) ||
                    item.text == "aura") {
                    error = "error: config.json packages entries must be package names";
                    return false;
                }
                out.packages.push_back(item.text);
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
        IndexConfig ignored;
        return config_from_text(text, ignored, error);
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
            // #5861: a package file always sits in a subdirectory (1/, 2/,
            // 3/x/, ab/cd/), so a plain file at the root is never one: the
            // official checkout keeps README.md / LICENSE / CONTRIBUTING.md there.
            if (!ec && dir == root && fs::is_regular_file(st))
                continue;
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
                                  bool include_yanked, std::string& error) {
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
            if (include_yanked || !release.yanked)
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

    // Issue #5816: same guarded runner as package fetch (private temp files,
    // process group, AURA_PKG_TIMEOUT).
    [[nodiscard]] bool run_git(const std::vector<std::string>& args, std::string* output,
                               std::string& error) {
        return aura::pkg::guard::run_tool(aura::pkg::guard::Tool::Git, args, output, error) ==
               aura::pkg::guard::RunStatus::Ok;
    }

    [[nodiscard]] bool normalize_sig(std::string_view text, std::string& out, std::string& error) {
        constexpr std::string_view kPrefix = "ed25519:";
        std::string_view hex = text;
        if (hex.starts_with(kPrefix))
            hex.remove_prefix(kPrefix.size());
        if (!aura::pkg::hex_digits(hex, ::aura::scale::kOneTwentyEight)) {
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

    constexpr std::string_view kIndexHint = "hint: aura index update";
    constexpr std::string_view kAcceptHint = "hint: aura index update --accept-keys";

    struct Source {
        std::string configured;
        bool remote = false;
        fs::path local;
    };

    [[nodiscard]] bool offline_now() {
        if (const char* offline = std::getenv("AURA_PKG_OFFLINE");
            offline != nullptr && std::string_view(offline) == "1")
            return true;
        if (const char* frozen = std::getenv("AURA_PKG_FROZEN");
            frozen != nullptr && std::string_view(frozen) == "1")
            return true;
        return false;
    }

    [[nodiscard]] std::string mirror_rewrite(std::string url) {
        const char* mirror = std::getenv("AURA_PKG_MIRROR");
        if (mirror == nullptr || mirror[0] == '\0')
            return url;
        constexpr std::string_view kHttps = "https://github.com/";
        constexpr std::string_view kHttp = "http://github.com/";
        std::string rest;
        if (url.starts_with(kHttps))
            rest = url.substr(kHttps.size());
        else if (url.starts_with(kHttp))
            rest = url.substr(kHttp.size());
        else
            return url;
        std::string root(mirror);
        while (!root.empty() && root.back() == '/')
            root.pop_back();
        return root + "/" + rest;
    }

    // https://github.com/<owner>/<repo> with an optional .git and trailing slash.
    // Any extra path stays a plain URL prefix instead of the raw/HEAD mapping.
    [[nodiscard]] bool github_repo(std::string url, std::string& owner_repo) {
        while (!url.empty() && url.back() == '/')
            url.pop_back();
        if (url.ends_with(".git"))
            url.resize(url.size() - 4);
        constexpr std::string_view kHttps = "https://github.com/";
        constexpr std::string_view kHttp = "http://github.com/";
        std::string_view rest;
        if (url.starts_with(kHttps))
            rest = std::string_view(url).substr(kHttps.size());
        else if (url.starts_with(kHttp))
            rest = std::string_view(url).substr(kHttp.size());
        else
            return false;
        const auto slash = rest.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= rest.size())
            return false;
        if (rest.find('/', slash + 1) != std::string_view::npos)
            return false;
        owner_repo.assign(rest);
        return true;
    }

    [[nodiscard]] std::string file_url(const std::string& configured, const std::string& rel) {
        std::string owner_repo;
        std::string url;
        if (github_repo(configured, owner_repo)) {
            url = "https://github.com/" + owner_repo + "/raw/HEAD/" + rel;
        } else {
            std::string base = configured;
            while (!base.empty() && base.back() == '/')
                base.pop_back();
            url = base + "/" + rel;
        }
        return mirror_rewrite(url);
    }

    [[nodiscard]] bool resolve_source(Source& out, std::string& error) {
        out = {};
        const char* env = std::getenv("AURA_PKG_INDEX");
        if (env == nullptr || env[0] == '\0') {
            out.configured.assign(kDefaultIndexUrl);
            out.remote = true;
            return true;
        }
        const std::string_view text(env);
        if (text.starts_with("https://") || text.starts_with("http://")) {
            out.configured.assign(text);
            out.remote = true;
            return true;
        }
        std::error_code ec;
        if (!fs::is_directory(env, ec)) {
            error = std::format(
                "error: AURA_PKG_INDEX {} does not exist or is not a directory or an http(s) URL",
                text);
            return false;
        }
        out.configured.assign(text);
        out.local = fs::path(env);
        return true;
    }

    [[nodiscard]] bool cache_dir_for(const Source& source, fs::path& out, std::string& error) {
        const char* home = std::getenv("HOME");
        if (home == nullptr || home[0] == '\0') {
            error = "error: HOME is not set";
            return false;
        }
        std::string hex;
        if (!aura::pkg::sha256_string(source.configured, hex, error))
            return false;
        out = fs::path(home) / ".aura" / "index" / hex;
        return true;
    }

    [[nodiscard]] bool read_config_file(const fs::path& path, IndexConfig& out, bool& present,
                                        std::string& error) {
        present = false;
        out = {};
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
        present = true;
        return config_from_text(text, out, error);
    }

    [[nodiscard]] bool apply_official_from(const fs::path& root, std::string& error) {
        IndexConfig config;
        bool present = false;
        if (!read_config_file(root / "config.json", config, present, error))
            return false;
        if (present && config.has_packages)
            note_index_official_packages(std::move(config.packages));
        return true;
    }

    [[nodiscard]] bool ndjson_ok(const std::string& text, std::string& error) {
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            std::size_t eol = text.find('\n', cursor);
            if (eol == std::string::npos)
                eol = text.size();
            std::string_view line(text.data() + cursor, eol - cursor);
            cursor = eol < text.size() ? eol + 1 : text.size();
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            bool blank = true;
            for (const char c : line) {
                if (c != ' ' && c != '\t') {
                    blank = false;
                    break;
                }
            }
            if (blank)
                continue;
            JVal object;
            if (!parse_document(line, object, error) || object.kind != JKind::Object) {
                error = "error: index response is truncated or not JSON";
                return false;
            }
        }
        return true;
    }

    void remove_file(const fs::path& path) {
        std::error_code ec;
        fs::remove(path, ec);
    }

    // Drop the download scratch files. .partial is skipped by the index walk;
    // an empty one is removed so a failed GET leaves no temp file behind.
    void discard_download(const fs::path& cache, const fs::path& partial, const fs::path& header) {
        remove_file(partial);
        remove_file(header);
        std::error_code ec;
        fs::path dir = partial.parent_path();
        const fs::path stop = cache / ".partial";
        while (dir != stop) {
            if (!fs::is_empty(dir, ec))
                return;
            const fs::path parent = dir.parent_path();
            fs::remove(dir, ec);
            if (parent.empty() || parent == dir)
                return;
            dir = parent;
        }
        if (fs::is_empty(stop, ec))
            fs::remove(stop, ec);
    }

    // Issue #5816/#5818: the index client goes through the same guarded runner
    // as package fetch (private 0700 temp dir, process group, AURA_PKG_TIMEOUT,
    // "required program ... run aura pkg doctor" when curl is missing).
    [[nodiscard]] bool run_curl(const std::vector<std::string>& args, std::string& output,
                                std::string& error) {
        if (args.empty() || args.front() != "curl") {
            error = "error: empty command";
            return false;
        }
        const std::vector<std::string> rest(args.begin() + 1, args.end());
        std::string detail;
        const auto status =
            aura::pkg::guard::run_tool(aura::pkg::guard::Tool::Curl, rest, &output, detail);
        if (status == aura::pkg::guard::RunStatus::Ok)
            return true;
        if (status == aura::pkg::guard::RunStatus::Missing) {
            error = detail;
        } else {
            constexpr std::string_view kPrefix = "error: ";
            std::string_view why(detail);
            if (why.starts_with(kPrefix))
                why.remove_prefix(kPrefix.size());
            error = why.empty() ? std::string("error: index download failed")
                                : std::format("error: index download failed ({})", why);
        }
        return false;
    }

    [[nodiscard]] std::string last_header(const std::string& headers, std::string_view name) {
        std::string found;
        std::size_t cursor = 0;
        while (cursor < headers.size()) {
            std::size_t eol = headers.find('\n', cursor);
            if (eol == std::string::npos)
                eol = headers.size();
            std::string_view line(headers.data() + cursor, eol - cursor);
            cursor = eol < headers.size() ? eol + 1 : headers.size();
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            const auto colon = line.find(':');
            if (colon == std::string_view::npos)
                continue;
            const std::string_view key = line.substr(0, colon);
            if (key.size() != name.size())
                continue;
            bool match = true;
            for (std::size_t index = 0; index < key.size(); ++index) {
                char left = key[index];
                char right = name[index];
                if (left >= 'A' && left <= 'Z')
                    left = static_cast<char>(left - 'A' + 'a');
                if (right >= 'A' && right <= 'Z')
                    right = static_cast<char>(right - 'A' + 'a');
                if (left != right) {
                    match = false;
                    break;
                }
            }
            if (!match)
                continue;
            std::string_view value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                value.remove_prefix(1);
            found.assign(value);
        }
        return found;
    }

    [[nodiscard]] bool keys_equal(std::vector<std::string> left, std::vector<std::string> right) {
        std::sort(left.begin(), left.end());
        std::sort(right.begin(), right.end());
        return left == right;
    }

    [[nodiscard]] std::string fingerprint_block(std::string_view label,
                                                std::vector<std::string> keys) {
        std::sort(keys.begin(), keys.end());
        if (keys.empty())
            return std::format("{} fingerprint: (none)\n", label);
        std::string out;
        for (const std::string& key : keys)
            out += std::format("{} fingerprint: {}\n", label, key);
        return out;
    }

    [[nodiscard]] bool commit_replace(const fs::path& partial, const fs::path& dest,
                                      std::string& error) {
        std::error_code ec;
        fs::create_directories(dest.parent_path(), ec);
        if (ec) {
            error = "error: cannot create the index cache";
            remove_file(partial);
            return false;
        }
        fs::rename(partial, dest, ec);
        if (ec) {
            error = std::format("error: cannot replace the index file ({})", ec.message());
            remove_file(partial);
            return false;
        }
        return true;
    }

    [[nodiscard]] bool write_etag(const fs::path& path, const std::string& etag,
                                  std::string& error) {
        if (etag.empty()) {
            remove_file(path);
            return true;
        }
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            error = "error: cannot create the index cache";
            return false;
        }
        const fs::path tmp = path.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                error = "error: cannot write the index cache";
                return false;
            }
            out << etag;
            out.close();
            if (!out) {
                remove_file(tmp);
                error = "error: cannot write the index cache";
                return false;
            }
        }
        fs::rename(tmp, path, ec);
        if (ec) {
            remove_file(tmp);
            error = std::format("error: cannot replace the index file ({})", ec.message());
            return false;
        }
        return true;
    }

    [[nodiscard]] bool download_cached(const Source& source, const fs::path& cache,
                                       const std::string& rel, bool is_config, bool accept_keys,
                                       IndexFileState& state, std::string& error) {
        state.path = rel;
        const fs::path dest = cache / rel;
        const fs::path etag_path = cache / ".etags" / rel;
        const fs::path partial = cache / ".partial" / rel;
        const fs::path header_path(partial.string() + ".hdr");
        std::error_code ec;
        if (offline_now()) {
            if (fs::is_regular_file(dest, ec) && !fs::is_symlink(dest, ec)) {
                state.status = "cached";
                return true;
            }
            if (is_config)
                error = std::format("error: package index is not cached\n{}", kIndexHint);
            else
                error = std::format("error: index file \"{}\" is not cached\n{}", rel, kIndexHint);
            return false;
        }
        fs::create_directories(partial.parent_path(), ec);
        if (ec) {
            error = "error: cannot create the index cache";
            return false;
        }
        std::string previous_etag;
        if (fs::is_regular_file(etag_path, ec)) {
            std::string ignored;
            if (aura::pkg::read_binary(etag_path, previous_etag, ignored)) {
                while (!previous_etag.empty() &&
                       (previous_etag.back() == '\n' || previous_etag.back() == '\r'))
                    previous_etag.pop_back();
            } else {
                previous_etag.clear();
            }
        }
        std::vector<std::string> args{
            "curl",          "--silent",           "--show-error", "--location",     "--proto",
            "=http,https",   "--connect-timeout",  "10",           "--max-time",     "60",
            "--dump-header", header_path.string(), "--output",     partial.string(), "-w",
            "%{http_code}"};
        if (!previous_etag.empty())
            args.insert(args.end(), {"-H", "If-None-Match: " + previous_etag});
        args.push_back(file_url(source.configured, rel));
        std::string code;
        if (!run_curl(args, code, error)) {
            discard_download(cache, partial, header_path);
            return false;
        }
        code = aura::pkg::trim_copy(code);
        if (code == "304") {
            discard_download(cache, partial, header_path);
            if (!fs::is_regular_file(dest, ec)) {
                remove_file(etag_path);
                error = "error: index download failed (HTTP 304)";
                return false;
            }
            state.status = "not-modified";
            return true;
        }
        if (code != "200") {
            discard_download(cache, partial, header_path);
            if (code.empty())
                code = "0";
            error = std::format("error: index download failed (HTTP {})", code);
            return false;
        }
        std::string body;
        if (!aura::pkg::read_binary(partial, body, error)) {
            discard_download(cache, partial, header_path);
            return false;
        }
        if (is_config) {
            IndexConfig fresh;
            if (!config_from_text(body, fresh, error)) {
                discard_download(cache, partial, header_path);
                return false;
            }
            if (fs::is_regular_file(dest, ec)) {
                IndexConfig old;
                bool old_present = false;
                std::string old_error;
                if (!read_config_file(dest, old, old_present, old_error) || !old_present) {
                    discard_download(cache, partial, header_path);
                    error = old_error.empty() ? std::string("error: config.json is not a file")
                                              : old_error;
                    return false;
                }
                if (!keys_equal(old.keys, fresh.keys) && !accept_keys) {
                    discard_download(cache, partial, header_path);
                    error = "error: index keys changed\n";
                    error += fingerprint_block("old", old.keys);
                    error += fingerprint_block("new", fresh.keys);
                    error += kAcceptHint;
                    return false;
                }
            }
        } else if (!ndjson_ok(body, error)) {
            discard_download(cache, partial, header_path);
            return false;
        }
        if (!commit_replace(partial, dest, error)) {
            discard_download(cache, partial, header_path);
            return false;
        }
        std::string headers;
        std::string ignored;
        if (!aura::pkg::read_binary(header_path, headers, ignored))
            headers.clear();
        remove_file(header_path);
        discard_download(cache, partial, header_path);
        const std::string etag = last_header(headers, "etag");
        if (!write_etag(etag_path, etag, error))
            return false;
        state.status = "fetched";
        return true;
    }

    [[nodiscard]] bool sync_index(std::span<const std::string> packages, bool accept_keys,
                                  bool fetch_config, IndexUpdate& report, std::string& error) {
        report = {};
        Source source;
        if (!resolve_source(source, error))
            return false;
        report.source = source.configured;
        if (!source.remote) {
            report.cache = source.local.string();
            return apply_official_from(source.local, error);
        }
        fs::path cache;
        if (!cache_dir_for(source, cache, error))
            return false;
        report.cache = cache.string();
        if (!fetch_config && packages.empty())
            return apply_official_from(cache, error);
        IndexFileState config_state;
        if (!download_cached(source, cache, "config.json", true, accept_keys, config_state, error))
            return false;
        report.files.push_back(std::move(config_state));
        if (!apply_official_from(cache, error))
            return false;
        std::vector<std::string> seen;
        for (const std::string& name : packages) {
            if (std::find(seen.begin(), seen.end(), name) != seen.end())
                continue;
            seen.push_back(name);
            std::string rel;
            if (!index_relpath(name, rel)) {
                error = std::format("error: package name \"{}\" is not valid", name);
                return false;
            }
            IndexFileState file_state;
            if (!download_cached(source, cache, rel, false, false, file_state, error))
                return false;
            report.files.push_back(std::move(file_state));
        }
        return true;
    }

} // namespace

bool load_package_index(const fs::path& root, std::vector<IndexRelease>& out, std::string& error,
                        bool include_yanked) {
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
        if (!load_lines(root, file, out, seen, include_yanked, error))
            return false;
    }
    return true;
}

bool publish_index_line(const fs::path& project, const fs::path& index_root, bool write,
                        std::string_view signature, std::string& line, std::string& error) {
    if (!index_root.empty()) {
        std::error_code dir_ec;
        if (fs::is_directory(index_root, dir_ec) && !apply_index_official_names(index_root, error))
            return false;
    }
    const fs::path manifest_path = project / "aura.toml";
    std::string manifest_text;
    if (!aura::pkg::read_binary(manifest_path, manifest_text, error))
        return false;
    const ManifestResult parsed = parse_manifest(manifest_text);
    if (!parsed.ok()) {
        const ManifestError& err = parsed.errors().front();
        error = std::format("{}:{}: {}", manifest_path.string(), err.line, err.message);
        return false;
    }
    if (!parsed.manifest().has_package || parsed.manifest().package.name.empty() ||
        parsed.manifest().package.version.empty()) {
        error = "error: aura publish needs [package]";
        return false;
    }
    const std::string name = parsed.manifest().package.name;
    const std::string version = parsed.manifest().package.version;
    const aura::compiler::pkglint::Report lint = aura::compiler::pkglint::lint_package(project);
    if (!lint.warnings.empty())
        std::print(std::cerr, "{}", lint.warnings);
    if (!lint.unknown.empty())
        std::print(std::cerr, "{}", lint.unknown);
    if (!lint.ok) {
        error = lint.errors;
        while (!error.empty() && (error.back() == '\n' || error.back() == '\r'))
            error.pop_back();
        if (error.empty())
            error = "error: package capability lint failed";
        return false;
    }
    std::string toplevel;
    if (!run_git({"-C", project.string(), "rev-parse", "--show-toplevel"}, &toplevel, error)) {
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
    if (!run_git({"-C", project.string(), "status", "--porcelain"}, &porcelain, error))
        return false;
    if (!aura::pkg::trim_copy(porcelain).empty()) {
        error = "error: worktree is not clean";
        return false;
    }
    std::string head;
    if (!run_git({"-C", project.string(), "rev-parse", "HEAD"}, &head, error))
        return false;
    head = aura::pkg::trim_copy(head);
    aura::pkg::lower_ascii(head);
    if (!aura::pkg::hex_digits(head, ::aura::scale::kForty)) {
        error = "error: git rev-parse did not return a commit";
        return false;
    }
    const std::string spec = "v" + version + "^{commit}";
    std::string peeled;
    std::string tag_error;
    if (!run_git({"-C", project.string(), "rev-parse", "--verify", spec}, &peeled, tag_error)) {
        error = std::format("error: tag v{} is missing", version);
        return false;
    }
    peeled = aura::pkg::trim_copy(peeled);
    aura::pkg::lower_ascii(peeled);
    if (peeled != head) {
        error = std::format("error: tag v{} is not the current commit", version);
        return false;
    }
    // Issue #5866: hash the tag commit's tracked files, not the worktree.
    // Ignored build products (native .so, caches) are absent from a fresh
    // clone, so including them produced an index tree the checker rejects.
    std::string listing;
    if (!run_git({"-C", project.string(), "ls-tree", "-r", "-z", "HEAD"}, &listing, error))
        return false;
    std::vector<std::string> tracked;
    std::size_t cursor = 0;
    while (cursor < listing.size()) {
        const std::size_t nul = listing.find('\0', cursor);
        if (nul == std::string::npos) {
            error = "error: git ls-tree output is malformed";
            return false;
        }
        const std::string_view record(listing.data() + cursor, nul - cursor);
        const std::size_t tab = record.find('\t');
        if (tab == std::string_view::npos) {
            error = "error: git ls-tree output is malformed";
            return false;
        }
        const std::string_view meta = record.substr(0, tab);
        const std::size_t space = meta.find(' ');
        if (space == std::string_view::npos) {
            error = "error: git ls-tree output is malformed";
            return false;
        }
        const std::string_view mode = meta.substr(0, space);
        const std::string_view path = record.substr(tab + 1);
        if (mode == "160000") {
            // Submodule gitlink: the commit tree has no blob and a plain
            // clone leaves the directory empty. Skip rather than hash a
            // possibly initialized checkout that the checker would not see.
        } else if (mode == "100644" || mode == "100755" || mode == "120000") {
            tracked.emplace_back(path);
        } else {
            error = std::format("error: unsupported git mode {} for {}", mode, path);
            return false;
        }
        cursor = nul + 1;
    }
    std::string tree;
    if (!aura::pkg::canonical_tree_hash_from_list(project, tracked, tree, error))
        return false;
    std::string remote;
    std::string remote_error;
    if (!run_git({"-C", project.string(), "remote", "get-url", "origin"}, &remote, remote_error))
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
    for (const Dependency& dep : parsed.manifest().deps) {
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
    if (parsed.manifest().package.has_aura) {
        line += ",\"aura\":";
        append_json_string(line, parsed.manifest().package.aura_text);
    }
    if (parsed.manifest().package.has_capabilities &&
        !parsed.manifest().package.capabilities.empty()) {
        line += ",\"caps\":[";
        for (std::size_t index = 0; index < parsed.manifest().package.capabilities.size();
             ++index) {
            if (index != 0)
                line.push_back(',');
            append_json_string(line, parsed.manifest().package.capabilities[index]);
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

namespace {

    // ── Issue #5821: aura publish opens the index pull request ──────────
    // With the publisher's own credentials (GITHUB_TOKEN, else `gh auth
    // token`), like `brew bump-formula-pr`: fork the index, put the line on
    // branch publish/<name>-<version> of the fork, open (or reuse) the pull
    // request. The token lives in memory and in a 0600 header file inside a
    // private 0700 directory; it is never on a command line, in output, or
    // in an error message.

    constexpr std::string_view kB64 =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    [[nodiscard]] std::string base64_encode(std::string_view bytes) {
        std::string out;
        out.reserve(((bytes.size() + 2) / 3) * 4);
        std::size_t index = 0;
        while (index + 3 <= bytes.size()) {
            const auto triple =
                (static_cast<unsigned>(static_cast<unsigned char>(bytes[index])) << 16U) |
                (static_cast<unsigned>(static_cast<unsigned char>(bytes[index + 1])) << 8U) |
                static_cast<unsigned>(static_cast<unsigned char>(bytes[index + 2]));
            out.push_back(kB64[(triple >> 18U) & 63U]);
            out.push_back(kB64[(triple >> 12U) & 63U]);
            out.push_back(kB64[(triple >> 6U) & 63U]);
            out.push_back(kB64[triple & 63U]);
            index += 3;
        }
        const std::size_t left = bytes.size() - index;
        if (left > 0) {
            unsigned triple = static_cast<unsigned>(static_cast<unsigned char>(bytes[index]))
                              << 16U;
            if (left == 2)
                triple |= static_cast<unsigned>(static_cast<unsigned char>(bytes[index + 1])) << 8U;
            out.push_back(kB64[(triple >> 18U) & 63U]);
            out.push_back(kB64[(triple >> 12U) & 63U]);
            out.push_back(left == 2 ? kB64[(triple >> 6U) & 63U] : '=');
            out.push_back('=');
        }
        return out;
    }

    // GitHub wraps base64 content at 60 columns; whitespace is skipped.
    [[nodiscard]] bool base64_decode(std::string_view text, std::string& out) {
        out.clear();
        unsigned acc = 0;
        int bits = 0;
        bool padded = false;
        for (const char chr : text) {
            if (chr == '\n' || chr == '\r' || chr == ' ')
                continue;
            if (chr == '=') {
                padded = true;
                continue;
            }
            const std::size_t value = kB64.find(chr);
            if (value == std::string_view::npos || padded)
                return false;
            acc = (acc << 6U) | static_cast<unsigned>(value);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(static_cast<char>((acc >> static_cast<unsigned>(bits)) & 0xFFU));
            }
        }
        return true;
    }

    [[nodiscard]] std::string json_text(const JVal* value) {
        if (value == nullptr || (value->kind != JKind::String && value->kind != JKind::Number))
            return {};
        return value->text;
    }

    [[nodiscard]] bool loopback_http(std::string_view base) {
        for (const std::string_view host :
             {"http://127.0.0.1:", "http://127.0.0.1/", "http://localhost:", "http://localhost/",
              "http://[::1]:", "http://[::1]/"}) {
            if (base.starts_with(host))
                return true;
        }
        return false;
    }

    struct GitHubApi {
        std::string base;     // https://api.github.com (AURA_GITHUB_API)
        fs::path dir;         // private 0700 scratch directory
        fs::path header_file; // Authorization + Accept headers, 0600
        unsigned serial = 0;
        GitHubApi() = default;
        GitHubApi(const GitHubApi&) = delete;
        GitHubApi& operator=(const GitHubApi&) = delete;
        GitHubApi(GitHubApi&&) = delete;
        GitHubApi& operator=(GitHubApi&&) = delete;
        ~GitHubApi() {
            if (!dir.empty()) {
                std::error_code err_code;
                fs::remove_all(dir, err_code);
            }
        }
    };

    struct ApiReply {
        int code = 0;
        std::string body;
        JVal json;
    };

    [[nodiscard]] bool api_open(GitHubApi& api, std::string_view token, std::string& error) {
        const char* base = std::getenv("AURA_GITHUB_API");
        api.base = base != nullptr && *base != '\0' ? std::string(base) : "https://api.github.com";
        while (!api.base.empty() && api.base.back() == '/')
            api.base.pop_back();
        if (!api.base.starts_with("https://") && !loopback_http(api.base)) {
            error = "error: AURA_GITHUB_API must be an https:// URL (http:// only on loopback)";
            return false;
        }
        if (!aura::pkg::guard::make_private_dir(api.dir, error))
            return false;
        api.header_file = api.dir / "headers";
        std::string headers = "Authorization: Bearer ";
        headers += token;
        headers += "\nAccept: application/vnd.github+json\nX-GitHub-Api-Version: "
                   "2022-11-28\nUser-Agent: aura-publish\n";
        const bool written = aura::pkg::guard::write_private_file(api.header_file, headers, error);
        std::fill(headers.begin(), headers.end(), '\0');
        return written;
    }

    // One REST call. `body` is a JSON document or empty. Errors never carry
    // the token: curl only sees it through the 0600 header file.
    [[nodiscard]] bool api_call(GitHubApi& api, std::string_view method, const std::string& path,
                                const std::string& body, ApiReply& reply, std::string& error) {
        ++api.serial;
        const fs::path out_path = api.dir / std::format("reply-{}", api.serial);
        std::vector<std::string> args{"--silent",
                                      "--show-error",
                                      "--proto",
                                      api.base.starts_with("https://") ? "=https" : "=http",
                                      "--connect-timeout",
                                      "10",
                                      "--max-time",
                                      "60",
                                      "--max-filesize",
                                      "8388608",
                                      "-X",
                                      std::string(method),
                                      "-H",
                                      "@" + api.header_file.string(),
                                      "--output",
                                      out_path.string(),
                                      "-w",
                                      "%{http_code}"};
        if (!body.empty()) {
            const fs::path body_path = api.dir / std::format("body-{}", api.serial);
            if (!aura::pkg::guard::write_private_file(body_path, body, error))
                return false;
            args.insert(args.end(), {"-H", "Content-Type: application/json", "--data-binary",
                                     "@" + body_path.string()});
        }
        args.push_back(api.base + path);
        std::string code;
        std::string detail;
        const auto status =
            aura::pkg::guard::run_tool(aura::pkg::guard::Tool::Curl, args, &code, detail);
        if (status == aura::pkg::guard::RunStatus::Missing) {
            error = detail;
            return false;
        }
        if (status != aura::pkg::guard::RunStatus::Ok) {
            error =
                std::format("error: cannot reach the GitHub API at {} (network failure)", api.base);
            return false;
        }
        code = aura::pkg::trim_copy(code);
        reply = ApiReply{};
        const auto [ptr, ec] =
            std::from_chars(std::to_address(code.begin()), std::to_address(code.end()), reply.code);
        if (ec != std::errc{} || reply.code == 0) {
            error =
                std::format("error: cannot reach the GitHub API at {} (network failure)", api.base);
            return false;
        }
        std::error_code exists_ec;
        if (fs::is_regular_file(out_path, exists_ec) &&
            !aura::pkg::read_binary(out_path, reply.body, error))
            return false;
        std::string parse_error;
        if (!reply.body.empty() && !parse_document(reply.body, reply.json, parse_error))
            reply.json = JVal{};
        return true;
    }

    // "<what> failed (HTTP <code>): <GitHub message>" without echoing input.
    [[nodiscard]] std::string api_failure(std::string_view what, const ApiReply& reply) {
        std::string message = json_text(find_field(reply.json, "message"));
        if (message.size() > ::aura::scale::kTwoHundred)
            message.resize(::aura::scale::kTwoHundred);
        std::string_view kind = "request rejected";
        if (reply.code == 401)
            kind = "credentials are invalid";
        else if (reply.code == 403 || reply.code == 404)
            kind = "permission denied";
        return message.empty()
                   ? std::format("error: {}: {} (HTTP {})", what, kind, reply.code)
                   : std::format("error: {}: {} (HTTP {}: {})", what, kind, reply.code, message);
    }

    [[nodiscard]] std::string
    json_object(std::initializer_list<std::pair<std::string_view, std::string_view>> fields) {
        std::string out = "{";
        bool first = true;
        for (const auto& [key, value] : fields) {
            if (!first)
                out.push_back(',');
            first = false;
            append_json_string(out, key);
            out.push_back(':');
            append_json_string(out, value);
        }
        out.push_back('}');
        return out;
    }

    [[nodiscard]] std::string upstream_repo() {
        const char* repo = std::getenv("AURA_PKG_INDEX_REPO");
        if (repo != nullptr && *repo != '\0')
            return repo;
        constexpr std::string_view kGitHub = "https://github.com/";
        std::string_view url = kDefaultIndexUrl;
        url.remove_prefix(kGitHub.size());
        return std::string(url);
    }

    [[nodiscard]] bool repo_name_ok(std::string_view repo) {
        const std::size_t slash = repo.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= repo.size() ||
            repo.find('/', slash + 1) != std::string_view::npos)
            return false;
        return std::ranges::all_of(repo, [](char chr) {
            return (chr >= 'a' && chr <= 'z') || (chr >= 'A' && chr <= 'Z') ||
                   (chr >= '0' && chr <= '9') || chr == '-' || chr == '_' || chr == '.' ||
                   chr == '/';
        });
    }

    // Read one file of the fork branch into `dest` (absent: nothing written).
    [[nodiscard]] bool fetch_content(GitHubApi& api, const std::string& fork,
                                     const std::string& rel, const std::string& branch,
                                     const fs::path& dest, std::string& blob_sha,
                                     std::string& error) {
        blob_sha.clear();
        ApiReply reply;
        if (!api_call(api, "GET", std::format("/repos/{}/contents/{}?ref={}", fork, rel, branch),
                      "", reply, error))
            return false;
        if (reply.code == 404)
            return true;
        if (reply.code != ::aura::scale::kTwoHundred) {
            error = api_failure(std::format("cannot read {} on {}", rel, fork), reply);
            return false;
        }
        std::string bytes;
        if (!base64_decode(json_text(find_field(reply.json, "content")), bytes)) {
            error = std::format("error: cannot decode {} from {}", rel, fork);
            return false;
        }
        blob_sha = json_text(find_field(reply.json, "sha"));
        std::error_code err_code;
        fs::create_directories(dest.parent_path(), err_code);
        return write_atomic(dest, bytes, error);
    }

} // namespace

bool publisher_token(std::string& token, std::string& source) {
    token.clear();
    source.clear();
    if (const char* env = std::getenv("GITHUB_TOKEN"); env != nullptr && *env != '\0') {
        token = aura::pkg::trim_copy(env);
        source = "GITHUB_TOKEN";
        return !token.empty();
    }
    std::string output;
    std::string ignored;
    if (aura::pkg::guard::run_tool(aura::pkg::guard::Tool::Gh, {"auth", "token"}, &output,
                                   ignored) != aura::pkg::guard::RunStatus::Ok)
        return false;
    token = aura::pkg::trim_copy(output);
    std::fill(output.begin(), output.end(), '\0');
    source = "gh";
    return !token.empty();
}

std::vector<std::string> publish_manual_steps(std::string_view line) {
    JVal parsed;
    std::string ignored;
    std::string name;
    std::string version;
    if (parse_document(line, parsed, ignored)) {
        name = json_text(find_field(parsed, "name"));
        version = json_text(find_field(parsed, "vers"));
    }
    std::string rel;
    if (!index_relpath(name, rel))
        rel = "<sparse path of the package>";
    const std::string repo = upstream_repo();
    return {
        std::format("fork https://github.com/{} and clone the fork", repo),
        std::format("on a new branch publish/{}-{}, run: aura publish --index <fork checkout>",
                    name, version),
        std::format("commit {} and push the branch to the fork", rel),
        std::format("open a pull request against {} with the line above as the body", repo),
    };
}

bool publish_pull_request(const fs::path& project, std::string_view signature,
                          std::string_view token, std::string& line, PublishPr& result,
                          std::string& error) {
    result = PublishPr{};
    if (!publish_index_line(project, {}, false, signature, line, error))
        return false;
    JVal parsed;
    if (!parse_document(line, parsed, error))
        return false;
    const std::string name = json_text(find_field(parsed, "name"));
    const std::string version = json_text(find_field(parsed, "vers"));
    const std::string tree = json_text(find_field(parsed, "tree"));
    const std::string commit = json_text(find_field(parsed, "commit"));
    std::string rel;
    if (!index_relpath(name, rel)) {
        error = std::format("error: package name \"{}\" is not valid", name);
        return false;
    }
    const std::string upstream = upstream_repo();
    if (!repo_name_ok(upstream)) {
        error = "error: AURA_PKG_INDEX_REPO must be <owner>/<repo>";
        return false;
    }
    GitHubApi api;
    if (!api_open(api, token, error))
        return false;
    ApiReply reply;

    if (!api_call(api, "GET", "/user", "", reply, error))
        return false;
    if (reply.code != ::aura::scale::kTwoHundred) {
        error = api_failure("GitHub rejected the publisher credentials", reply);
        return false;
    }
    const std::string login = json_text(find_field(reply.json, "login"));
    if (login.empty() || !repo_name_ok(login + "/x")) {
        error = "error: GitHub did not return the publisher login";
        return false;
    }

    if (!api_call(api, "GET", "/repos/" + upstream, "", reply, error))
        return false;
    if (reply.code != ::aura::scale::kTwoHundred) {
        error = api_failure(std::format("cannot read {}", upstream), reply);
        return false;
    }
    std::string base = json_text(find_field(reply.json, "default_branch"));
    if (base.empty())
        base = "main";

    // Fork (GitHub returns the existing fork when there is one).
    if (!api_call(api, "POST", std::format("/repos/{}/forks", upstream),
                  R"({"default_branch_only":true})", reply, error))
        return false;
    if (reply.code != 202 && reply.code != ::aura::scale::kTwoHundred) {
        error = api_failure(std::format("cannot fork {}", upstream), reply);
        return false;
    }
    std::string fork = json_text(find_field(reply.json, "full_name"));
    if (fork.empty() || !repo_name_ok(fork))
        fork = login + "/" + upstream.substr(upstream.find('/') + 1);
    result.fork = fork;
    // Keep the fork's base branch level with the index; a fork that cannot
    // fast-forward still gets a branch from its own base.
    if (!api_call(api, "POST", std::format("/repos/{}/merge-upstream", fork),
                  json_object({{"branch", base}}), reply, error))
        return false;

    // A new fork may take a few seconds to appear.
    std::string base_sha;
    for (int attempt = 0; attempt < ::aura::scale::kThirty; ++attempt) {
        if (!api_call(api, "GET", std::format("/repos/{}/git/ref/heads/{}", fork, base), "", reply,
                      error))
            return false;
        if (reply.code == ::aura::scale::kTwoHundred) {
            const JVal* object = find_field(reply.json, "object");
            if (object != nullptr)
                base_sha = json_text(find_field(*object, "sha"));
            break;
        }
        if (reply.code != 404 && reply.code != 409) {
            error = api_failure(std::format("cannot read {} on {}", base, fork), reply);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    if (base_sha.empty()) {
        error = std::format("error: fork {} is not ready yet; run aura publish again", fork);
        return false;
    }

    const std::string branch = std::format("publish/{}-{}", name, version);
    result.branch = branch;
    if (!api_call(api, "GET", std::format("/repos/{}/git/ref/heads/{}", fork, branch), "", reply,
                  error))
        return false;
    if (reply.code == 404) {
        if (!api_call(api, "POST", std::format("/repos/{}/git/refs", fork),
                      json_object({{"ref", "refs/heads/" + branch}, {"sha", base_sha}}), reply,
                      error))
            return false;
        if (reply.code != 201) {
            error = api_failure(std::format("cannot create branch {} on {}", branch, fork), reply);
            return false;
        }
    } else if (reply.code != ::aura::scale::kTwoHundred) {
        error = api_failure(std::format("cannot read branch {} on {}", branch, fork), reply);
        return false;
    }

    // Same rules as `aura publish --index`: the fork's files go into a
    // scratch index, publish_index_line appends (or finds the same line,
    // or rejects a different body for this version).
    const fs::path scratch = api.dir / "index";
    std::string config_sha;
    std::string blob_sha;
    if (!fetch_content(api, fork, "config.json", branch, scratch / "config.json", config_sha,
                       error) ||
        !fetch_content(api, fork, rel, branch, scratch / rel, blob_sha, error))
        return false;
    std::string before;
    std::error_code exists_ec;
    if (fs::is_regular_file(scratch / rel, exists_ec) &&
        !aura::pkg::read_binary(scratch / rel, before, error))
        return false;
    std::string written_line;
    if (!publish_index_line(project, scratch, true, signature, written_line, error))
        return false;
    std::string after;
    if (!aura::pkg::read_binary(scratch / rel, after, error))
        return false;
    bool changed = false;
    if (after != before) {
        std::string put = "{";
        append_json_string(put, "message");
        put.push_back(':');
        append_json_string(put, std::format("publish {} {}", name, version));
        put += ",\"content\":";
        append_json_string(put, base64_encode(after));
        put += ",\"branch\":";
        append_json_string(put, branch);
        if (!blob_sha.empty()) {
            put += ",\"sha\":";
            append_json_string(put, blob_sha);
        }
        put.push_back('}');
        if (!api_call(api, "PUT", std::format("/repos/{}/contents/{}", fork, rel), put, reply,
                      error))
            return false;
        if (reply.code != ::aura::scale::kTwoHundred && reply.code != 201) {
            error = api_failure(std::format("cannot write {} on {}", rel, fork), reply);
            return false;
        }
        changed = true;
    }

    const std::string owner = fork.substr(0, fork.find('/'));
    if (!api_call(api, "GET",
                  std::format("/repos/{}/pulls?state=open&head={}:{}", upstream, owner, branch), "",
                  reply, error))
        return false;
    if (reply.code != ::aura::scale::kTwoHundred) {
        error = api_failure(std::format("cannot list pull requests on {}", upstream), reply);
        return false;
    }
    if (reply.json.kind == JKind::Array && !reply.json.elements.empty()) {
        result.url = json_text(find_field(reply.json.elements.front(), "html_url"));
        result.number = json_text(find_field(reply.json.elements.front(), "number"));
        result.state = changed ? "updated" : "unchanged";
        return true;
    }
    std::string pr_body = std::format("Publish `{}` {}.\n\n- tree: `{}`\n- commit: `{}`\n\nIndex "
                                      "line (`{}`):\n\n```json\n{}\n```\n\nOpened by `aura "
                                      "publish`; the index CI checks the line.\n",
                                      name, version, tree, commit, rel, line);
    std::string post = json_object({{"title", std::format("{} {}", name, version)},
                                    {"head", std::format("{}:{}", owner, branch)},
                                    {"base", base},
                                    {"body", pr_body}});
    if (!api_call(api, "POST", std::format("/repos/{}/pulls", upstream), post, reply, error))
        return false;
    if (reply.code != 201) {
        error = api_failure(std::format("cannot open a pull request on {}", upstream), reply);
        return false;
    }
    result.url = json_text(find_field(reply.json, "html_url"));
    result.number = json_text(find_field(reply.json, "number"));
    result.state = "created";
    return true;
}

bool package_index_root(fs::path& root, bool& present, std::string& error) {
    present = false;
    root.clear();
    Source source;
    if (!resolve_source(source, error))
        return false;
    if (!source.remote) {
        root = source.local;
        present = true;
        return true;
    }
    if (!cache_dir_for(source, root, error))
        return false;
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(root / "config.json", ec);
    present = !ec && !fs::is_symlink(st) && fs::is_regular_file(st);
    return true;
}

bool apply_index_official_names(const fs::path& root, std::string& error) {
    return apply_official_from(root, error);
}

// Lives with the index client, not in package_manifest.cpp. Test binaries
// link that file for parse_manifest and must not also link this client.
ManifestCheck check_project_manifest(const fs::path& path) {
    fs::path index_root;
    bool index_present = false;
    std::string index_error;
    if (!package_index_root(index_root, index_present, index_error)) {
        std::println(std::cerr, "{}", index_error);
        return ManifestCheck::Fail;
    }
    if (index_present && !apply_index_official_names(index_root, index_error)) {
        std::println(std::cerr, "{}", index_error);
        return ManifestCheck::Fail;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::println(std::cerr, "{}:1: cannot read aura.toml", path.string());
        return ManifestCheck::Fail;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const ManifestResult result = parse_manifest(text);
    if (!result.ok()) {
        for (const ManifestError& err : result.errors())
            std::println(std::cerr, "{}:{}: {}", path.string(), err.line, err.message);
        return ManifestCheck::Fail;
    }
    const char* dump = std::getenv("AURA_MANIFEST_DUMP");
    if (dump != nullptr && std::string_view(dump) == "1") {
        std::print("{}", format_manifest(result.manifest()));
        return ManifestCheck::Dump;
    }
    return ManifestCheck::Ok;
}

bool sync_package_index(std::span<const std::string> packages, bool accept_keys, bool fetch_config,
                        IndexUpdate& report, std::string& error) {
    return sync_index(packages, accept_keys, fetch_config, report, error);
}

int run_index_command(int argc, char** argv) {
    bool json = false;
    bool accept_keys = false;
    bool saw_update = false;
    for (int index = 2; index < argc; ++index) {
        const std::string_view arg(argv[index]);
        if (arg == "update" && !saw_update) {
            saw_update = true;
        } else if (arg == "--json") {
            json = true;
        } else if (arg == "--accept-keys") {
            accept_keys = true;
        } else if (arg == "--offline") {
            ::setenv("AURA_PKG_OFFLINE", "1", 1);
        } else {
            std::println(std::cerr,
                         "usage: aura index update [--json] [--accept-keys] [--offline]");
            return 2;
        }
    }
    if (!saw_update) {
        std::println(std::cerr, "usage: aura index update [--json] [--accept-keys] [--offline]");
        return 2;
    }
    IndexUpdate report;
    std::string error;
    if (!sync_package_index({}, accept_keys, true, report, error)) {
        std::println(std::cerr, "{}", error);
        return 1;
    }
    if (json) {
        std::string out = "{\"command\":";
        append_json_string(out, "index update");
        out += ",\"ok\":true,\"source\":";
        append_json_string(out, report.source);
        out += ",\"cache\":";
        append_json_string(out, report.cache);
        out += ",\"files\":[";
        for (std::size_t index = 0; index < report.files.size(); ++index) {
            if (index != 0)
                out.push_back(',');
            out += "{\"path\":";
            append_json_string(out, report.files[index].path);
            out += ",\"status\":";
            append_json_string(out, report.files[index].status);
            out.push_back('}');
        }
        out += "]}";
        std::println("{}", out);
        return 0;
    }
    std::println("index {}", report.source);
    for (const IndexFileState& file : report.files)
        std::println("{} {}", file.status, file.path);
    return 0;
}

} // namespace aura::cli
