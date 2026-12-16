// Document store, URI normalization and the (require …) graph.
//
// #5258: clients do not agree on URI escaping. eglot/lsp-mode hexify with
// url-hexify-string, which leaves "+", "@" and ":" alone; other clients emit
// upper-case %XX or raw UTF-8. Every spelling of one file must hit the same
// document, so the store's key is the decoded, canonical path — never the
// client's URI text. The client's original URI is kept for replies.
#ifndef AURA_LSP_DOCUMENT_STORE_INC
#define AURA_LSP_DOCUMENT_STORE_INC

namespace lsp_4911 {

// #5545: indexes and disk texts stay bounded. A request touches at most a
// couple thousand files (workspace_files stops at 2000); the cap is above
// that so one request does not evict the entries it is about to reuse.
inline constexpr std::size_t kIndexCacheCap = 4096;
inline constexpr std::size_t kDiskTextCap = 4096;
inline constexpr std::size_t kClosureMemoCap = 8192;

// Recency order for the two bounded maps. splice keeps the stored iterators
// valid, so a hit does not rebuild the side table.
struct LruKeys {
    std::list<std::string> order;
    std::unordered_map<std::string, std::list<std::string>::iterator> at;

    void touch(const std::string& key) {
        const auto found = at.find(key);
        if (found != at.end()) {
            order.splice(order.begin(), order, found->second);
            return;
        }
        order.push_front(key);
        at.emplace(key, order.begin());
    }

    void erase(const std::string& key) {
        const auto found = at.find(key);
        if (found == at.end())
            return;
        order.erase(found->second);
        at.erase(found);
    }
};

// Identity of a file's bytes. An open buffer uses the generation bumped in
// open(); a disk file uses mtime + size, which is what #5545 caches on.
struct FileStamp {
    bool exists = false;
    bool open = false;
    std::uint64_t generation = 0;
    std::filesystem::file_time_type mtime{};
    std::uintmax_t bytes = 0;

    bool operator==(const FileStamp& other) const {
        return exists == other.exists && open == other.open && generation == other.generation &&
               mtime == other.mtime && bytes == other.bytes;
    }
};

inline int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// %41 and %6a decode; a bare "+" stays "+" (a space shortcut is for query
// strings, and a path may legitimately contain '+'). Invalid escapes pass
// through unchanged.
inline std::string percent_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex_value(s[i + 1]);
            const int lo = hex_value(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>(hi * 16 + lo);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

inline std::string percent_encode(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (const unsigned char c : s) {
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.' ||
                           c == '~';
        if (plain) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[(c >> 4u) & 0xfu];
            out += kHex[c & 0xfu];
        }
    }
    return out;
}

inline bool is_untitled_uri(std::string_view uri) {
    return uri.starts_with("untitled:");
}

// file:///tmp/x, file://localhost/tmp/x, file:/tmp/x → /tmp/x
inline std::string uri_to_path(std::string_view uri) {
    std::string_view rest = uri;
    if (rest.starts_with("file:")) {
        rest.remove_prefix(5);
        if (rest.starts_with("//"))
            rest.remove_prefix(2);
        if (rest.starts_with("localhost/"))
            rest.remove_prefix(9);
    }
    return percent_decode(rest);
}

inline std::string path_to_uri(const std::string& p) {
    if (p.starts_with("untitled:"))
        return p;
    return "file://" + percent_encode(p);
}

inline std::string normalize_path(const std::string& p) {
    if (p.empty())
        return p;
    std::error_code ec;
    const auto canon = std::filesystem::weakly_canonical(std::filesystem::path(p), ec);
    if (!ec)
        return canon.string();
    return std::filesystem::path(p).lexically_normal().string();
}

inline std::optional<std::string> read_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f)
        return std::nullopt;
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

inline bool sym_char(char c) {
    return !std::isspace(static_cast<unsigned char>(c)) &&
           std::string_view("()[]'\"`,;").find(c) == std::string_view::npos;
}

// The symbol token around byte offset p ("", when there is none).
inline std::string word_at(std::string_view text, std::size_t p) {
    std::size_t b = std::min(p, text.size());
    std::size_t e = b;
    while (b > 0 && sym_char(text[b - 1]))
        --b;
    while (e < text.size() && sym_char(text[e]))
        ++e;
    return std::string(text.substr(b, e - b));
}

struct Require {
    std::size_t begin = 0, end = 0; // byte range of the (require …) form
    std::string spec;
};

// Top-level-ish (require "x") forms; strings and comments are skipped.
inline std::vector<Require> find_requires(std::string_view s) {
    std::vector<Require> out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == ';') {
            while (i < s.size() && s[i] != '\n')
                ++i;
            continue;
        }
        if (s[i] == '"') {
            for (++i; i < s.size() && s[i] != '"'; ++i)
                if (s[i] == '\\')
                    ++i;
            continue;
        }
        if (s[i] != '(' || s.substr(i + 1, 8) != "require ")
            continue;
        std::size_t j = i + 9;
        while (j < s.size() && std::isspace(static_cast<unsigned char>(s[j])))
            ++j;
        if (j >= s.size() || s[j] != '"')
            continue;
        const std::size_t k = s.find('"', j + 1);
        if (k == std::string_view::npos)
            break;
        std::size_t e = k + 1;
        while (e < s.size() && s[e] != ')')
            ++e;
        out.push_back({i, std::min(e + 1, s.size()), std::string(s.substr(j + 1, k - j - 1))});
        i = e;
    }
    return out;
}

inline std::string project_root(std::string dir) {
    for (auto d = std::filesystem::path(dir); !d.empty(); d = d.parent_path()) {
        std::error_code ec;
        if (std::filesystem::exists(d / "aura.toml", ec))
            return d.string();
        if (d == d.parent_path())
            break;
    }
    return dir;
}

// Resolve a require spec for a plain file path: next to the requiring file,
// then the project root (aura.toml), then the runtime rule (CWD, AURA_PATH,
// the binary's lib/, std/). *extra_root* is the editor's workspace root.
// main.cpp's #5250 typecheck path shares this function with the server, so
// "unbound variable" means the same thing in the CLI, the REPL and the LSP.
inline std::optional<std::string> resolve(const std::string& from, const std::string& spec,
                                          std::string_view extra_root = {}) {
    const auto dir = std::filesystem::path(from).parent_path().string();
    const std::string base = dir.empty() ? std::string(".") : dir;
    if (!spec.empty() && spec.front() == '/')
        return aura::module_search::resolve(spec, base);
    std::vector<std::string> roots{base};
    if (!extra_root.empty())
        roots.emplace_back(extra_root);
    roots.push_back(project_root(base));
    for (const std::string& root : roots) {
        if (root.empty())
            continue;
        for (const std::string& cand : {root + "/" + spec, root + "/" + spec + ".aura"}) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(cand, ec))
                return normalize_path(cand);
        }
    }
    return aura::module_search::resolve(spec, base);
}

struct Document {
    std::string text;
    std::string uri;              // the client's spelling, echoed back on publish/definition
    std::uint64_t generation = 0; // #5545: bumped on every open so caches notice didChange
};

struct DocumentStore {
    std::unordered_map<std::string, Document> docs; // canonical key → document
    std::string root;                               // workspace/project root ("" = unknown)
    // #5545: open/close/didChange bump this. The workspace file-list cache
    // (Server) drops itself when the epoch moves, because a new require in an
    // open buffer changes the closure without touching a directory mtime.
    std::uint64_t docs_epoch = 0;

    static std::string key_of(std::string_view uri) {
        if (is_untitled_uri(uri))
            return percent_decode(uri);
        return normalize_path(uri_to_path(uri));
    }

    const Document* find(const std::string& key) const {
        const auto it = docs.find(key);
        return it == docs.end() ? nullptr : &it->second;
    }

    void open(std::string_view uri, std::string text) {
        const std::string key = key_of(uri);
        Document doc{std::move(text), std::string(uri), ++docs_epoch};
        docs.insert_or_assign(key, std::move(doc));
    }

    void close(const std::string& key) {
        docs.erase(key);
        ++docs_epoch;
    }

    // Disk identity. Open buffers win over the file; untitled has no bytes.
    FileStamp stamp_of(const std::string& key) const {
        FileStamp stamp;
        if (const Document* doc = find(key)) {
            stamp.exists = true;
            stamp.open = true;
            stamp.generation = doc->generation;
            return stamp;
        }
        if (key.starts_with("untitled:"))
            return stamp;
        std::error_code err;
        const auto mtime = std::filesystem::last_write_time(key, err);
        if (err)
            return stamp;
        const auto bytes = std::filesystem::file_size(key, err);
        if (err)
            return stamp;
        stamp.exists = true;
        stamp.mtime = mtime;
        stamp.bytes = bytes;
        return stamp;
    }

    struct DiskText {
        FileStamp stamp;
        std::string text;
    };

    // #5545: unopened files were read from disk on every text_of, and index_of
    // read them again to compare. The second references/rename on a large
    // tree is a stamp check plus the copy of the text it already holds.
    mutable std::unordered_map<std::string, DiskText> disk_text_;
    mutable LruKeys disk_lru_;

    void evict_disk_text(const std::string& keep) const {
        while (disk_lru_.order.size() > kDiskTextCap) {
            const std::string& cold = disk_lru_.order.back();
            if (cold == keep)
                break;
            const std::string victim = cold;
            disk_text_.erase(victim);
            disk_lru_.erase(victim);
        }
    }

    std::string text_of(const std::string& key) const {
        if (const auto* doc = find(key))
            return doc->text;
        if (key.starts_with("untitled:"))
            return {};
        const FileStamp stamp = stamp_of(key);
        if (!stamp.exists)
            return {};
        const auto cached = disk_text_.find(key);
        if (cached != disk_text_.end() && cached->second.stamp == stamp) {
            disk_lru_.touch(key);
            return cached->second.text;
        }
        auto text = read_file(key).value_or("");
        // A write that landed between the stamp and the read must not be
        // stored under the old stamp, or the next request would keep it.
        if (stamp_of(key) == stamp) {
            if (disk_text_.empty())
                disk_text_.reserve(kDiskTextCap * 2);
            disk_text_.insert_or_assign(key, DiskText{stamp, text});
            disk_lru_.touch(key);
            evict_disk_text(key);
        }
        return text;
    }

    // #5351: one DocIndex per document text. definition, hover, references,
    // completion, documentSymbol and the range requests each rebuilt the whole
    // index per request, so a 20k-line file paid the build again for every
    // keystroke-sized query. The cache returns the index diagnostics already
    // built and rebuilds it only when the text actually changed; comparing the
    // text costs a memcmp, the build costs milliseconds.
    // #5545: the map used to keep every file ever indexed. The LRU drops the
    // cold ones. Open buffers stay: the editor's file is the one a keystroke
    // will ask for again, and evicting it would rebuild on the next hover.
    mutable std::unordered_map<std::string, DocIndex> index_cache_;
    mutable LruKeys index_lru_;

    void evict_cached_indexes(const std::string& keep) const {
        while (index_lru_.order.size() > kIndexCacheCap) {
            std::string victim;
            bool have_victim = false;
            for (auto cursor = index_lru_.order.rbegin(); cursor != index_lru_.order.rend();
                 ++cursor) {
                if (*cursor == keep || docs.contains(*cursor))
                    continue;
                victim = *cursor;
                have_victim = true;
                break;
            }
            if (!have_victim)
                break;
            index_cache_.erase(victim);
            index_lru_.erase(victim);
        }
    }

    const DocIndex& index_of(const std::string& key) const {
        // reserve once, while nothing holds a reference into the map. A later
        // rehash would dangle the DocIndex& callers keep across the next call.
        if (index_cache_.empty())
            index_cache_.reserve(kIndexCacheCap * 2);
        if (const Document* open = find(key)) {
            const auto found = index_cache_.find(key);
            if (found != index_cache_.end() && found->second.text == open->text) {
                index_lru_.touch(key);
                return found->second;
            }
            const auto placed = index_cache_.insert_or_assign(key, DocIndex::build(open->text));
            index_lru_.touch(key);
            evict_cached_indexes(key);
            return placed.first->second;
        }
        const std::string text = text_of(key);
        const auto found = index_cache_.find(key);
        if (found != index_cache_.end() && found->second.text == text) {
            index_lru_.touch(key);
            return found->second;
        }
        const auto placed = index_cache_.insert_or_assign(key, DocIndex::build(text));
        index_lru_.touch(key);
        evict_cached_indexes(key);
        return placed.first->second;
    }

    // The URI a client should see for this key: the original spelling for an
    // open document, a fresh file:// URI otherwise.
    std::string uri_of(const std::string& key) const {
        if (const auto* d = find(key))
            return d->uri;
        return path_to_uri(key);
    }

    std::string base_dir(const std::string& key) const {
        if (key.starts_with("untitled:"))
            return root.empty() ? std::string(".") : root;
        const auto dir = std::filesystem::path(key).parent_path().string();
        return dir.empty() ? std::string(".") : dir;
    }

    // Resolve a require spec: next to the requiring file, then the project
    // root (aura.toml), then the runtime rule. Untitled buffers have no
    // directory of their own, so they search from the workspace root.
    std::optional<std::string> resolve(const std::string& from_key, const std::string& spec) const {
        if (from_key.starts_with("untitled:"))
            return lsp_4911::resolve((root.empty() ? std::string(".") : root) + "/untitled.aura",
                                     spec);
        return lsp_4911::resolve(from_key, spec);
    }

    // Collect `key` and its requires, dependencies first (post-order, each
    // file once): a required module's defines must precede the top-level
    // uses in the requiring file, as at runtime.
    //
    // #5545: dependents() calls collect once per workspace file per request.
    // The walk itself does not change until one of those files does, so the
    // post-order list is remembered with the stamp of every file in it. A
    // cycle still terminates (collect_walk's seen set); only the depth-0
    // result is stored, which is the closure a fresh walk would produce.
    struct ClosureMemo {
        std::vector<std::string> order;
        std::vector<FileStamp> stamps;
    };
    mutable std::unordered_map<std::string, ClosureMemo> closure_memo_;

    void collect_walk(const std::string& key, std::vector<std::string>& order,
                      std::unordered_set<std::string>& seen, int depth) const {
        if (depth > 32 || !seen.insert(key).second)
            return;
        for (auto& required : find_requires(text_of(key)))
            if (auto resolved = resolve(key, required.spec))
                collect_walk(*resolved, order, seen, depth + 1);
        order.push_back(key);
    }

    bool closure_fresh(const ClosureMemo& memo) const {
        if (memo.order.size() != memo.stamps.size())
            return false;
        for (std::size_t index = 0; index < memo.order.size(); ++index)
            if (stamp_of(memo.order[index]) != memo.stamps[index])
                return false;
        return true;
    }

    std::vector<std::string> cached_closure(const std::string& key) const {
        const auto found = closure_memo_.find(key);
        if (found != closure_memo_.end() && closure_fresh(found->second))
            return found->second.order;
        std::vector<std::string> order;
        std::unordered_set<std::string> seen;
        collect_walk(key, order, seen, 0);
        if (closure_memo_.size() >= kClosureMemoCap)
            closure_memo_.clear();
        ClosureMemo memo;
        memo.order = order;
        memo.stamps.reserve(order.size());
        for (const auto& file : order)
            memo.stamps.push_back(stamp_of(file));
        closure_memo_.insert_or_assign(key, std::move(memo));
        return order;
    }

    void collect(const std::string& key, std::vector<std::string>& order,
                 std::unordered_set<std::string>& seen, int depth = 0) const {
        if (depth > 32 || !seen.insert(key).second)
            return;
        if (depth == 0) {
            const std::vector<std::string> closure = cached_closure(key);
            for (const auto& file : closure) {
                if (file == key)
                    continue;
                if (seen.insert(file).second)
                    order.push_back(file);
            }
            order.push_back(key);
            return;
        }
        for (auto& required : find_requires(text_of(key)))
            if (auto resolved = resolve(key, required.spec))
                collect(*resolved, order, seen, depth + 1);
        order.push_back(key);
    }
};

} // namespace lsp_4911

#endif // AURA_LSP_DOCUMENT_STORE_INC
