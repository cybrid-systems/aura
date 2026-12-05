// package_lint.cpp — static inference for aura pkg lint (#5815).
//
// Effects come from infer_required_effects_from_name. The one exception is a
// call-site fact: (git-jail "commit" ...) and git-commit also take network,
// because a commit hook may push (#2072). That is not a second effect table.

#include "compiler/package_lint.hh"

#include "cli/package_manifest.hh"
#include "compiler/json_escape.hh"
#include "compiler/module_search.hh"
#include "compiler/package_caps.hh"
#include "compiler/security_capabilities.h"
#include "compiler/security_side_effect.hh"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace aura::compiler::pkglint {
namespace {

    // The reader and the require loader recurse over nested forms and modules.
    // NOLINTBEGIN(misc-no-recursion)

    namespace fs = std::filesystem;

    struct SourcePoint {
        int line = 1;
        int column = 1;
    };

    struct FrameKey {
        int module = 0;
        int function = 0;
    };

    enum class NodeKind : std::uint8_t { Atom, String, List };

    class Node {
    public:
        Node(NodeKind kind, std::string text, SourcePoint point)
            : kind_(kind)
            , text_(std::move(text))
            , at_(point) {}

        [[nodiscard]] NodeKind kind() const noexcept { return kind_; }
        [[nodiscard]] const std::string& text() const noexcept { return text_; }
        [[nodiscard]] SourcePoint at() const noexcept { return at_; }
        [[nodiscard]] const std::vector<Node>& children() const noexcept { return children_; }
        void add(Node child) { children_.push_back(std::move(child)); }

    private:
        NodeKind kind_;
        std::string text_;
        SourcePoint at_;
        std::vector<Node> children_;
    };

    class Source {
    public:
        explicit Source(std::string_view text)
            : text_(text) {}

        [[nodiscard]] bool failed() const noexcept { return !error_.empty(); }
        [[nodiscard]] const std::string& error() const noexcept { return error_; }
        [[nodiscard]] SourcePoint error_at() const noexcept { return error_at_; }
        [[nodiscard]] SourcePoint at() const noexcept { return SourcePoint{line_, column_}; }
        [[nodiscard]] bool eof() const noexcept { return index_ >= text_.size(); }

        [[nodiscard]] char glyph() const noexcept { return eof() ? '\0' : text_[index_]; }

        [[nodiscard]] char peek(std::size_t ahead) const noexcept {
            const std::size_t pos = index_ + ahead;
            return pos >= text_.size() ? '\0' : text_[pos];
        }

        void bump() noexcept {
            if (eof())
                return;
            const char current = text_[index_];
            ++index_;
            if (current == '\n') {
                ++line_;
                column_ = 1;
            } else {
                ++column_;
            }
        }

        void fail(const char* message) {
            if (!error_.empty())
                return;
            error_at_ = at();
            error_ = message;
        }

    private:
        std::string_view text_;
        std::size_t index_ = 0;
        int line_ = 1;
        int column_ = 1;
        SourcePoint error_at_{};
        std::string error_;
    };

    struct ParsedFile {
        std::vector<Node> forms;
        std::string error;
        SourcePoint at;
    };

    void skip(Source& source);
    [[nodiscard]] Node parse_one(Source& source);

    void skip(Source& source) {
        while (!source.eof() && !source.failed()) {
            const char current = source.glyph();
            if (std::isspace(static_cast<unsigned char>(current)) != 0) {
                source.bump();
                continue;
            }
            if (current == ';') {
                while (!source.eof() && source.glyph() != '\n')
                    source.bump();
                continue;
            }
            if (current == '#' && source.peek(1) == '|') {
                source.bump();
                source.bump();
                int nest = 1;
                while (!source.eof() && nest > 0) {
                    if (source.glyph() == '#' && source.peek(1) == '|') {
                        source.bump();
                        source.bump();
                        ++nest;
                        continue;
                    }
                    if (source.glyph() == '|' && source.peek(1) == '#') {
                        source.bump();
                        source.bump();
                        --nest;
                        continue;
                    }
                    source.bump();
                }
                if (nest != 0)
                    source.fail("unclosed block comment");
                continue;
            }
            if (current == '#' && source.peek(1) == ';') {
                source.bump();
                source.bump();
                (void)parse_one(source);
                continue;
            }
            break;
        }
    }

    [[nodiscard]] Node parse_char(Source& source) {
        const SourcePoint point = source.at();
        source.bump();
        source.bump();
        if (source.eof()) {
            source.fail("unclosed character");
            return {NodeKind::Atom, {}, point};
        }
        std::string text = "#\\";
        const auto first = static_cast<unsigned char>(source.glyph());
        text.push_back(source.glyph());
        source.bump();
        if (std::isalpha(first) != 0) {
            while (!source.eof()) {
                const auto next = static_cast<unsigned char>(source.glyph());
                if (std::isalnum(next) == 0 && source.glyph() != '-')
                    break;
                text.push_back(source.glyph());
                source.bump();
            }
        }
        return {NodeKind::Atom, std::move(text), point};
    }

    [[nodiscard]] Node parse_string(Source& source) {
        const SourcePoint point = source.at();
        source.bump();
        std::string text;
        while (!source.eof()) {
            const char current = source.glyph();
            source.bump();
            if (current == '"')
                return {NodeKind::String, std::move(text), point};
            if (current == '\\') {
                if (source.eof())
                    break;
                const char escaped = source.glyph();
                source.bump();
                if (escaped == 'n')
                    text.push_back('\n');
                else if (escaped == 't')
                    text.push_back('\t');
                else if (escaped == 'r')
                    text.push_back('\r');
                else
                    text.push_back(escaped);
                continue;
            }
            text.push_back(current);
        }
        source.fail("unclosed string");
        return {NodeKind::String, std::move(text), point};
    }

    [[nodiscard]] Node parse_bar(Source& source) {
        const SourcePoint point = source.at();
        source.bump();
        std::string text;
        while (!source.eof() && source.glyph() != '|') {
            text.push_back(source.glyph());
            source.bump();
        }
        if (source.eof())
            source.fail("unclosed symbol");
        else
            source.bump();
        return {NodeKind::Atom, std::move(text), point};
    }

    [[nodiscard]] Node parse_atom(Source& source) {
        const SourcePoint point = source.at();
        std::string text;
        while (!source.eof()) {
            const char current = source.glyph();
            const bool stop = std::isspace(static_cast<unsigned char>(current)) != 0 ||
                              current == '(' || current == ')' || current == '[' ||
                              current == ']' || current == '"' || current == ';' ||
                              current == '\'' || current == '`' || current == ',' || current == '|';
            if (stop)
                break;
            text.push_back(current);
            source.bump();
        }
        if (text.empty())
            source.fail("empty atom");
        return {NodeKind::Atom, std::move(text), point};
    }

    [[nodiscard]] Node parse_list(Source& source) {
        const SourcePoint point = source.at();
        const char closer = source.glyph() == '(' ? ')' : ']';
        source.bump();
        Node node(NodeKind::List, {}, point);
        while (!source.failed()) {
            skip(source);
            if (source.failed())
                break;
            if (source.eof()) {
                source.fail("unclosed list");
                break;
            }
            if (source.glyph() == closer) {
                source.bump();
                break;
            }
            node.add(parse_one(source));
        }
        return node;
    }

    [[nodiscard]] Node parse_sugar(Source& source) {
        const SourcePoint point = source.at();
        const char current = source.glyph();
        source.bump();
        std::string wrapper = "quote";
        if (current == '`')
            wrapper = "quasiquote";
        else if (current == ',') {
            if (source.glyph() == '@') {
                source.bump();
                wrapper = "unquote-splicing";
            } else {
                wrapper = "unquote";
            }
        }
        Node node(NodeKind::List, {}, point);
        node.add(Node(NodeKind::Atom, std::move(wrapper), point));
        node.add(parse_one(source));
        return node;
    }

    Node parse_one(Source& source) {
        skip(source);
        if (source.failed())
            return {NodeKind::Atom, {}, source.at()};
        if (source.eof()) {
            source.fail("unexpected end");
            return {NodeKind::Atom, {}, source.at()};
        }
        const char current = source.glyph();
        if (current == '\'' || current == '`' || current == ',')
            return parse_sugar(source);
        if (current == '"')
            return parse_string(source);
        if (current == '|')
            return parse_bar(source);
        if (current == '#' && source.peek(1) == '\\')
            return parse_char(source);
        if (current == '#' && source.peek(1) == '(') {
            source.bump();
            return parse_list(source);
        }
        if (current == '(' || current == '[')
            return parse_list(source);
        return parse_atom(source);
    }

    [[nodiscard]] ParsedFile parse_forms(std::string_view text) {
        ParsedFile parsed;
        Source source(text);
        while (!source.failed()) {
            skip(source);
            if (source.failed() || source.eof())
                break;
            parsed.forms.push_back(parse_one(source));
        }
        if (source.failed()) {
            parsed.error = source.error();
            parsed.at = source.error_at();
            parsed.forms.clear();
        }
        return parsed;
    }

    struct Call {
        std::string name;
        std::string first_string;
        SourcePoint at;
    };

    struct UnknownSite {
        SourcePoint at;
        std::string reason;
    };

    struct RequireForm {
        int function = 0;
        std::string spec;
        SourcePoint at;
        int target = -1;
        bool import_all = false;
        std::vector<std::string> names;
    };

    struct Func {
        std::string name;
        std::vector<Call> calls;
        std::vector<UnknownSite> unknowns;
    };

    struct Module {
        std::string path;
        std::string display;
        bool in_package = false;
        bool entry = false;
        bool saw_export = false;
        std::vector<std::string> exports;
        std::vector<Func> functions;
        std::vector<RequireForm> require_forms;
    };

    struct Diag {
        std::string text;
        std::string file;
        SourcePoint at;
        std::string primitive;
        std::string capability;
        std::string via;
    };

    struct Warning {
        std::string capability;
    };

    struct UnknownHit {
        std::string file;
        SourcePoint at;
        std::string reason;
    };

    struct Anchor {
        bool active = false;
        std::string file;
        SourcePoint at;
        std::string via;
    };

    struct Queued {
        FrameKey key;
        Anchor anchor;
    };

    struct ResolveRequest {
        std::string spec;
        std::string base;
        std::string display;
        SourcePoint at;
    };

    struct Site {
        std::string file;
        SourcePoint at;
        std::string primitive;
        std::string via;
    };

    class Linter {
    public:
        explicit Linter(const fs::path& root) {
            std::error_code fs_error;
            root_ = fs::weakly_canonical(root, fs_error);
        }

        [[nodiscard]] Report run() {
            const fs::path manifest_path = root_ / "aura.toml";
            std::ifstream input(manifest_path);
            if (!input)
                return fail_early(std::format("error: cannot read {}", manifest_path.string()));
            const std::string text(std::istreambuf_iterator<char>(input), {});
            const aura::cli::ManifestResult parsed = aura::cli::parse_manifest(text);
            if (!parsed.ok()) {
                const aura::cli::ManifestError& err = parsed.errors().front();
                return fail_early(
                    std::format("{}:{}: {}", manifest_path.string(), err.line, err.message));
            }
            if (!parsed.manifest().has_package || parsed.manifest().package.name.empty())
                return fail_early("error: aura pkg lint needs [package]");
            package_name_ = parsed.manifest().package.name;
            declared_names_ = parsed.manifest().package.capabilities;
            for (const std::string& name : declared_names_)
                declared_bits_ =
                    static_cast<std::uint16_t>(declared_bits_ | pkgcap::capability_bit(name));
            for (const std::string& export_name : parsed.manifest().package.exports)
                load_export(export_name);
            build_imports();
            analyze();
            warn_unused();
            return finish();
        }

    private:
        [[nodiscard]] Module& module_at(int index) {
            return modules_[static_cast<std::size_t>(index)];
        }
        [[nodiscard]] const Module& module_at(int index) const {
            return modules_[static_cast<std::size_t>(index)];
        }

        [[nodiscard]] bool inside(const fs::path& file) const {
            const std::string text = file.lexically_relative(root_).generic_string();
            return !text.empty() && !text.starts_with("..");
        }

        [[nodiscard]] std::string display_for(const fs::path& file) const {
            std::string relative = file.lexically_relative(root_).generic_string();
            if (!relative.empty() && !relative.starts_with(".."))
                return relative;
            const std::string generic = file.generic_string();
            if (generic.find("/lib/std/") != std::string::npos)
                return "std/" + file.filename().string();
            return file.filename().string();
        }

        void add_error(Diag diag) {
            if (!seen_errors_.insert(diag.text).second)
                return;
            errors_.push_back(std::move(diag));
        }

        [[nodiscard]] Report fail_early(std::string text) {
            Diag diag;
            diag.text = std::move(text);
            diag.file = "aura.toml";
            diag.at = SourcePoint{1, 1};
            diag.primitive = "manifest";
            diag.capability = "invalid";
            add_error(std::move(diag));
            return finish();
        }

        void load_export(const std::string& export_name) {
            std::string relative = export_name;
            const std::string prefix = package_name_ + "/";
            if (relative.starts_with(prefix))
                relative = relative.substr(prefix.size());
            const bool escapes = relative.empty() || relative.starts_with('/') ||
                                 relative.find("..") != std::string::npos;
            const fs::path file = root_ / (relative + ".aura");
            std::error_code fs_error;
            if (escapes || !fs::is_regular_file(file, fs_error)) {
                Diag diag;
                diag.text = std::format("error: missing module file for '{}'", export_name);
                diag.file = "aura.toml";
                diag.at = SourcePoint{1, 1};
                diag.primitive = export_name;
                diag.capability = "missing";
                add_error(std::move(diag));
                return;
            }
            const int module_id = ensure_module(file);
            if (module_id >= 0)
                module_at(module_id).entry = true;
        }

        [[nodiscard]] int ensure_module(const fs::path& file) {
            std::error_code fs_error;
            const fs::path canonical = fs::weakly_canonical(file, fs_error);
            const std::string key = canonical.generic_string();
            const auto found = by_path_.find(key);
            if (found != by_path_.end())
                return found->second;
            const int module_id = static_cast<int>(modules_.size());
            by_path_.emplace(key, module_id);
            modules_.push_back(Module{});
            module_at(module_id).path = key;
            module_at(module_id).display = display_for(canonical);
            module_at(module_id).in_package = inside(canonical);
            std::ifstream input(canonical);
            if (!input) {
                Diag diag;
                diag.text = std::format("error: cannot read {}", module_at(module_id).display);
                diag.file = module_at(module_id).display;
                diag.at = SourcePoint{1, 1};
                diag.primitive = "parse";
                diag.capability = "unreadable";
                add_error(std::move(diag));
                return module_id;
            }
            std::string text(std::istreambuf_iterator<char>(input), {});
            if (text.starts_with("\xEF\xBB\xBF"))
                text.erase(0, 3);
            const ParsedFile parsed = parse_forms(text);
            if (!parsed.error.empty()) {
                Diag diag;
                diag.text =
                    std::format("error: {}:{}:{}: parse error: {}", module_at(module_id).display,
                                parsed.at.line, parsed.at.column, parsed.error);
                diag.file = module_at(module_id).display;
                diag.at = parsed.at;
                diag.primitive = "parse";
                diag.capability = parsed.error;
                add_error(std::move(diag));
                return module_id;
            }
            module_at(module_id).functions.push_back(Func{});
            for (const Node& form : parsed.forms)
                walk_code(form, FrameKey{module_id, 0});
            const std::size_t count = module_at(module_id).require_forms.size();
            for (std::size_t index = 0; index < count; ++index) {
                ResolveRequest request;
                request.spec = module_at(module_id).require_forms[index].spec;
                request.base = canonical.parent_path().string();
                request.display = module_at(module_id).display;
                request.at = module_at(module_id).require_forms[index].at;
                const int target = resolve_spec(request);
                if (index < module_at(module_id).require_forms.size())
                    module_at(module_id).require_forms[index].target = target;
            }
            return module_id;
        }

        [[nodiscard]] int resolve_spec(const ResolveRequest& request) {
            const std::optional<std::string> resolved =
                aura::module_search::resolve(request.spec, request.base);
            if (!resolved.has_value()) {
                Diag diag;
                diag.text = std::format("error: {}:{}:{}: cannot resolve '{}'", request.display,
                                        request.at.line, request.at.column, request.spec);
                diag.file = request.display;
                diag.at = request.at;
                diag.primitive = request.spec;
                diag.capability = "unresolved";
                add_error(std::move(diag));
                return -1;
            }
            return ensure_module(fs::path(*resolved));
        }

        [[nodiscard]] int ensure_func(int module, const std::string& name) {
            auto& functions = module_at(module).functions;
            for (std::size_t index = 1; index < functions.size(); ++index) {
                if (functions[index].name == name)
                    return static_cast<int>(index);
            }
            functions.push_back(Func{});
            functions.back().name = name;
            return static_cast<int>(functions.size()) - 1;
        }

        void add_call(FrameKey key, Call call) {
            module_at(key.module)
                .functions[static_cast<std::size_t>(key.function)]
                .calls.push_back(std::move(call));
        }

        void add_unknown(FrameKey key, SourcePoint point, const char* reason) {
            UnknownSite site;
            site.at = point;
            site.reason = reason;
            module_at(key.module)
                .functions[static_cast<std::size_t>(key.function)]
                .unknowns.push_back(std::move(site));
        }

        void add_require(FrameKey key, RequireForm req) {
            req.function = key.function;
            module_at(key.module).require_forms.push_back(std::move(req));
        }

        void walk_quasi(const Node& node, FrameKey key, int depth) {
            if (node.kind() != NodeKind::List)
                return;
            const std::vector<Node>& kids = node.children();
            if (!kids.empty() && kids.front().kind() == NodeKind::Atom) {
                const std::string& head = kids.front().text();
                if ((head == "unquote" || head == "unquote-splicing") && depth <= 1) {
                    for (std::size_t index = 1; index < kids.size(); ++index)
                        walk_code(kids[index], key);
                    return;
                }
                if (head == "quasiquote") {
                    for (std::size_t index = 1; index < kids.size(); ++index)
                        walk_quasi(kids[index], key, depth + 1);
                    return;
                }
                if (head == "quote")
                    return;
            }
            for (const Node& child : kids)
                walk_quasi(child, key, depth);
        }

        void walk_range(const std::vector<Node>& kids, std::size_t from, FrameKey key) {
            for (std::size_t index = from; index < kids.size(); ++index)
                walk_code(kids[index], key);
        }

        void walk_code(const Node& node, FrameKey key) {
            if (node.kind() != NodeKind::List)
                return;
            const std::vector<Node>& kids = node.children();
            if (kids.empty())
                return;
            if (kids.front().kind() != NodeKind::Atom) {
                for (const Node& child : kids)
                    walk_code(child, key);
                return;
            }
            const std::string& head = kids.front().text();
            if (head == "quote")
                return;
            if (head == "quasiquote") {
                for (std::size_t index = 1; index < kids.size(); ++index)
                    walk_quasi(kids[index], key, 1);
                return;
            }
            if (head == "define" || head == "define*") {
                walk_define(kids, key);
                return;
            }
            if (head == "lambda" || head == "λ") {
                walk_range(kids, 2, key);
                return;
            }
            if (head == "require") {
                walk_require(kids, key);
                return;
            }
            if (head == "export") {
                module_at(key.module).saw_export = true;
                for (std::size_t index = 1; index < kids.size(); ++index) {
                    if (kids[index].kind() == NodeKind::Atom)
                        module_at(key.module).exports.push_back(kids[index].text());
                }
                return;
            }
            if (head == "apply") {
                walk_apply(kids, key);
                return;
            }
            if (head == "eval" || head == "eval-current" || head == "set-code") {
                add_unknown(key, kids.front().at(), head == "set-code" ? "set-code" : "eval");
                walk_range(kids, 1, key);
                return;
            }
            Call call;
            call.name = head;
            call.at = kids.front().at();
            if (kids.size() >= 2 && kids[1].kind() == NodeKind::String)
                call.first_string = kids[1].text();
            add_call(key, std::move(call));
            walk_range(kids, 1, key);
        }

        void walk_define(const std::vector<Node>& kids, FrameKey key) {
            if (kids.size() < 2)
                return;
            const Node& second = kids[1];
            if (second.kind() == NodeKind::List && !second.children().empty() &&
                second.children().front().kind() == NodeKind::Atom) {
                const int function = ensure_func(key.module, second.children().front().text());
                walk_range(kids, 2, FrameKey{key.module, function});
                return;
            }
            if (second.kind() == NodeKind::Atom && kids.size() >= 3 &&
                kids[2].kind() == NodeKind::List && !kids[2].children().empty() &&
                kids[2].children().front().kind() == NodeKind::Atom &&
                (kids[2].children().front().text() == "lambda" ||
                 kids[2].children().front().text() == "λ")) {
                const int function = ensure_func(key.module, second.text());
                walk_range(kids[2].children(), 2, FrameKey{key.module, function});
                return;
            }
            walk_range(kids, 2, key);
        }

        void walk_require(const std::vector<Node>& kids, FrameKey key) {
            if (kids.size() < 2)
                return;
            const Node& spec = kids[1];
            if (spec.kind() != NodeKind::String && spec.kind() != NodeKind::Atom)
                return;
            RequireForm req;
            req.spec = spec.text();
            req.at = spec.at();
            for (std::size_t index = 2; index < kids.size(); ++index) {
                if (kids[index].kind() != NodeKind::Atom)
                    continue;
                const std::string& token = kids[index].text();
                if (token == "all" || token == "all:")
                    req.import_all = true;
                else if (token.size() > 1 && token.back() == ':')
                    req.names.push_back(token.substr(0, token.size() - 1));
                else if (!token.empty() && token.front() != ':')
                    req.names.push_back(token);
            }
            add_require(key, std::move(req));
        }

        void walk_apply(const std::vector<Node>& kids, FrameKey key) {
            if (kids.size() >= 2 && kids[1].kind() == NodeKind::Atom) {
                Call call;
                call.name = kids[1].text();
                call.at = kids[1].at();
                if (kids.size() >= 3 && kids[2].kind() == NodeKind::String)
                    call.first_string = kids[2].text();
                add_call(key, std::move(call));
            } else {
                const SourcePoint point = kids.empty() ? SourcePoint{} : kids.front().at();
                add_unknown(key, point, "apply");
            }
            walk_range(kids, 1, key);
        }

        [[nodiscard]] int find_func(int module, const std::string& name) const {
            const auto& functions = module_at(module).functions;
            for (std::size_t index = 1; index < functions.size(); ++index) {
                if (functions[index].name == name)
                    return static_cast<int>(index);
            }
            return -1;
        }

        [[nodiscard]] std::vector<std::string> imported_names(const Module& target,
                                                              const RequireForm& req) const {
            std::vector<std::string> names = req.names;
            if (!req.import_all)
                return names;
            if (target.saw_export && !target.exports.empty()) {
                names.insert(names.end(), target.exports.begin(), target.exports.end());
                return names;
            }
            if (!target.saw_export) {
                for (std::size_t index = 1; index < target.functions.size(); ++index)
                    names.push_back(target.functions[index].name);
            }
            return names;
        }

        void build_imports() {
            imports_.assign(modules_.size(), {});
            for (std::size_t module_index = 0; module_index < modules_.size(); ++module_index) {
                for (const RequireForm& req : modules_[module_index].require_forms) {
                    if (req.target < 0)
                        continue;
                    const std::vector<std::string> names =
                        imported_names(modules_[static_cast<std::size_t>(req.target)], req);
                    for (const std::string& name : names) {
                        const int function = find_func(req.target, name);
                        if (function < 0)
                            continue;
                        imports_[module_index].insert_or_assign(name,
                                                                FrameKey{req.target, function});
                    }
                }
            }
        }

        [[nodiscard]] std::optional<FrameKey> resolve_name(int module,
                                                           const std::string& name) const {
            const int local = find_func(module, name);
            if (local >= 0)
                return FrameKey{module, local};
            const auto& table = imports_[static_cast<std::size_t>(module)];
            const auto found = table.find(name);
            if (found == table.end())
                return std::nullopt;
            return found->second;
        }

        [[nodiscard]] static std::uint64_t pack(FrameKey key) noexcept {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(key.module)) << 32u) |
                   static_cast<std::uint32_t>(key.function);
        }

        void enqueue(FrameKey key, const Anchor& anchor) {
            if (key.module < 0 || key.function < 0)
                return;
            if (static_cast<std::size_t>(key.module) >= modules_.size())
                return;
            if (static_cast<std::size_t>(key.function) >= module_at(key.module).functions.size())
                return;
            if (!visited_.insert(pack(key)).second)
                return;
            queue_.push_back(Queued{key, anchor});
        }

        [[nodiscard]] static std::uint16_t effects_of(const Call& call) noexcept {
            std::uint16_t bits = infer_required_effects_from_name(call.name);
            // #2072: the commit op's network bit is chosen inside git-jail from
            // the operation string. The name table stays write|exec.
            if (call.name == "git-commit" ||
                (call.name == "git-jail" && call.first_string == "commit"))
                bits = static_cast<std::uint16_t>(bits | security::kEffectNetwork);
            return static_cast<std::uint16_t>(bits & pkgcap::kPackageCapMask);
        }

        void note_effect(const Site& site, std::uint16_t bits) {
            inferred_ = static_cast<std::uint16_t>(inferred_ | bits);
            for (const pkgcap::CapabilityName& item : pkgcap::kCapabilityOrder) {
                if ((bits & item.bit) == 0 || (declared_bits_ & item.bit) != 0)
                    continue;
                Diag diag;
                diag.text =
                    std::format("error: {}:{}:{}: {} needs {}, which is not declared", site.file,
                                site.at.line, site.at.column, site.primitive, item.name);
                if (!site.via.empty())
                    diag.text += std::format(" (via {})", site.via);
                diag.file = site.file;
                diag.at = site.at;
                diag.primitive = site.primitive;
                diag.capability = item.name;
                diag.via = site.via;
                add_error(std::move(diag));
            }
        }

        void analyze() {
            const Anchor none;
            for (std::size_t index = 0; index < modules_.size(); ++index) {
                if (!modules_[index].entry || modules_[index].functions.empty())
                    continue;
                enqueue(FrameKey{static_cast<int>(index), 0}, none);
            }
            std::size_t cursor = 0;
            while (cursor < queue_.size()) {
                const Queued item = queue_[cursor];
                ++cursor;
                process(item.key, item.anchor);
            }
        }

        void process(FrameKey key, const Anchor& anchor) {
            const Module& mod = module_at(key.module);
            const Func& func = mod.functions[static_cast<std::size_t>(key.function)];
            const std::vector<Call> calls = func.calls;
            const std::vector<UnknownSite> unknowns = func.unknowns;
            std::vector<RequireForm> needed;
            for (const RequireForm& req : mod.require_forms) {
                if (req.function == key.function)
                    needed.push_back(req);
            }
            const bool in_package = mod.in_package;
            const std::string display = mod.display;
            const bool entry_top = mod.entry && key.function == 0;
            const bool reach_all = !mod.saw_export || mod.exports.empty();
            const std::vector<std::string> exports = mod.exports;
            const int function_count = static_cast<int>(mod.functions.size());

            for (const RequireForm& req : needed) {
                if (req.target < 0)
                    continue;
                Anchor next = anchor;
                if (!next.active && in_package && !module_at(req.target).in_package) {
                    next.active = true;
                    next.file = display;
                    next.at = req.at;
                    next.via.clear();
                }
                enqueue(FrameKey{req.target, 0}, next);
            }
            for (const UnknownSite& site : unknowns) {
                UnknownHit hit;
                if (anchor.active) {
                    hit.file = anchor.file;
                    hit.at = anchor.at;
                } else {
                    hit.file = display;
                    hit.at = site.at;
                }
                hit.reason = site.reason;
                const std::string text = std::format("unknown: {}:{}:{}: {}", hit.file, hit.at.line,
                                                     hit.at.column, hit.reason);
                if (seen_unknown_.insert(text).second)
                    unknowns_.push_back(std::move(hit));
            }
            for (const Call& call : calls) {
                const std::optional<FrameKey> target = resolve_name(key.module, call.name);
                if (target.has_value()) {
                    Anchor next = anchor;
                    if (!next.active && in_package && !module_at(target->module).in_package) {
                        next.active = true;
                        next.file = display;
                        next.at = call.at;
                        next.via = call.name;
                    }
                    enqueue(FrameKey{target->module, 0}, next);
                    enqueue(*target, next);
                    continue;
                }
                const std::uint16_t bits = effects_of(call);
                if (bits == 0)
                    continue;
                Site site;
                site.primitive = call.name;
                if (anchor.active) {
                    site.file = anchor.file;
                    site.at = anchor.at;
                    site.via = anchor.via == call.name ? std::string{} : anchor.via;
                } else {
                    site.file = display;
                    site.at = call.at;
                }
                note_effect(site, bits);
            }
            if (!entry_top)
                return;
            if (reach_all) {
                for (int index = 1; index < function_count; ++index)
                    enqueue(FrameKey{key.module, index}, anchor);
                return;
            }
            for (const std::string& name : exports) {
                const int function = find_func(key.module, name);
                if (function >= 0)
                    enqueue(FrameKey{key.module, function}, anchor);
            }
        }

        void warn_unused() {
            for (const std::string& name : declared_names_) {
                const std::uint16_t bit = pkgcap::capability_bit(name);
                if (bit != 0 && (inferred_ & bit) != 0)
                    continue;
                Warning warning;
                warning.capability = name;
                warnings_.push_back(std::move(warning));
            }
        }

        void append_json_string(std::string& out, std::string_view text) const {
            out.push_back('"');
            aura::json::escape_into(out, text);
            out.push_back('"');
        }

        [[nodiscard]] Report finish() const {
            Report report;
            report.ok = errors_.empty();
            for (const Diag& diag : errors_) {
                report.errors += diag.text;
                report.errors.push_back('\n');
            }
            for (const Warning& warning : warnings_) {
                report.warnings += std::format("warning: {} is declared and no call site uses it\n",
                                               warning.capability);
            }
            for (const UnknownHit& hit : unknowns_) {
                report.unknown += std::format("unknown: {}:{}:{}: {}\n", hit.file, hit.at.line,
                                              hit.at.column, hit.reason);
            }
            const std::string inferred_text = pkgcap::format_capability_bits(inferred_);
            const std::string declared_text = pkgcap::format_capability_bits(declared_bits_);
            const std::string name = package_name_.empty() ? "(unknown)" : package_name_;
            report.summary =
                std::format("{}: {} inferred: {} declared: {}", report.ok ? "ok" : "fail", name,
                            inferred_text, declared_text);
            report.json.push_back('{');
            report.json += report.ok ? "\"ok\":true" : "\"ok\":false";
            report.json += ",\"package\":";
            append_json_string(report.json, name);
            report.json += ",\"declared\":[";
            for (std::size_t index = 0; index < declared_names_.size(); ++index) {
                if (index != 0)
                    report.json.push_back(',');
                append_json_string(report.json, declared_names_[index]);
            }
            report.json += "],\"inferred\":[";
            bool any_inferred = false;
            for (const pkgcap::CapabilityName& item : pkgcap::kCapabilityOrder) {
                if ((inferred_ & item.bit) == 0)
                    continue;
                if (any_inferred)
                    report.json.push_back(',');
                any_inferred = true;
                append_json_string(report.json, item.name);
            }
            report.json += "],\"errors\":[";
            for (std::size_t index = 0; index < errors_.size(); ++index) {
                if (index != 0)
                    report.json.push_back(',');
                const Diag& diag = errors_[index];
                report.json += "{\"file\":";
                append_json_string(report.json, diag.file);
                report.json += std::format(R"(,"line":{},"column":{},"primitive":)", diag.at.line,
                                           diag.at.column);
                append_json_string(report.json, diag.primitive);
                report.json += ",\"capability\":";
                append_json_string(report.json, diag.capability);
                report.json += ",\"via\":";
                append_json_string(report.json, diag.via);
                report.json.push_back('}');
            }
            report.json += "],\"warnings\":[";
            for (std::size_t index = 0; index < warnings_.size(); ++index) {
                if (index != 0)
                    report.json.push_back(',');
                report.json += "{\"capability\":";
                append_json_string(report.json, warnings_[index].capability);
                report.json.push_back('}');
            }
            report.json += "],\"unknown\":[";
            for (std::size_t index = 0; index < unknowns_.size(); ++index) {
                if (index != 0)
                    report.json.push_back(',');
                const UnknownHit& hit = unknowns_[index];
                report.json += "{\"file\":";
                append_json_string(report.json, hit.file);
                report.json +=
                    std::format(R"(,"line":{},"column":{},"reason":)", hit.at.line, hit.at.column);
                append_json_string(report.json, hit.reason);
                report.json.push_back('}');
            }
            report.json += "]}";
            return report;
        }

        fs::path root_;
        std::string package_name_;
        std::vector<std::string> declared_names_;
        std::uint16_t declared_bits_ = 0;
        std::uint16_t inferred_ = 0;
        std::vector<Module> modules_;
        std::unordered_map<std::string, int> by_path_;
        std::vector<std::unordered_map<std::string, FrameKey>> imports_;
        std::vector<Diag> errors_;
        std::vector<Warning> warnings_;
        std::vector<UnknownHit> unknowns_;
        std::unordered_set<std::string> seen_errors_;
        std::unordered_set<std::string> seen_unknown_;
        std::unordered_set<std::uint64_t> visited_;
        std::vector<Queued> queue_;
    };

    // NOLINTEND(misc-no-recursion)

} // namespace

Report lint_package(const fs::path& root) {
    Linter linter(root);
    return linter.run();
}

} // namespace aura::compiler::pkglint
