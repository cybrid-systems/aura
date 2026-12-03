// Issue #5752: aura --migrate-if — the mechanical migration for the strict
// if arity of #5676.
//
// The old reader folded every operand after the else branch into it:
// (if C T E1 E2) ran as (if C T (begin E1 E2)). That rewrite is exact on both
// the old and the new reader, so it can be applied blind. This tool reports
// each site (file:line:col of the first extra operand, the same position the
// parse error names) and, with --write, inserts the (begin ...) in place.
//
// It works on the source text, like --fmt (#5263): comments, strings,
// |symbols|, character literals and the layout are copied through byte for
// byte; only "(begin " and ")" are inserted. Quoted data ('(if a b c d) and
// quasiquoted templates outside an unquote) is data, not an if form, and is
// left alone.
//
//   aura --migrate-if PATH...          report the sites; exit 1 when any
//   aura --migrate-if --write PATH...  rewrite the files in place
//
// A PATH that is a directory is searched recursively for *.aura files.
namespace cli_migrate_if_5752 {

struct Site {
    std::size_t line = 0;
    std::size_t column = 0;
    std::size_t operands = 0;
};

struct Result {
    std::string text;
    std::vector<Site> sites;
};

namespace detail {

    struct Insert {
        std::size_t pos = 0;
        bool close = false; // ")" sorts before "(begin " at the same offset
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
                if (s_[i] == ')' || s_[i] == ']') { // stray closer: skip it
                    ++i;
                    continue;
                }
                i = datum(i, true, 0);
            }
        }

        [[nodiscard]] Result result() const {
            std::vector<Insert> ins = inserts_;
            std::ranges::stable_sort(ins, [](const Insert& lhs, const Insert& rhs) {
                if (lhs.pos != rhs.pos)
                    return lhs.pos < rhs.pos;
                return lhs.close && !rhs.close;
            });
            Result r;
            r.text.reserve(n_ + ins.size() * 7);
            std::size_t at = 0;
            for (const auto& one : ins) {
                r.text.append(s_.substr(at, one.pos - at));
                r.text.append(one.close ? ")" : "(begin ");
                at = one.pos;
            }
            r.text.append(s_.substr(at));
            r.sites = sites_;
            std::ranges::sort(r.sites, [](const Site& lhs, const Site& rhs) {
                return lhs.line != rhs.line ? lhs.line < rhs.line : lhs.column < rhs.column;
            });
            return r;
        }

    private:
        static constexpr int kMaxDepth = 4096;

        std::string_view s_;
        std::size_t n_;
        std::vector<Insert> inserts_;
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

        // Whitespace, ; line comments and nested #| |# block comments (the
        // reader has no #; datum comment).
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

        // One datum starting at i (not atmosphere). code = the datum is
        // evaluated (not under quote). Returns the offset just past it.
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
                return i; // the caller's closer
            const auto end = atom_end(i);
            return end > i ? end : i + 1;
        }

        // i points at '(' or '['. Returns the offset past the closer.
        [[nodiscard]] std::size_t list(std::size_t i, bool code, int depth) {
            if (depth > kMaxDepth)
                return n_;
            ++i;
            std::vector<std::pair<std::size_t, std::size_t>> elems; // [start, end)
            std::string_view head;
            bool head_is_atom = false;
            while (true) {
                i = atmosphere(i);
                if (i >= n_)
                    return n_; // unclosed: the reader reports it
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
                i = end > start ? end : start + 1;
            }
            const std::size_t close = i;
            // (if C T E X ...) : head + 4 or more operands.
            if (code && head_is_atom && head == "if" && elems.size() > 4) {
                auto site = position(elems[4].first);
                site.operands = elems.size() - 1;
                sites_.push_back(site);
                inserts_.push_back({elems[3].first, false});
                inserts_.push_back({elems.back().second, true});
            }
            return close + 1;
        }
    };

} // namespace detail

// Pure text-to-text migration. The result text equals src when there is no
// site to rewrite.
[[nodiscard]] inline Result migrate(std::string_view src) {
    detail::Scanner scanner(src);
    scanner.run();
    return scanner.result();
}

[[nodiscard]] inline bool read_file(const std::filesystem::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream buf;
    buf << in.rdbuf();
    out = buf.str();
    return true;
}

inline void collect(const std::filesystem::path& path, std::vector<std::filesystem::path>& out,
                    bool& missing) {
    std::error_code err;
    if (std::filesystem::is_directory(path, err)) {
        std::vector<std::filesystem::path> found;
        for (std::filesystem::recursive_directory_iterator it(path, err), end; !err && it != end;
             it.increment(err)) {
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

inline int run(int argc, char** argv) {
    bool write = false;
    std::vector<std::filesystem::path> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--write" || arg == "-w") {
            write = true;
        } else if (arg == "--help" || arg == "-h") {
            std::println("usage: aura --migrate-if [--write] PATH...\n"
                         "  Rewrite (if C T E1 E2 ...) as (if C T (begin E1 E2 ...)): the "
                         "meaning the old reader gave it (#5676, #5752).\n"
                         "  Without --write, report each site and exit 1 when there is one.");
            return 0;
        } else if (!arg.empty() && arg.front() == '-') {
            std::println(std::cerr, "error: --migrate-if: unknown option {}", arg);
            return 2;
        } else {
            inputs.emplace_back(argv[i]);
        }
    }
    if (inputs.empty()) {
        std::println(std::cerr, "usage: aura --migrate-if [--write] PATH...");
        return 2;
    }
    std::vector<std::filesystem::path> files;
    bool failed = false;
    for (const auto& in : inputs)
        collect(in, files, failed);
    std::size_t total = 0;
    std::size_t touched = 0;
    for (const auto& file : files) {
        std::string src;
        if (!read_file(file, src)) {
            std::println(std::cerr, "error: {}: cannot read", file.string());
            failed = true;
            continue;
        }
        const auto res = migrate(src);
        if (res.sites.empty())
            continue;
        const auto shown = aura::diag::display_source_path(file.lexically_normal().string());
        for (const auto& site : res.sites)
            std::println("{}:{}:{}: (if ...) has {} operands; the extra forms belong to the "
                         "else branch: wrap them in (begin ...)",
                         shown, site.line, site.column, site.operands);
        total += res.sites.size();
        ++touched;
        if (!write)
            continue;
        // Never write a file the reader still rejects: the rewrite only
        // inserts (begin ...), so a file that does not parse afterwards had
        // another problem the user has to see first.
        std::string err;
        if (!cli_fmt_5263::parses(res.text, &err)) {
            std::println(std::cerr, "error: {}: not rewritten, it still does not parse: {}", shown,
                         err);
            failed = true;
            continue;
        }
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if (!out || !(out << res.text)) {
            std::println(std::cerr, "error: {}: cannot write", shown);
            failed = true;
            continue;
        }
        std::println(std::cerr, "rewrote {} ({} site{})", shown, res.sites.size(),
                     res.sites.size() == 1 ? "" : "s");
    }
    std::println(std::cerr, "migrate-if: {} site{} in {} file{} ({} scanned){}", total,
                 total == 1 ? "" : "s", touched, touched == 1 ? "" : "s", files.size(),
                 write || total == 0 ? "" : "; run with --write to rewrite them");
    if (failed)
        return 1;
    return (!write && total > 0) ? 1 : 0;
}

} // namespace cli_migrate_if_5752
