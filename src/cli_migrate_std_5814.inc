// Issue #5814: aura --migrate-std — rewrite require "std/<moved>" to the
// package the module lives in now.
//
// The leaving rows are kStdLeaving (moved == true) in std_retired.hh.
// This tool reports each site (file:line:col of the spec string) and, with
// --write, replaces the spec with "<package>/<module>". Comments, strings
// that are not a require spec, |symbols|, and quoted data are copied through
// byte for byte, the same way --migrate-if (#5752) skips them.
//
// --write also opens the nearest aura.toml and adds a missing dependency.
// An index version wins when that package is published; otherwise the
// dependency is a path to this release's lib/contrib/<package>. An existing
// dependency is not replaced.
//
//   aura --migrate-std PATH...          report the sites; exit 1 when any
//   aura --migrate-std --write PATH...  rewrite the files in place
//
// A PATH that is a directory is searched recursively for *.aura files.
namespace cli_migrate_std_5814 {

inline void deny_std_leaving() { ::setenv("AURA_STD_LEAVING", "deny", 1); }

struct Site {
    std::size_t line = 0;
    std::size_t column = 0;
    std::string stem;
    std::string package;
};

struct Result {
    std::string text;
    std::vector<Site> sites;
};

namespace detail {

    struct Edit {
        std::size_t begin = 0; // first byte inside the quotes
        std::size_t end = 0;   // the closing quote
        std::string neu;
    };

    class Scanner {
    public:
        explicit Scanner(std::string_view src)
            : s_(src)
            , n_(src.size()) {}

        void run() {
            std::size_t i = 0;
            while (i < n_) {
                i = atmosphere(i);
                if (i >= n_)
                    break;
                if (s_[i] == ')' || s_[i] == ']') {
                    ++i;
                    continue;
                }
                i = datum(i, true, 0);
            }
        }

        [[nodiscard]] Result result() const {
            Result out;
            out.text.assign(s_);
            std::vector<Edit> edits = edits_;
            std::ranges::sort(edits, [](const Edit& lhs, const Edit& rhs) {
                return lhs.begin > rhs.begin;
            });
            for (const Edit& edit : edits)
                out.text.replace(edit.begin, edit.end - edit.begin, edit.neu);
            out.sites = sites_;
            return out;
        }

    private:
        static constexpr int kMaxDepth = 4096;

        std::string_view s_;
        std::size_t n_;
        std::vector<Edit> edits_;
        std::vector<Site> sites_;

        [[nodiscard]] static bool delimiter(char c) noexcept {
            return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f' ||
                   c == '(' || c == ')' || c == '[' || c == ']' || c == '"' || c == ';';
        }

        [[nodiscard]] Site position(std::size_t pos) const {
            Site site;
            site.line = 1;
            std::size_t line_start = 0;
            for (std::size_t k = 0; k < pos && k < n_; ++k) {
                if (s_[k] == '\n') {
                    ++site.line;
                    line_start = k + 1;
                }
            }
            site.column = pos - line_start + 1;
            return site;
        }

        [[nodiscard]] std::size_t atmosphere(std::size_t i) {
            while (i < n_) {
                const char c = s_[i];
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
                    ++i;
                } else if (c == ';') {
                    while (i < n_ && s_[i] != '\n')
                        ++i;
                } else if (c == '#' && i + 1 < n_ && s_[i + 1] == '|') {
                    int nest = 1;
                    i += 2;
                    while (i < n_ && nest > 0) {
                        if (s_[i] == '#' && i + 1 < n_ && s_[i + 1] == '|') {
                            ++nest;
                            i += 2;
                        } else if (s_[i] == '|' && i + 1 < n_ && s_[i + 1] == '#') {
                            --nest;
                            i += 2;
                        } else {
                            ++i;
                        }
                    }
                } else {
                    break;
                }
            }
            return i;
        }

        [[nodiscard]] std::size_t atom_end(std::size_t i) const {
            while (i < n_ && !delimiter(s_[i])) {
                if (s_[i] == '|') {
                    i = cli_fmt_5263::fmt_skip_pipe_symbol(s_, i);
                    continue;
                }
                ++i;
            }
            return i;
        }

        [[nodiscard]] std::size_t datum(std::size_t i, bool code, int depth) {
            if (i >= n_)
                return n_;
            const char c = s_[i];
            if (c == '(' || c == '[')
                return list(i, code, depth);
            if (c == '"')
                return cli_fmt_5263::fmt_skip_string(s_, i);
            if (c == '\'' || c == '`') {
                const auto next = atmosphere(i + 1);
                return next < n_ ? datum(next, false, depth + 1) : n_;
            }
            if (c == ',') {
                std::size_t next = i + 1;
                if (next < n_ && s_[next] == '@')
                    ++next;
                next = atmosphere(next);
                return next < n_ ? datum(next, true, depth + 1) : n_;
            }
            if (c == '#' && i + 1 < n_ && s_[i + 1] == '\\')
                return cli_fmt_5263::fmt_skip_character(s_, i);
            if (c == '#' && i + 1 < n_ && s_[i + 1] == '(')
                return list(i + 1, false, depth);
            if (c == '|')
                return atom_end(i);
            if (c == ')' || c == ']')
                return i;
            const auto end = atom_end(i);
            return end > i ? end : i + 1;
        }

        void note_require(std::size_t start, std::size_t end) {
            if (start >= n_ || s_[start] != '"' || end < start + 2 || s_[end - 1] != '"')
                return;
            const std::string_view interior = s_.substr(start + 1, end - start - 2);
            if (interior.find('\\') != std::string_view::npos)
                return;
            const auto* row = aura::module_search::std_leaving(interior);
            if (row == nullptr || !row->moved)
                return;
            Site site = position(start);
            site.stem.assign(row->stem);
            site.package.assign(row->package);
            sites_.push_back(std::move(site));
            edits_.push_back(
                Edit{start + 1, end - 1, std::string(row->package) + "/" + std::string(row->stem)});
        }

        [[nodiscard]] std::size_t list(std::size_t i, bool code, int depth) {
            if (depth > kMaxDepth)
                return n_;
            ++i;
            std::vector<std::pair<std::size_t, std::size_t>> elems;
            std::string_view head;
            bool head_is_atom = false;
            while (true) {
                i = atmosphere(i);
                if (i >= n_)
                    return n_;
                if (s_[i] == ')' || s_[i] == ']')
                    break;
                bool elem_code = code;
                if (code && !elems.empty() && head_is_atom &&
                    (head == "quote" || head == "quasiquote"))
                    elem_code = false;
                const std::size_t start = i;
                const std::size_t end = datum(i, elem_code, depth + 1);
                if (elems.empty()) {
                    const char hc = s_[start];
                    head_is_atom = hc != '(' && hc != '[' && hc != '"' && hc != '\'' && hc != '`' &&
                                   hc != ',' && hc != '#' && hc != '|';
                    if (head_is_atom)
                        head = s_.substr(start, end - start);
                }
                elems.emplace_back(start, end);
                if (code && head_is_atom && head == "require" && elems.size() == 2)
                    note_require(start, end);
                i = end > start ? end : start + 1;
            }
            return i + 1;
        }
    };

    [[nodiscard]] inline bool read_file(const std::filesystem::path& path, std::string& out) {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            return false;
        std::ostringstream buf;
        buf << in.rdbuf();
        out = buf.str();
        return static_cast<bool>(in) || in.eof();
    }

    inline void collect(const std::filesystem::path& path, std::vector<std::filesystem::path>& out,
                        bool& missing) {
        std::error_code err;
        if (std::filesystem::is_directory(path, err)) {
            std::vector<std::filesystem::path> found;
            for (std::filesystem::recursive_directory_iterator it(path, err), end;
                 !err && it != end; it.increment(err)) {
                if (it->is_regular_file(err) && it->path().extension() == ".aura")
                    found.push_back(it->path());
            }
            std::ranges::sort(found);
            out.insert(out.end(), found.begin(), found.end());
            return;
        }
        if (!std::filesystem::is_regular_file(path, err)) {
            std::println(std::cerr, "error: {}: no such file or directory", path.string());
            missing = true;
            return;
        }
        out.push_back(path);
    }

    [[nodiscard]] inline Result migrate(std::string_view src) {
        Scanner scanner(src);
        scanner.run();
        return scanner.result();
    }

    [[nodiscard]] inline std::optional<std::filesystem::path>
    nearest_manifest(const std::filesystem::path& file) {
        std::error_code err;
        std::filesystem::path dir = std::filesystem::absolute(file, err).parent_path();
        if (err)
            dir = file.parent_path();
        for (int depth = 0; depth < 32 && !dir.empty(); ++depth) {
            const std::filesystem::path candidate = dir / "aura.toml";
            if (std::filesystem::is_regular_file(candidate, err))
                return candidate;
            const std::filesystem::path parent = dir.parent_path();
            if (parent == dir)
                break;
            dir = parent;
        }
        return std::nullopt;
    }

    [[nodiscard]] inline std::optional<std::filesystem::path>
    shipped_contrib(std::string_view package) {
        namespace fs = std::filesystem;
        std::vector<fs::path> candidates;
        if (const char* rt = std::getenv("AURA_RUNTIME_DIR"); rt != nullptr && rt[0] != '\0')
            candidates.push_back(fs::path(rt) / "lib" / "contrib" / std::string(package));
        const std::string& exe = aura::module_search::executable_dir();
        if (!exe.empty()) {
            candidates.push_back(fs::path(exe) / "lib" / "contrib" / std::string(package));
            candidates.push_back(fs::path(exe) / ".." / "lib" / "contrib" / std::string(package));
        }
        candidates.push_back(fs::path("lib/contrib") / std::string(package));
        candidates.push_back(fs::path("../lib/contrib") / std::string(package));
        for (const fs::path& dir : candidates) {
            std::error_code err;
            if (!fs::is_regular_file(dir / "aura.toml", err))
                continue;
            fs::path canon = fs::weakly_canonical(dir, err);
            if (err)
                canon = fs::absolute(dir);
            return canon;
        }
        return std::nullopt;
    }

    // nullopt with an empty error: the index has no non-yanked release.
    // nullopt with an error: the index could not be read.
    [[nodiscard]] inline std::optional<std::string> published_version(std::string_view package,
                                                                      std::string& error) {
        error.clear();
        std::filesystem::path root;
        bool present = false;
        if (!aura::cli::package_index_root(root, present, error))
            return std::nullopt;
        if (!present)
            return std::nullopt;
        std::vector<aura::cli::IndexRelease> rows;
        if (!aura::cli::load_package_index(root, rows, error))
            return std::nullopt;
        const aura::cli::IndexRelease* best = nullptr;
        for (const auto& row : rows) {
            if (row.name != package)
                continue;
            if (best == nullptr || row.major > best->major ||
                (row.major == best->major &&
                 (row.minor > best->minor || (row.minor == best->minor && row.patch > best->patch))))
                best = &row;
        }
        if (best == nullptr)
            return std::nullopt;
        return best->version;
    }

    [[nodiscard]] inline std::string_view trim(std::string_view text) {
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
            text.remove_prefix(1);
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
            text.remove_suffix(1);
        return text;
    }

    [[nodiscard]] inline std::string put_dependency(std::string_view text, const std::string& line) {
        std::vector<std::string> lines;
        std::size_t start = 0;
        while (start < text.size()) {
            const std::size_t end = text.find('\n', start);
            if (end == std::string_view::npos) {
                lines.emplace_back(text.substr(start));
                break;
            }
            lines.emplace_back(text.substr(start, end - start));
            start = end + 1;
        }
        std::size_t header = lines.size();
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (trim(lines[i]) == "[dependencies]") {
                header = i;
                break;
            }
        }
        if (header == lines.size()) {
            while (!lines.empty() && trim(lines.back()).empty())
                lines.pop_back();
            if (!lines.empty())
                lines.emplace_back();
            lines.emplace_back("[dependencies]");
            lines.push_back(line);
        } else {
            std::size_t after = header;
            for (std::size_t i = header + 1; i < lines.size(); ++i) {
                const std::string_view one = trim(lines[i]);
                if (one.starts_with('['))
                    break;
                if (!one.empty() && !one.starts_with('#'))
                    after = i;
            }
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(after) + 1, line);
        }
        std::string out;
        for (const auto& one : lines) {
            out += one;
            out.push_back('\n');
        }
        return out;
    }

    [[nodiscard]] inline bool add_dependencies(const std::filesystem::path& manifest,
                                               const std::set<std::string>& packages) {
        const auto shown = aura::diag::display_source_path(manifest.lexically_normal().string());
        std::string text;
        if (!read_file(manifest, text)) {
            std::println(std::cerr, "error: {}: cannot read", shown);
            return false;
        }
        const aura::cli::ManifestResult parsed = aura::cli::parse_manifest(text);
        if (!parsed.ok()) {
            for (const auto& err : parsed.errors())
                std::println(std::cerr, "error: {}:{}: {}", shown, err.line, err.message);
            return false;
        }
        const aura::cli::Manifest& manifest_value = parsed.manifest();
        std::string next = text;
        bool changed = false;
        for (const std::string& package : packages) {
            if (manifest_value.name == package || manifest_value.package.name == package) {
                std::println(std::cerr, "note: {} is the {} package; dependency not added", shown,
                             package);
                continue;
            }
            bool exists = false;
            for (const aura::cli::Dependency& dep : manifest_value.deps) {
                if (dep.name == package)
                    exists = true;
            }
            if (exists) {
                std::println(std::cerr, "note: {} already depends on {}", shown, package);
                continue;
            }
            std::string index_error;
            const std::optional<std::string> version = published_version(package, index_error);
            if (!index_error.empty()) {
                std::println(std::cerr, "{}", index_error);
                return false;
            }
            std::string line;
            if (version) {
                line = std::format("{} = {{ version = \"^{}\" }}", package, *version);
            } else {
                const std::optional<std::filesystem::path> dir = shipped_contrib(package);
                if (!dir) {
                    std::println(std::cerr,
                                 "error: {}: no index release and no lib/contrib/{} for {}", shown,
                                 package, package);
                    return false;
                }
                const std::string path = dir->generic_string();
                if (path.find('"') != std::string::npos || path.find('\\') != std::string::npos) {
                    std::println(std::cerr, "error: {}: contrib path for {} cannot be quoted",
                                 shown, package);
                    return false;
                }
                line = std::format("{} = {{ path = \"{}\" }}", package, path);
            }
            next = put_dependency(next, line);
            changed = true;
            std::println(std::cerr, "migrate-std: added {} to {}", package, shown);
        }
        if (!changed)
            return true;
        const aura::cli::ManifestResult again = aura::cli::parse_manifest(next);
        if (!again.ok()) {
            for (const auto& err : again.errors())
                std::println(std::cerr, "error: {}:{}: {}", shown, err.line, err.message);
            std::println(std::cerr, "error: {}: dependency not written", shown);
            return false;
        }
        std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
        if (!out || !(out << next)) {
            std::println(std::cerr, "error: {}: cannot write", shown);
            return false;
        }
        return true;
    }

} // namespace detail

inline int run(int argc, char** argv) {
    bool write = false;
    std::vector<std::filesystem::path> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--write" || arg == "-w") {
            write = true;
        } else if (arg == "--help" || arg == "-h") {
            std::println("usage: aura --migrate-std [--write] PATH...\n"
                         "  Rewrite (require \"std/<moved>\") as (require \"<package>/<module>\").\n"
                         "  Without --write, report each site and exit 1 when there is one.\n"
                         "  --write also adds a missing dependency to the nearest aura.toml.");
            return 0;
        } else if (!arg.empty() && arg.front() == '-') {
            std::println(std::cerr, "error: --migrate-std: unknown option {}", arg);
            return 2;
        } else {
            inputs.emplace_back(argv[i]);
        }
    }
    if (inputs.empty()) {
        std::println(std::cerr, "usage: aura --migrate-std [--write] PATH...");
        return 2;
    }
    std::vector<std::filesystem::path> files;
    bool failed = false;
    for (const auto& in : inputs)
        detail::collect(in, files, failed);
    std::ranges::sort(files);
    files.erase(std::ranges::unique(files).begin(), files.end());

    struct Hit {
        std::filesystem::path path;
        std::string text;
        std::vector<Site> sites;
    };
    std::vector<Hit> hits;
    std::size_t scanned = files.size();
    for (const auto& file : files) {
        std::string src;
        if (!detail::read_file(file, src)) {
            std::println(std::cerr, "error: {}: cannot read", file.string());
            failed = true;
            continue;
        }
        const Result res = detail::migrate(src);
        if (res.sites.empty())
            continue;
        const auto shown = aura::diag::display_source_path(file.lexically_normal().string());
        for (const Site& site : res.sites)
            std::println("{}:{}:{}: std/{} -> {}/{}", shown, site.line, site.column, site.stem,
                         site.package, site.stem);
        hits.push_back(Hit{file, res.text, res.sites});
    }
    const std::size_t total = [&] {
        std::size_t n = 0;
        for (const Hit& hit : hits)
            n += hit.sites.size();
        return n;
    }();
    std::println(std::cerr, "migrate-std: {} site{} in {} file{} ({} scanned){}", total,
                 total == 1 ? "" : "s", hits.size(), hits.size() == 1 ? "" : "s", scanned,
                 write || total == 0 ? "" : "; run with --write to rewrite them");
    if (!write || failed)
        return failed ? 1 : (total > 0 ? 1 : 0);

    std::map<std::filesystem::path, std::set<std::string>> needed;
    for (const Hit& hit : hits) {
        const auto manifest = detail::nearest_manifest(hit.path);
        if (!manifest) {
            const auto shown = aura::diag::display_source_path(hit.path.lexically_normal().string());
            std::println(std::cerr, "note: {}: no aura.toml; dependency not added", shown);
            continue;
        }
        for (const Site& site : hit.sites)
            needed[*manifest].insert(site.package);
    }
    for (const auto& [manifest, packages] : needed) {
        if (!detail::add_dependencies(manifest, packages))
            return 1;
    }
    for (const Hit& hit : hits) {
        if (hit.text.empty() && !hit.sites.empty())
            continue;
        std::string err;
        if (!cli_fmt_5263::parses(hit.text, &err)) {
            const auto shown = aura::diag::display_source_path(hit.path.lexically_normal().string());
            std::println(std::cerr, "error: {}: not rewritten, it still does not parse: {}", shown,
                         err);
            failed = true;
            continue;
        }
        std::ofstream out(hit.path, std::ios::binary | std::ios::trunc);
        const auto shown = aura::diag::display_source_path(hit.path.lexically_normal().string());
        if (!out || !(out << hit.text)) {
            std::println(std::cerr, "error: {}: cannot write", shown);
            failed = true;
            continue;
        }
        std::println(std::cerr, "rewrote {} ({} site{})", shown, hit.sites.size(),
                     hit.sites.size() == 1 ? "" : "s");
    }
    return failed ? 1 : 0;
}

} // namespace cli_migrate_std_5814
