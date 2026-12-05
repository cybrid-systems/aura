// package_manifest.cpp — aura.toml package manifest (#5694).
//
// TOML subset: comments, blank lines, bare keys, [table] headers, double-quoted
// strings (\\ \" \n \t), bools, integers, string arrays, and one-line inline
// tables. No dotted keys, [[array of tables]], quoted keys, dates, or floats.
// The first error stops the parse.

#include "cli/package_manifest.hh"

#include "cli/package_index.hh"
#include "compiler/package_fetch_guard.hh"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aura::cli {
namespace {

    // Closed list. Used only when the index config has no `packages` field.
    // aura-index is a repository, not a package, so it stays off this list.
    constexpr std::string_view kOfficialPackages[] = {
        "aura-pg",        "aura-kafka", "aura-onnx", "aura-tls",
        "aura-evo-algos", "aura-kir",   "aura-git",  "aura-mcp",
    };

    std::vector<std::string> g_index_official;
    bool g_have_index_official = false;
    bool g_warned_official = false;

    bool official_package(std::string_view name) {
        if (g_have_index_official) {
            for (const std::string& item : g_index_official) {
                if (item == name)
                    return true;
            }
            return false;
        }
        for (const std::string_view item : kOfficialPackages) {
            if (item == name)
                return true;
        }
        return false;
    }

    bool package_charset(std::string_view name) {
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

    std::string package_name_error(std::string_view name, bool& official) {
        official = false;
        if (!package_charset(name)) {
            return std::format("package name \"{}\" must be lowercase letters, digits, and hyphens",
                               name);
        }
        if (name == "aura")
            return "name \"aura\" is reserved";
        if (name.starts_with("aura-")) {
            if (!official_package(name))
                return std::format("name \"{}\" is reserved for an official package", name);
            official = true;
        }
        return {};
    }

    bool key_char(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    }

    bool parse_components(std::string_view rest, SemVer& ver, int min_count, int max_count) {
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
            if (count >= 3)
                return false;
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

    bool parse_constraint(std::string_view text, VersionConstraint& out) {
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

    bool good_git_url(std::string_view url, std::string& error) {
        if (url.empty()) {
            error = "git url must be non-empty";
            return false;
        }
        if (url.front() == '-') {
            error = "git url must not start with '-'";
            return false;
        }
        if (url.find('#') != std::string_view::npos) {
            error = "git url must not contain '#'";
            return false;
        }
        if (url.find_first_of(" \t\r\n") != std::string_view::npos) {
            error = "git url must not contain whitespace";
            return false;
        }
        if (!url.starts_with("git@") && url.find("://") == std::string_view::npos) {
            error = "git url must contain :// or start with git@";
            return false;
        }
        // Issue #5816: same protocol allow-list as fetch time.
        std::string reason;
        if (!aura::pkg::guard::remote_allowed(url, reason)) {
            constexpr std::string_view kPrefix = "error: ";
            error = reason.starts_with(kPrefix) ? reason.substr(kPrefix.size()) : reason;
            return false;
        }
        return true;
    }

    std::string join_comma(const std::vector<std::string>& items) {
        std::string out;
        for (std::size_t index = 0; index < items.size(); ++index) {
            if (index != 0)
                out += ',';
            out += items[index];
        }
        return out;
    }

    enum class Table { None, Dependencies, AllowNative, Package, Native };

    struct DepFields {
        bool has_git = false;
        bool has_path = false;
        bool has_version = false;
        std::string git;
        std::string path;
        std::string version_text;
        VersionConstraint version;
    };

    class Parser {
    public:
        explicit Parser(std::string_view input)
            : text(input) {}

        ManifestResult parse() {
            while (!has_error && at < text.size()) {
                skip_ws(true);
                if (at >= text.size() || has_error)
                    break;
                if (text[at] == '[') {
                    parse_table_header();
                    continue;
                }
                std::string key;
                const int key_line = line;
                if (!parse_key(key) || !expect_eq())
                    break;
                skip_ws(true);
                parse_assignment(std::move(key), key_line);
                if (has_error)
                    break;
                end_statement();
            }
            if (!has_error)
                finish_table();
            ManifestResult result;
            result.manifest() = std::move(manifest);
            if (has_error)
                result.errors().push_back(std::move(error));
            return result;
        }

    private:
        std::string_view text;
        std::size_t at = 0;
        int line = 1;
        Manifest manifest;
        bool has_error = false;
        ManifestError error;
        Table table = Table::None;
        int table_line = 1;
        bool saw_dependencies = false;
        bool saw_allow = false;
        bool saw_package = false;
        bool saw_native = false;
        bool saw_package_name = false;
        bool saw_package_version = false;
        bool saw_native_abi = false;
        std::vector<std::string> seen_top;
        std::vector<std::string> seen_dep;
        std::vector<std::string> seen_allow;
        std::vector<std::string> seen_package;
        std::vector<std::string> seen_native;

        void fail_at(int at_line, std::string message) {
            if (has_error)
                return;
            has_error = true;
            error.line = at_line;
            error.message = std::move(message);
        }

        void fail(std::string message) { fail_at(line, std::move(message)); }

        void skip_ws(bool newlines) {
            while (at < text.size()) {
                const char c = text[at];
                if (c == ' ' || c == '\t' || c == '\r') {
                    ++at;
                    continue;
                }
                if (c == '\n') {
                    if (!newlines)
                        break;
                    ++at;
                    ++line;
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

        bool consume(char want) {
            if (at < text.size() && text[at] == want) {
                ++at;
                return true;
            }
            return false;
        }

        void end_statement() {
            skip_ws(false);
            if (has_error)
                return;
            if (at >= text.size())
                return;
            if (text[at] == '\n') {
                ++at;
                ++line;
                return;
            }
            fail("trailing characters");
        }

        bool parse_key(std::string& key) {
            if (at < text.size() && text[at] == '"') {
                fail("quoted keys are not supported");
                return false;
            }
            const std::size_t begin = at;
            while (at < text.size() && key_char(text[at]))
                ++at;
            if (begin == at) {
                fail("expected a key");
                return false;
            }
            if (at < text.size() && text[at] == '.') {
                fail("dotted keys are not supported");
                return false;
            }
            key.assign(text.substr(begin, at - begin));
            return true;
        }

        bool expect_eq() {
            skip_ws(false);
            if (at >= text.size() || text[at] != '=') {
                fail("expected '='");
                return false;
            }
            ++at;
            return true;
        }

        bool take_key(std::vector<std::string>& seen, const std::string& key) {
            for (const std::string& item : seen) {
                if (item == key) {
                    fail(std::format("duplicate key \"{}\"", key));
                    return false;
                }
            }
            seen.push_back(key);
            return true;
        }

        bool parse_string(std::string& out) {
            out.clear();
            if (at >= text.size() || text[at] != '"') {
                fail("expected a string");
                return false;
            }
            ++at;
            while (at < text.size()) {
                const char c = text[at];
                if (c == '"') {
                    ++at;
                    return true;
                }
                if (c == '\n' || c == '\r') {
                    fail("unterminated string");
                    return false;
                }
                if (c == '\\') {
                    if (at + 1 >= text.size()) {
                        fail("unterminated string");
                        return false;
                    }
                    const char escaped = text[at + 1];
                    if (escaped == '\\' || escaped == '"')
                        out.push_back(escaped);
                    else if (escaped == 'n')
                        out.push_back('\n');
                    else if (escaped == 't')
                        out.push_back('\t');
                    else {
                        fail("unknown string escape");
                        return false;
                    }
                    at += 2;
                    continue;
                }
                out.push_back(c);
                ++at;
            }
            fail("unterminated string");
            return false;
        }

        bool parse_int_token(int& out) {
            if (at >= text.size() || text[at] < '0' || text[at] > '9')
                return false;
            if (text[at] == '0' && at + 1 < text.size() && text[at + 1] >= '0' &&
                text[at + 1] <= '9')
                return false;
            int value = 0;
            while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
                const int digit = static_cast<int>(text[at] - '0');
                if (value > (std::numeric_limits<int>::max() - digit) / 10)
                    return false;
                value = value * 10 + digit;
                ++at;
            }
            if (at < text.size() && text[at] == '.')
                return false;
            out = value;
            return true;
        }

        bool parse_bool_token(bool& out) {
            const auto word = [&](std::string_view spelling) {
                if (!text.substr(at).starts_with(spelling))
                    return false;
                const std::size_t next = at + spelling.size();
                if (next < text.size() && key_char(text[next]))
                    return false;
                at = next;
                return true;
            };
            if (word("true")) {
                out = true;
                return true;
            }
            if (word("false")) {
                out = false;
                return true;
            }
            return false;
        }

        bool parse_string_array(std::vector<std::string>& out, std::string_view what) {
            if (at >= text.size() || text[at] != '[') {
                fail(std::format("{} must be an array of strings", what));
                return false;
            }
            ++at;
            while (!has_error) {
                skip_ws(true);
                if (consume(']'))
                    return true;
                if (at >= text.size()) {
                    fail("unterminated array");
                    return false;
                }
                std::string item;
                if (!parse_string(item))
                    return false;
                out.push_back(std::move(item));
                skip_ws(true);
                if (consume(','))
                    continue;
                if (consume(']'))
                    return true;
                fail("expected ',' or ']'");
                return false;
            }
            return false;
        }

        void finish_table() {
            if (has_error)
                return;
            if (table == Table::Package) {
                if (!saw_package_name)
                    fail_at(table_line, "package needs a name");
                else if (!saw_package_version)
                    fail_at(table_line, "package needs a version");
            } else if (table == Table::Native) {
                if (!saw_native_abi)
                    fail_at(table_line, "native needs an integer abi");
            }
        }

        void parse_table_header() {
            const int header_line = line;
            ++at;
            skip_ws(false);
            if (consume('[')) {
                fail("array of tables is not supported");
                return;
            }
            std::string name;
            if (!parse_key(name))
                return;
            skip_ws(false);
            if (!consume(']')) {
                fail("expected ']'");
                return;
            }
            finish_table();
            if (has_error)
                return;
            Table next = Table::None;
            bool* seen_flag = nullptr;
            if (name == "dependencies") {
                next = Table::Dependencies;
                seen_flag = &saw_dependencies;
            } else if (name == "allow-native") {
                next = Table::AllowNative;
                seen_flag = &saw_allow;
            } else if (name == "package") {
                next = Table::Package;
                seen_flag = &saw_package;
            } else if (name == "native") {
                next = Table::Native;
                seen_flag = &saw_native;
            } else {
                fail(std::format("unknown table \"{}\"", name));
                return;
            }
            if (seen_flag == nullptr || *seen_flag) {
                fail(std::format("duplicate table \"{}\"", name));
                return;
            }
            *seen_flag = true;
            table = next;
            table_line = header_line;
            saw_package_name = false;
            saw_package_version = false;
            saw_native_abi = false;
            seen_package.clear();
            seen_native.clear();
            if (table == Table::Package) {
                manifest.has_package = true;
                manifest.package.line = header_line;
            } else if (table == Table::Native) {
                manifest.has_native = true;
                manifest.native.present = true;
                manifest.native.line = header_line;
            }
            end_statement();
        }

        void parse_assignment(std::string key, int key_line) {
            if (has_error)
                return;
            if (at >= text.size()) {
                fail("expected a value");
                return;
            }
            switch (table) {
                case Table::None:
                    parse_top(std::move(key));
                    break;
                case Table::Dependencies:
                    parse_dependency(std::move(key), key_line);
                    break;
                case Table::AllowNative:
                    parse_allow(std::move(key));
                    break;
                case Table::Package:
                    parse_package_key(std::move(key));
                    break;
                case Table::Native:
                    parse_native_key(std::move(key));
                    break;
            }
        }

        void parse_top(std::string key) {
            if (key != "name" && key != "entry" && key != "preset" && key != "out") {
                fail(std::format("unknown field \"{}\"", key));
                return;
            }
            if (!take_key(seen_top, key))
                return;
            std::string value;
            if (!parse_string(value))
                return;
            if (key == "name")
                manifest.name = std::move(value);
            else if (key == "entry")
                manifest.entry = std::move(value);
            else if (key == "preset")
                manifest.preset = std::move(value);
            else
                manifest.out = std::move(value);
        }

        bool parse_dep_table(DepFields& fields) {
            if (!consume('{')) {
                fail("expected a dependency table");
                return false;
            }
            while (!has_error) {
                skip_ws(false);
                if (at < text.size() && text[at] == '\n') {
                    fail("inline table must be one line");
                    return false;
                }
                if (consume('}'))
                    return true;
                if (at >= text.size()) {
                    fail("unterminated inline table");
                    return false;
                }
                std::string key;
                if (!parse_key(key) || !expect_eq())
                    return false;
                skip_ws(false);
                if (at < text.size() && text[at] == '\n') {
                    fail("inline table must be one line");
                    return false;
                }
                if (key != "git" && key != "path" && key != "version") {
                    fail(std::format("unknown field \"{}\"", key));
                    return false;
                }
                std::string value;
                if (!parse_string(value))
                    return false;
                if (key == "git") {
                    if (fields.has_git) {
                        fail("duplicate key \"git\"");
                        return false;
                    }
                    std::string url_error;
                    if (!good_git_url(value, url_error)) {
                        fail(std::move(url_error));
                        return false;
                    }
                    fields.has_git = true;
                    fields.git = std::move(value);
                } else if (key == "path") {
                    if (fields.has_path) {
                        fail("duplicate key \"path\"");
                        return false;
                    }
                    if (value.empty()) {
                        fail("path must be non-empty");
                        return false;
                    }
                    fields.has_path = true;
                    fields.path = std::move(value);
                } else {
                    if (fields.has_version) {
                        fail("duplicate key \"version\"");
                        return false;
                    }
                    if (!parse_constraint(value, fields.version)) {
                        fail("version constraint needs ^, ~, =, or >=");
                        return false;
                    }
                    fields.has_version = true;
                    fields.version_text = std::move(value);
                }
                skip_ws(false);
                if (consume(','))
                    continue;
                if (consume('}'))
                    return true;
                if (at < text.size() && text[at] == '\n') {
                    fail("inline table must be one line");
                    return false;
                }
                fail("expected ',' or '}'");
                return false;
            }
            return false;
        }

        void parse_dependency(std::string name, int key_line) {
            if (name == "aura") {
                if (at >= text.size() || text[at] != '"') {
                    fail("name \"aura\" is reserved");
                    return;
                }
                if (!take_key(seen_dep, name))
                    return;
                std::string value;
                if (!parse_string(value))
                    return;
                if (value.empty()) {
                    fail("aura pin must be a non-empty string");
                    return;
                }
                manifest.aura_pin = std::move(value);
                return;
            }
            bool official = false;
            std::string name_error = package_name_error(name, official);
            if (!name_error.empty()) {
                fail(std::move(name_error));
                return;
            }
            if (!take_key(seen_dep, name))
                return;
            if (at >= text.size() || text[at] != '{') {
                fail(std::format("dependency \"{}\" needs a table; aura is the only string pin",
                                 name));
                return;
            }
            DepFields fields;
            if (!parse_dep_table(fields))
                return;
            Dependency dep;
            dep.name = std::move(name);
            dep.official = official;
            dep.line = key_line;
            if (fields.has_path && fields.has_git) {
                fail(std::format("dependency \"{}\" mixes path and git", dep.name));
                return;
            }
            if (fields.has_path && fields.has_version) {
                fail(std::format("dependency \"{}\" path cannot carry a version", dep.name));
                return;
            }
            if (fields.has_path) {
                dep.kind = DepKind::Path;
                dep.path = std::move(fields.path);
            } else if (fields.has_git) {
                if (!fields.has_version) {
                    fail(std::format("dependency \"{}\" git needs a version", dep.name));
                    return;
                }
                dep.kind = DepKind::Git;
                dep.git = std::move(fields.git);
                dep.version_text = std::move(fields.version_text);
                dep.version = fields.version;
                dep.has_version = true;
            } else if (fields.has_version) {
                dep.kind = DepKind::Index;
                dep.version_text = std::move(fields.version_text);
                dep.version = fields.version;
                dep.has_version = true;
            } else {
                fail(std::format("dependency \"{}\" needs git, path, or version", dep.name));
                return;
            }
            manifest.deps.push_back(std::move(dep));
        }

        void parse_allow(std::string name) {
            bool official = false;
            std::string name_error = package_name_error(name, official);
            if (!name_error.empty()) {
                fail(std::move(name_error));
                return;
            }
            if (!take_key(seen_allow, name))
                return;
            bool value = false;
            if (!parse_bool_token(value)) {
                fail("allow-native value must be true or false");
                return;
            }
            manifest.allow_native.emplace_back(std::move(name), value);
            (void)official;
        }

        void parse_package_key(std::string key) {
            if (!take_key(seen_package, key))
                return;
            if (key == "name") {
                std::string value;
                if (!parse_string(value))
                    return;
                bool official = false;
                std::string name_error = package_name_error(value, official);
                if (!name_error.empty()) {
                    fail(std::move(name_error));
                    return;
                }
                manifest.package.name = std::move(value);
                manifest.package.official = official;
                saw_package_name = true;
                return;
            }
            if (key == "version") {
                std::string value;
                if (!parse_string(value))
                    return;
                SemVer ver;
                if (!parse_components(value, ver, 3, 3)) {
                    fail("package version needs exact X.Y.Z");
                    return;
                }
                manifest.package.version = std::move(value);
                saw_package_version = true;
                return;
            }
            if (key == "aura") {
                std::string value;
                if (!parse_string(value))
                    return;
                if (!parse_constraint(value, manifest.package.aura)) {
                    fail("version constraint needs ^, ~, =, or >=");
                    return;
                }
                manifest.package.aura_text = std::move(value);
                manifest.package.has_aura = true;
                return;
            }
            if (key == "license") {
                std::string value;
                if (!parse_string(value))
                    return;
                manifest.package.license = std::move(value);
                manifest.package.has_license = true;
                return;
            }
            if (key == "capabilities") {
                if (!parse_string_array(manifest.package.capabilities, "package capabilities"))
                    return;
                manifest.package.has_capabilities = true;
                return;
            }
            if (key == "exports") {
                if (!parse_string_array(manifest.package.exports, "package exports"))
                    return;
                manifest.package.has_exports = true;
                return;
            }
            fail(std::format("unknown field \"{}\"", key));
        }

        void parse_native_key(std::string key) {
            if (!take_key(seen_native, key))
                return;
            if (key == "abi") {
                int abi = 0;
                if (!parse_int_token(abi)) {
                    fail("native abi must be an integer");
                    return;
                }
                if (abi < 1) {
                    fail("native abi must be an integer >= 1");
                    return;
                }
                manifest.native.abi = abi;
                saw_native_abi = true;
                return;
            }
            if (key == "targets") {
                if (!parse_string_array(manifest.native.targets, "native targets"))
                    return;
                manifest.native.has_targets = true;
                return;
            }
            fail(std::format("unknown field \"{}\"", key));
        }
    };

} // namespace

void note_index_official_packages(std::vector<std::string> names) {
    std::vector<std::string> builtin;
    builtin.reserve(std::size(kOfficialPackages));
    for (const std::string_view item : kOfficialPackages)
        builtin.emplace_back(item);
    std::vector<std::string> index = names;
    std::sort(builtin.begin(), builtin.end());
    std::sort(index.begin(), index.end());
    g_index_official = std::move(names);
    g_have_index_official = true;
    if (g_warned_official || builtin == index)
        return;
    g_warned_official = true;
    auto join = [](const std::vector<std::string>& list) {
        std::string out;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (i != 0)
                out += ", ";
            out += list[i];
        }
        return out;
    };
    std::println(std::cerr, "warning: index official packages differ from the built-in list");
    std::println(std::cerr, "index: {}", join(index));
    std::println(std::cerr, "built-in: {}", join(builtin));
}

ManifestResult parse_manifest(std::string_view text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (const char c : text) {
        if (c != '\r')
            normalized.push_back(c);
    }
    Parser parser(normalized);
    return parser.parse();
}

std::string format_manifest(const Manifest& manifest) {
    std::string out = "ok\n";
    out += "app.name=" + manifest.name + "\n";
    out += "app.entry=" + manifest.entry + "\n";
    out += "app.preset=" + manifest.preset + "\n";
    out += "app.out=" + manifest.out + "\n";
    out += "aura=" + manifest.aura_pin + "\n";
    for (const Dependency& dep : manifest.deps) {
        out += "dep " + dep.name;
        if (dep.kind == DepKind::Git)
            out += " git=" + dep.git + " version=" + dep.version_text;
        else if (dep.kind == DepKind::Path)
            out += " path=" + dep.path;
        else
            out += " version=" + dep.version_text;
        if (dep.official)
            out += " official=1";
        out += "\n";
    }
    for (const auto& allow : manifest.allow_native)
        out += "allow " + allow.first + "=" + (allow.second ? "true" : "false") + "\n";
    if (manifest.has_package) {
        const PackageId& package = manifest.package;
        out += "package.name=" + package.name + "\n";
        out += "package.version=" + package.version + "\n";
        if (package.has_aura)
            out += "package.aura=" + package.aura_text + "\n";
        if (package.has_license)
            out += "package.license=" + package.license + "\n";
        if (package.has_capabilities)
            out += "package.capabilities=" + join_comma(package.capabilities) + "\n";
        if (package.has_exports)
            out += "package.exports=" + join_comma(package.exports) + "\n";
    }
    if (manifest.has_native) {
        out += "native.abi=" + std::to_string(manifest.native.abi) + "\n";
        if (manifest.native.has_targets)
            out += "native.targets=" + join_comma(manifest.native.targets) + "\n";
    }
    return out;
}

ManifestCheck check_project_manifest(const std::filesystem::path& path) {
    std::filesystem::path index_root;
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

} // namespace aura::cli
