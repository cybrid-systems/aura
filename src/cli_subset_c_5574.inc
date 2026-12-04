// Issue #5574 (v0.3.8): aura --emit-c --no-runtime [--freestanding]
// [--no-line] [--check-only] [--bridge LIB] [--prefix PFX] prog.aura [out.c]
//
// The statically typed subset goes to plain C17 without libaura_rt. The
// checker and emitter live in src/compiler/subset_c.ixx; this file only
// reads arguments, prints diagnostics (text or --error-format=json) and
// writes the outputs. Nothing is written unless every check passes, and a
// failed run leaves existing outputs untouched.
namespace cli_subset_c_5574 {

[[nodiscard]] inline bool wants_no_runtime(int argc, char** argv) {
    for (int i = 1; i < argc; ++i)
        if (std::string_view(argv[i]) == "--no-runtime")
            return true;
    return false;
}

inline void usage() {
    std::println(std::cerr,
                 "usage: aura --emit-c --no-runtime [--freestanding] [--no-line] [--check-only]\n"
                 "                    [--bridge LIB.so] [--prefix PFX] prog.aura [out.c]\n"
                 "  writes out.c, out.h and out.map.json (default: prog.c beside prog.aura)\n"
                 "  rules: docs/subset-c.md");
}

[[nodiscard]] inline bool write_atomic(const std::string& path, std::string_view text) {
    const std::string temp = path + ".tmp." + std::to_string(static_cast<long long>(::getpid()));
    {
        std::ofstream out(temp, std::ios::binary);
        if (!out) {
            std::println(std::cerr, "error: cannot open '{}' for write", temp);
            return false;
        }
        out << text;
        out.close();
        if (!out) {
            std::println(std::cerr, "error: write to '{}' failed", temp);
            ::unlink(temp.c_str());
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        std::println(std::cerr, "error: cannot replace '{}': {}", path, ec.message());
        ::unlink(temp.c_str());
        return false;
    }
    return true;
}

inline int run(int argc, char** argv) {
    namespace sc = aura::compiler::subset_c;
    sc::Options opt;
    bool check_only = false;
    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "--emit-c" || a == "--no-runtime" || a == "--quiet")
            continue;
        if (a == "--freestanding") {
            opt.freestanding = true;
        } else if (a == "--no-line") {
            opt.line_directives = false;
        } else if (a == "--check-only") {
            check_only = true;
        } else if (a == "--bridge" || a.starts_with("--bridge=")) {
            if (a == "--bridge") {
                if (i + 1 >= argc) {
                    std::println(std::cerr, "error: --bridge needs the shared library path");
                    return 1;
                }
                opt.bridge_library = argv[++i];
            } else {
                opt.bridge_library = std::string(a.substr(9));
            }
        } else if (a == "--prefix" || a.starts_with("--prefix=")) {
            // #5765: prepended to exported functions and struct typedefs
            if (a == "--prefix") {
                if (i + 1 >= argc) {
                    std::println(std::cerr, "error: --prefix needs a C name prefix, e.g. mb_");
                    return 1;
                }
                opt.prefix = argv[++i];
            } else {
                opt.prefix = std::string(a.substr(9));
            }
        } else if (a == "--error-format") {
            // --emit-c dispatches before main's global pre-scan runs
            if (i + 1 < argc)
                g_diag_json = std::string_view(argv[++i]) == "json";
        } else if (a.starts_with("--error-format=")) {
            g_diag_json = a.substr(15) == "json";
        } else if (a.starts_with("--")) {
            std::println(std::cerr, "error: unknown option '{}' for --emit-c --no-runtime", a);
            usage();
            return 1;
        } else {
            positional.emplace_back(a);
        }
    }
    if (positional.empty() || positional.size() > 2) {
        usage();
        return 1;
    }
    const std::string src_path = positional[0];
    std::string source;
    {
        std::ifstream in(src_path, std::ios::binary);
        if (!in) {
            std::println(std::cerr, "error: cannot read '{}'", src_path);
            return 1;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        source = ss.str();
    }
    std::filesystem::path c_path = positional.size() == 2
                                       ? std::filesystem::path(positional[1])
                                       : std::filesystem::path(src_path).replace_extension(".c");
    if (c_path.extension() != ".c") {
        std::println(std::cerr, "error: output '{}' must end in .c", c_path.string());
        return 1;
    }
    if (std::filesystem::path(src_path) == c_path) {
        std::println(std::cerr, "error: output would overwrite the source");
        return 1;
    }
    auto h_path = c_path;
    h_path.replace_extension(".h");
    auto map_path = c_path;
    map_path.replace_extension(".map.json");
    auto bridge_path = c_path;
    bridge_path.replace_extension(".bridge.aura");
    opt.source_path = src_path;
    opt.header_name = h_path.filename().string();
    opt.c_name = c_path.filename().string();

    const auto result = sc::compile(source, opt);
    if (!result.ok()) {
        const auto file_id = aura::diag::register_source_file(src_path, source);
        for (const auto& d : result.diagnostics) {
            const std::string msg = std::format("[{} {}] {}", d.rule, sc::rule_title(d.rule),
                                                d.message);
            aura::diag::SourceLocation loc;
            loc.line = d.line;
            loc.column = d.column;
            loc.file_id = file_id;
            aura::diag::Diagnostic diag{aura::diag::ErrorKind::TypeError, msg, loc};
            diag.suggestion = "see docs/subset-c.md#" + d.rule;
            if (!emit_diag_json(diag, source))
                std::println(std::cerr, "{}:{}:{}: error[{} {}]: {}", src_path, d.line, d.column,
                             d.rule, sc::rule_title(d.rule), d.message);
        }
        std::println(std::cerr, "error: {} is not in the no-runtime subset ({} violation(s)); no "
                                "C was written",
                     src_path, result.diagnostics.size());
        return 1;
    }
    if (check_only) {
        std::println("subset check passed: {}", src_path);
        return 0;
    }
    if (!write_atomic(h_path.string(), result.header) ||
        !write_atomic(map_path.string(), result.map_json) ||
        (!opt.bridge_library.empty() && !write_atomic(bridge_path.string(), result.bridge)) ||
        !write_atomic(c_path.string(), result.c_source))
        return 1;
    std::println("emitted C: {} {} {}{}", c_path.string(), h_path.string(), map_path.string(),
                 opt.bridge_library.empty() ? "" : " " + bridge_path.string());
    return 0;
}

} // namespace cli_subset_c_5574
