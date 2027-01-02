// Issue #5574 (v0.3.8): statically typed Aura subset → plain C17, no runtime.
//
// `aura --emit-c --no-runtime prog.aura` runs this module instead of the
// libaura_rt emitter (aot_c_emit.ixx). The input is ordinary Aura source
// that also runs in the interpreter through lib/std/csub.aura; the subset
// rules are in docs/subset-c.md (#5575) and every refusal names one of
// them (#5576). Output, all or nothing:
//
//   <stem>.c         the implementation; no aura_* runtime symbol, no GC,
//                    no boxing; memory comes only from regions (#5577)
//   <stem>.h         self-contained header: structs (#5578), exported
//                    prototypes (#5579), usable from C17 and C++ extern "C"
//   <stem>.map.json  C line -> Aura line/column/contract map (#5629)
//
// The reader reuses aura.parser.lexer for tokens and positions. It builds
// its own small tree instead of a FlatAST: the subset needs exact
// `file:line:col` for every refusal and never evaluates anything, so the
// dynamic AST, macro expansion and the evaluator stay out of this path.
// Optional modes: --freestanding (#5580) and a std/ffi bridge for calls
// from the Aura runtime (#5581).

module;
#include "core/scale_constants.hh"

#include <cstddef>
#include <cstdint>

export module aura.compiler.subset_c;

import std;
import aura.parser.lexer;

namespace aura::compiler::subset_c {

// This TU is a recursive C emitter: aggregate result/AST types, tree walks,
// and short C-shaped locals. The module gate treats every new key as zero,
// so the structural checks are suppressed here instead of baselined.
// NOLINTBEGIN(readability-identifier-length, misc-no-recursion,
// misc-non-private-member-variables-in-classes, bugprone-easily-swappable-parameters,
// bugprone-signed-bitwise, bugprone-unchecked-optional-access,
// cppcoreguidelines-pro-bounds-pointer-arithmetic, misc-const-correctness,
// misc-explicit-constructor, modernize-loop-convert, modernize-raw-string-literal,
// performance-faster-string-find, performance-prefer-single-char-overloads,
// performance-no-automatic-move)

export struct Diagnostic {
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    std::string rule;
    std::string message;
};

export struct Options {
    std::string source_path = "<stdin>"; // shown in #line and in the map
    std::string header_name = "out.h";   // the .c includes this name
    std::string c_name = "out.c";        // recorded in the map
    bool freestanding = false;           // #5580: no libc at all
    bool line_directives = true;         // #5629: #line back to the .aura
    std::string bridge_library;          // #5581: non-empty -> std/ffi bridge
    std::string prefix;                  // #5765: --prefix, prepended to exported C names
    // #5771: worst-case region buffer bytes on the C stack along any call
    // chain (S022 above it); 0 = no budget
    std::uint64_t max_stack = 0;
    // #5770: the subset files being read through (require "./m"), outermost
    // first, so a require cycle is a diagnostic instead of a loop
    std::vector<std::string> import_stack;
};

export struct Result {
    std::vector<Diagnostic> diagnostics;
    std::string c_source;
    std::string header;
    std::string map_json;
    std::string bridge;
    std::size_t diagnostic_total = 0; // #5768: every violation, also past the cap of 50
    [[nodiscard]] bool ok() const noexcept { return diagnostics.empty(); }
};

// Rule ids are stable: docs/subset-c.md and tests/subset_c/neg/*.aura cite
// them. Never renumber; retire an id instead.
export [[nodiscard]] std::string_view rule_title(std::string_view rule) noexcept {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 23> kRules{{
        {"S001", "syntax"},
        {"S002", "forbidden-form"},
        {"S003", "unknown-name"},
        {"S004", "missing-signature"},
        {"S005", "dynamic-type"},
        {"S006", "type-mismatch"},
        {"S007", "implicit-coercion"},
        {"S008", "heap-object"},
        {"S009", "closure"},
        {"S010", "region-escape-return"},
        {"S011", "region-escape-scope"},
        {"S012", "region-escape-store"},
        {"S013", "pointer-rebind"},
        {"S014", "region-use"},
        {"S015", "non-tail-loop"},
        {"S016", "c-abi"},
        {"S017", "runtime-boundary"},
        {"S018", "top-level"},
        {"S019", "struct-definition"},
        {"S020", "const-write"},
        {"S021", "arity"},
        {"S022", "region-capacity"},
        {"S023", "aggregate-copy"},
    }};
    for (const auto& [id, title] : kRules)
        if (id == rule)
            return title;
    return "unknown";
}

namespace detail {

    // ── Reader ──────────────────────────────────────────────────────────────

    enum class NK : std::uint8_t { List, Sym, Int, Float, Bool, Other };

    struct Node {
        NK kind = NK::Other;
        std::string text;
        std::int64_t ival = 0;
        double fval = 0.0;
        bool bval = false;
        std::uint32_t line = 0;
        std::uint32_t column = 0;
        std::vector<Node> kids;
        std::string str; // #5770: a string literal's contents (kind Other, text "string")
        // Native 64-bit literals: a 0x... hex literal, or a decimal literal
        // above INT64_MAX (up to 2^64-1). bits holds the 64-bit pattern and
        // text the spelling as written.
        bool hex = false;
        bool big = false;
        std::uint64_t bits = 0;

        [[nodiscard]] bool is_sym(std::string_view s) const noexcept {
            return kind == NK::Sym && text == s;
        }
        [[nodiscard]] bool is_list() const noexcept { return kind == NK::List; }
        [[nodiscard]] std::string_view head() const noexcept {
            if (kind != NK::List || kids.empty() || kids.front().kind != NK::Sym)
                return {};
            return kids.front().text;
        }
    };

    [[nodiscard]] std::string unparse(const Node& n) {
        switch (n.kind) {
            case NK::Sym:
            case NK::Other:
                return n.text;
            case NK::Int:
                return n.hex || n.big ? n.text : std::to_string(n.ival);
            case NK::Float:
                return n.text;
            case NK::Bool:
                return n.bval ? "#t" : "#f";
            case NK::List: {
                std::string out = "(";
                for (std::size_t i = 0; i < n.kids.size(); ++i) {
                    if (i != 0)
                        out += ' ';
                    out += unparse(n.kids[i]);
                }
                out += ')';
                return out;
            }
        }
        return {};
    }

    class Reader {
    public:
        explicit Reader(std::string_view src)
            : lex_(src) {}

        // Returns false after the first syntax error (positions after it are
        // meaningless); `err` then holds the diagnostic.
        bool read_all(std::vector<Node>& out, Diagnostic& err) {
            while (true) {
                const auto tok = lex_.peek();
                if (tok.kind == aura::parser::TokenKind::EndOfFile)
                    return true;
                Node n;
                if (!read(n, err))
                    return false;
                out.push_back(std::move(n));
            }
        }

    private:
        bool fail(Diagnostic& err, const aura::parser::Token& t, std::string msg) {
            err.line = t.line;
            err.column = t.column;
            err.rule = "S001";
            err.message = std::move(msg);
            return false;
        }

        bool read(Node& n, Diagnostic& err) {
            using aura::parser::TokenKind;
            const auto tok = lex_.consume();
            n.line = tok.line;
            n.column = tok.column;
            switch (tok.kind) {
                case TokenKind::LParen: {
                    n.kind = NK::List;
                    while (true) {
                        const auto next = lex_.peek();
                        if (next.kind == TokenKind::RParen) {
                            lex_.consume();
                            return true;
                        }
                        if (next.kind == TokenKind::EndOfFile)
                            return fail(err, tok, "unclosed '('");
                        Node kid;
                        if (!read(kid, err))
                            return false;
                        n.kids.push_back(std::move(kid));
                    }
                }
                case TokenKind::RParen:
                    return fail(err, tok, "unexpected ')'");
                case TokenKind::Identifier:
                    n.kind = NK::Sym;
                    n.text = std::string(tok.text);
                    return true;
                case TokenKind::Integer: {
                    n.kind = NK::Int;
                    n.text = std::string(tok.text);
                    // A 0x... literal is lexed as the integer 0 followed by
                    // an identifier x...; join them when they are adjacent.
                    if (tok.text == "0" || tok.text == "-0") {
                        const auto nx = lex_.peek();
                        const bool adjacent =
                            nx.kind == TokenKind::Identifier && !nx.quoted && nx.line == tok.line &&
                            nx.column == tok.column + static_cast<std::uint32_t>(tok.text.size());
                        if (adjacent && nx.text.size() >= 1 &&
                            (nx.text.front() == 'x' || nx.text.front() == 'X')) {
                            lex_.consume();
                            const std::string_view hd = nx.text.substr(1);
                            std::uint64_t hv = 0;
                            const auto [hp, hec] =
                                std::from_chars(hd.data(), hd.data() + hd.size(), hv, 16);
                            if (hd.empty() || hec != std::errc{} || hp != hd.data() + hd.size())
                                return fail(err, tok,
                                            std::format("hex literal '{}{}' is not a 64-bit value",
                                                        tok.text, nx.text));
                            n.hex = true;
                            n.text = std::string(tok.text) + std::string(nx.text);
                            if (tok.text.front() == '-')
                                hv = std::uint64_t{0} - hv;
                            n.bits = hv;
                            n.ival = static_cast<std::int64_t>(hv);
                            return true;
                        }
                    }
                    std::string_view digits = tok.text;
                    if (!digits.empty() && digits.front() == '+')
                        digits.remove_prefix(1);
                    std::int64_t v = 0;
                    const auto* first = digits.data();
                    const auto* last = digits.data() + digits.size();
                    const auto [ptr, ec] = std::from_chars(first, last, v);
                    if (ec == std::errc::result_out_of_range && ptr == last && !digits.empty() &&
                        digits.front() != '-') {
                        std::uint64_t uv = 0;
                        const auto [up, uec] = std::from_chars(first, last, uv);
                        if (uec == std::errc{} && up == last) {
                            n.big = true;
                            n.bits = uv;
                            n.ival = static_cast<std::int64_t>(uv);
                            return true;
                        }
                    }
                    if (ec != std::errc{} || ptr != last)
                        return fail(
                            err, tok,
                            std::format("integer literal '{}' is not a 64-bit Int", tok.text));
                    n.ival = v;
                    n.bits = static_cast<std::uint64_t>(v);
                    return true;
                }
                case TokenKind::Float: {
                    n.kind = NK::Float;
                    n.text = std::string(tok.text);
                    double v = 0.0;
                    const auto* first = tok.text.data();
                    const auto* last = tok.text.data() + tok.text.size();
                    const auto [ptr, ec] = std::from_chars(first, last, v);
                    if (ec != std::errc{} || ptr != last || !std::isfinite(v))
                        return fail(
                            err, tok,
                            std::format("float literal '{}' is not a finite double", tok.text));
                    n.fval = v;
                    return true;
                }
                case TokenKind::Bool:
                    n.kind = NK::Bool;
                    n.bval = tok.text == "1";
                    n.text = n.bval ? "#t" : "#f";
                    return true;
                case TokenKind::String:
                    n.kind = NK::Other;
                    n.text = "string";
                    n.str = std::string(tok.text);
                    if (n.str.size() >= 2 && n.str.front() == '"' && n.str.back() == '"')
                        n.str = n.str.substr(1, n.str.size() - 2);
                    return true;
                case TokenKind::Quote:
                case TokenKind::QuasiQuote:
                case TokenKind::Unquote:
                case TokenKind::UnquoteSplicing: {
                    n.kind = NK::Other;
                    n.text = "quote";
                    Node quoted;
                    return read(quoted, err);
                }
                case TokenKind::HashLParen: {
                    n.kind = NK::Other;
                    n.text = "vector";
                    int depth = 1;
                    while (depth > 0) {
                        const auto t = lex_.consume();
                        if (t.kind == TokenKind::EndOfFile)
                            return fail(err, tok, "unclosed '#('");
                        if (t.kind == TokenKind::LParen || t.kind == TokenKind::HashLParen)
                            ++depth;
                        else if (t.kind == TokenKind::RParen)
                            --depth;
                    }
                    return true;
                }
                case TokenKind::Character:
                    n.kind = NK::Other;
                    n.text = "character";
                    return true;
                case TokenKind::Dot:
                case TokenKind::Ellipsis:
                    n.kind = NK::Other;
                    n.text = std::string(tok.text);
                    return true;
                case TokenKind::EndOfFile:
                    return fail(err, tok, "unexpected end of input");
                case TokenKind::Error:
                    return fail(err, tok, std::format("cannot read '{}'", tok.text));
            }
            return fail(err, tok, "cannot read token");
        }

        aura::parser::Lexer lex_;
    };

    // ── Types ───────────────────────────────────────────────────────────────

    enum class TK : std::uint8_t { Error, Int, Float, Bool, Void, Struct, Array, Ptr, Region, Fn };

    struct Ty {
        TK kind = TK::Error;
        std::string name;               // Struct
        std::shared_ptr<const Ty> elem; // Array / Ptr
        std::int64_t len = 0;           // Array
        bool is_const = false;          // Ptr: (ConstPtr T)
        std::vector<Ty> params;         // Fn
        std::shared_ptr<const Ty> ret;  // Fn
        // #5770: a fixed-width storage Int (U8 U16 U32 I8 I16 I32): only a
        // struct field or an array element. Its value is a plain Int.
        // width 64 marks the native value types U64 / I64.
        std::uint8_t width = 0; // bits; 0 = the 62-bit Int
        bool is_signed = false; // I8 I16 I32

        [[nodiscard]] static Ty of(TK k) {
            Ty t;
            t.kind = k;
            return t;
        }
        [[nodiscard]] static Ty ptr(Ty to, bool c) {
            Ty t;
            t.kind = TK::Ptr;
            t.is_const = c;
            t.elem = std::make_shared<const Ty>(std::move(to));
            return t;
        }
        [[nodiscard]] bool is(TK k) const noexcept { return kind == k; }
        [[nodiscard]] bool narrow() const noexcept {
            return kind == TK::Int && width != 0 && width < 64;
        }
        // Native 64-bit value types U64 / I64 (uint64_t / int64_t in C).
        [[nodiscard]] bool wide64() const noexcept { return kind == TK::Int && width == 64; }
        [[nodiscard]] bool unsigned64() const noexcept { return wide64() && !is_signed; }
        [[nodiscard]] bool scalar() const noexcept {
            return kind == TK::Int || kind == TK::Float || kind == TK::Bool;
        }
        [[nodiscard]] bool pointer_like() const noexcept { return kind == TK::Ptr; }
        [[nodiscard]] bool carries_region() const noexcept {
            return kind == TK::Ptr || kind == TK::Region;
        }
    };

    [[nodiscard]] std::string show(const Ty& t) {
        switch (t.kind) {
            case TK::Error:
                return "<error>";
            case TK::Int:
                return t.width == 0 ? std::string("Int")
                                    : std::format("{}{}", t.is_signed ? 'I' : 'U', t.width);
            case TK::Float:
                return "Float";
            case TK::Bool:
                return "Bool";
            case TK::Void:
                return "Void";
            case TK::Region:
                return "Region";
            case TK::Struct:
                return t.name;
            case TK::Array:
                return std::format("(Array {} {})", show(*t.elem), t.len);
            case TK::Ptr:
                return std::format("({} {})", t.is_const ? "ConstPtr" : "Ptr", show(*t.elem));
            case TK::Fn: {
                std::string out = "(Fn (";
                for (std::size_t i = 0; i < t.params.size(); ++i) {
                    if (i != 0)
                        out += ' ';
                    out += show(t.params[i]);
                }
                out += ") " + show(*t.ret) + ")";
                return out;
            }
        }
        return "?";
    }

    [[nodiscard]] bool same(const Ty& a, const Ty& b) {
        return show(a) == show(b);
    }

    // #5770: what reading a slot of type t yields (a fixed-width Int reads
    // as Int) and the C helper that range-checks a store into it.
    [[nodiscard]] Ty value_ty(const Ty& t) {
        return t.narrow() ? Ty::of(TK::Int) : t;
    }
    [[nodiscard]] std::string narrow_store(const Ty& t, const std::string& v) {
        if (!t.narrow())
            return v;
        return std::format("aura_sub_{}{}({})", t.is_signed ? 'i' : 'u', t.width, v);
    }
    [[nodiscard]] std::string narrow_load(const Ty& t, const std::string& lv) {
        return t.narrow() ? std::format("((int64_t){})", lv) : lv;
    }

    // `from` may be passed where `to` is expected: equal, or (Ptr T) where
    // (ConstPtr T) is expected.
    [[nodiscard]] bool assignable(const Ty& to, const Ty& from) {
        if (same(to, from))
            return true;
        if (to.kind == TK::Ptr && from.kind == TK::Ptr && to.is_const && !from.is_const)
            return same(*to.elem, *from.elem);
        return false;
    }

    struct Field {
        std::string name;
        Ty ty;
        std::uint32_t line = 0;
        std::uint32_t column = 0;
        std::uint64_t offset = 0; // LP64 layout
        std::string c_name;       // '-' -> '_'
    };

    struct Struct {
        std::string name;
        std::string c_name; // #5765: the prefix + name (the C typedef)
        std::vector<Field> fields;
        std::uint32_t line = 0;
        std::uint32_t column = 0;
        std::uint64_t size = 0;
        std::uint64_t align = 1;
        bool has_pointer = false;
        bool laid_out = false;
        bool field_errors = false;
        // #5770: defined by a required subset module; its header has the C
        // definition, so this file includes that header instead
        bool imported = false;
    };

    // ── Provenance: which regions a pointer may point into ──────────────────

    struct RegionInfo {
        int depth = 0;     // 0 = caller-owned (parameter); >0 = with-region nesting
        std::string label; // for messages
        // #5771: a with-region of this function: its literal capacity, the
        // allocs that run exactly once on entry (straight-line code) and the
        // bytes they take with aura_sub_alloc's alignment rule
        std::uint64_t cap = 0;
        std::uint64_t used = 0;
        std::set<const Node*> straight;
        bool overflowed = false;
    };

    using Prov = std::vector<int>; // sorted region ids

    [[nodiscard]] Prov prov_union(const Prov& a, const Prov& b) {
        Prov out;
        std::ranges::set_union(a, b, std::back_inserter(out));
        return out;
    }

    [[nodiscard]] bool prov_subset(const Prov& small, const Prov& big) {
        return std::ranges::includes(big, small);
    }

    // ── C keywords and reserved names for exported symbols (#5579, #5765) ──

    // Where a name lands in C: a member lives inside its struct, so only
    // keywords and macros can break it; a struct typedef or an exported
    // function is an ordinary file-scope identifier that also must not shadow a
    // standard library function or type (the hosted trap calls abort(); a
    // freestanding compiler calls memset/memcpy on its own).
    enum class NameUse : std::uint8_t { Field, Struct, Export };

    [[nodiscard]] bool c_reserved(std::string_view s, NameUse use) noexcept {
        // C17 + C23 keywords, C++ keywords (the header is included from C++),
        // and main
        static constexpr auto kWords = std::to_array<std::string_view>(
            {"auto", "break", "case", "char", "const", "continue", "default", "do", "double",
             "else", "enum", "extern", "float", "for", "goto", "if", "inline", "int", "long",
             "register", "restrict", "return", "short", "signed", "sizeof", "static", "struct",
             "switch", "typedef", "union", "unsigned", "void", "volatile", "while", "main",
             // C23
             "alignas", "alignof", "bool", "constexpr", "false", "nullptr", "static_assert",
             "thread_local", "true", "typeof", "typeof_unqual",
             // C++
             "and", "and_eq", "asm", "bitand", "bitor", "catch", "char8_t", "char16_t", "char32_t",
             "class", "co_await", "co_return", "co_yield", "compl", "concept", "consteval",
             "constinit", "const_cast", "decltype", "delete", "dynamic_cast", "explicit", "export",
             "friend", "mutable", "namespace", "new", "noexcept", "not", "not_eq", "operator", "or",
             "or_eq", "private", "protected", "public", "reinterpret_cast", "requires",
             "static_cast", "template", "this", "throw", "try", "typeid", "typename", "using",
             "virtual", "wchar_t", "xor", "xor_eq",
             // standard macros a member or a name would collide with
             "NULL", "errno", "assert", "offsetof", "EOF", "BUFSIZ", "FILENAME_MAX", "EXIT_SUCCESS",
             "EXIT_FAILURE", "RAND_MAX", "MB_CUR_MAX", "CHAR_BIT", "SIZE_MAX", "PTRDIFF_MIN",
             "PTRDIFF_MAX", "HUGE_VAL", "INFINITY", "NAN", "stdin", "stdout", "stderr", "setjmp",
             "va_start", "va_arg", "va_end", "va_copy", "noreturn", "complex", "imaginary", "isnan",
             "isinf", "signbit", "fpclassify", "EDOM", "ERANGE", "EILSEQ", "unreachable",
             // standard types
             "size_t", "ptrdiff_t", "max_align_t", "va_list", "FILE", "fpos_t", "div_t", "ldiv_t",
             "lldiv_t", "jmp_buf", "sig_atomic_t", "time_t", "clock_t", "mbstate_t", "wint_t",
             "intmax_t", "uintmax_t", "intptr_t", "uintptr_t", "nullptr_t"});
        // standard library functions: file-scope names only
        static constexpr auto kFunctions = std::to_array<std::string_view>(
            {"abort",   "exit",     "_Exit",    "atexit",   "quick_exit",    "at_quick_exit",
             "malloc",  "calloc",   "realloc",  "free",     "aligned_alloc", "memset",
             "memcpy",  "memmove",  "memcmp",   "memchr",   "strlen",        "strcpy",
             "strncpy", "strcat",   "strncat",  "strcmp",   "strncmp",       "strchr",
             "strrchr", "strstr",   "strtok",   "strerror", "strtol",        "strtoll",
             "strtoul", "strtoull", "strtod",   "strtof",   "atoi",          "atol",
             "atoll",   "atof",     "abs",      "labs",     "llabs",         "div",
             "ldiv",    "lldiv",    "rand",     "srand",    "qsort",         "bsearch",
             "getenv",  "system",   "printf",   "fprintf",  "sprintf",       "snprintf",
             "puts",    "putchar",  "getchar",  "fopen",    "fclose",        "fread",
             "fwrite",  "fflush",   "fgets",    "fputs",    "scanf",         "sscanf",
             "perror",  "remove",   "rename",   "longjmp",  "signal",        "raise",
             "time",    "clock",    "difftime", "mktime",   "sqrt",          "pow",
             "exp",     "log",      "sin",      "cos",      "tan",           "floor",
             "ceil",    "fabs",     "fmod",     "round",    "trunc",         "fmin",
             "fmax"});
        for (const auto w : kWords)
            if (w == s)
                return true;
        // reserved spellings: aura_ (the generator's own), any "__", "_Upper",
        // and the <stdint.h> / <limits.h> families
        if (s.starts_with("aura_") || s.find("__") != std::string_view::npos ||
            (s.size() > 1 && s[0] == '_' && std::isupper(static_cast<unsigned char>(s[1])) != 0))
            return true;
        // INT8_MAX, UINT_LEAST16_MIN, INTMAX_C, LLONG_WIDTH, DBL_MAX, ...
        const auto upper_macro = [&](std::string_view stem) {
            if (!s.starts_with(stem))
                return false;
            auto mid = s.substr(stem.size());
            bool tail = false;
            for (const std::string_view suf : {"_MAX", "_MIN", "_C", "_WIDTH", "_EPSILON", "_DIG"})
                if (mid.ends_with(suf)) {
                    mid.remove_suffix(suf.size());
                    tail = true;
                    break;
                }
            if (!tail)
                return false;
            if (mid.starts_with("_LEAST") || mid.starts_with("_FAST"))
                mid.remove_prefix(mid.starts_with("_LEAST") ? 6 : 5);
            if (mid == "MAX" || mid == "PTR")
                return true;
            return std::ranges::all_of(
                mid, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
        };
        if (upper_macro("INT") || upper_macro("UINT") || upper_macro("SCHAR") ||
            upper_macro("UCHAR") || upper_macro("CHAR") || upper_macro("SHRT") ||
            upper_macro("USHRT") || upper_macro("LONG") || upper_macro("ULONG") ||
            upper_macro("LLONG") || upper_macro("ULLONG") || upper_macro("FLT") ||
            upper_macro("DBL") || upper_macro("LDBL") || upper_macro("WCHAR") ||
            upper_macro("WINT") || upper_macro("SIG_ATOMIC"))
            return true;
        // [u]int{8,16,32,64}_t, [u]int_least*_t, [u]int_fast*_t
        if (s.ends_with("_t")) {
            auto core = s.substr(0, s.size() - 2);
            if (core.starts_with("u"))
                core.remove_prefix(1);
            if (core.starts_with("int")) {
                core.remove_prefix(3);
                if (core.starts_with("_least") || core.starts_with("_fast"))
                    core.remove_prefix(core.starts_with("_least") ? 6 : 5);
                if (core == "8" || core == "16" || core == "32" || core == "64")
                    return true;
            }
        }
        if (use != NameUse::Field)
            for (const auto w : kFunctions)
                if (w == s)
                    return true;
        return false;
    }

    [[nodiscard]] bool c_identifier(std::string_view s) noexcept {
        if (s.empty())
            return false;
        if (std::isdigit(static_cast<unsigned char>(s[0])) != 0)
            return false;
        return std::ranges::all_of(
            s, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; });
    }

    // Aura spelling -> C identifier. Exported names only map '-' to '_' and
    // must then be valid (S016); internal names are fully sanitized.
    [[nodiscard]] std::string export_spelling(std::string_view aura) {
        std::string out(aura);
        std::ranges::replace(out, '-', '_');
        return out;
    }

    [[nodiscard]] std::string sanitize(std::string_view aura) {
        std::string out;
        out.reserve(aura.size());
        for (const char c : aura) {
            if (std::isalnum(static_cast<unsigned char>(c)) != 0)
                out.push_back(c);
            else if (c == '?')
                out += "_p";
            else if (c == '!')
                out += "_x";
            else
                out.push_back('_');
        }
        if (out.empty() || std::isdigit(static_cast<unsigned char>(out[0])) != 0)
            out.insert(out.begin(), 'v');
        return out;
    }

    [[nodiscard]] std::string json_escape(std::string_view s) {
        std::string out;
        out.reserve(s.size() + 2);
        for (const char c : s) {
            switch (c) {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if (static_cast<unsigned char>(c) < ::aura::scale::kMask20)
                        out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                    else
                        out.push_back(c);
            }
        }
        return out;
    }

    [[nodiscard]] std::string c_int_literal(std::int64_t v) {
        if (v == std::numeric_limits<std::int64_t>::min())
            return "(-INT64_C(9223372036854775807) - INT64_C(1))";
        if (v < 0)
            return std::format("(-INT64_C({}))", -v);
        return std::format("INT64_C({})", v);
    }

    [[nodiscard]] std::string c_float_literal(double v) {
        std::string s = std::format("{}", v);
        if (s.find_first_of(".eE") == std::string::npos)
            s += ".0";
        if (s.front() == '-')
            return "(" + s + ")";
        return s;
    }

    // ── Program-level declarations ─────────────────────────────────────────

    struct FnSig {
        std::vector<Ty> params;
        Ty ret;
        std::uint32_t line = 0;
        std::uint32_t column = 0;
        std::string text; // the c-sig form, for the contract map
    };

    struct Function {
        std::string name;
        std::string c_name;
        const Node* def = nullptr; // (define (f a b) body...)
        std::optional<FnSig> sig;
        bool exported = false;
        bool runtime = false; // c-export-runtime
        std::uint32_t export_line = 0;
        std::uint32_t export_column = 0;
        std::set<std::string> calls; // direct callees (MISRA 17.2 report)
        // #5771: region buffers this function puts on the C stack (every
        // with-region capacity: sibling blocks may or may not share a slot),
        // the lambdas it lifts, and whether it calls through a function value
        std::uint64_t region_bytes = 0;
        std::set<std::string> lifted_children;
        bool indirect_calls = false;
        std::vector<std::pair<std::uint32_t, std::string>> asserts; // contract map
        bool lifted = false;                                        // a lifted lambda
        bool sig_failed = false; // a c-sig existed but did not parse
        bool def_failed = false; // a define existed but was malformed
        // #5765: an exported function that this file also calls is defined
        // static under impl_name, and c_name is a thin external wrapper, so
        // a same-named symbol elsewhere in the program cannot interpose the
        // module's own calls.
        std::string impl_name;
        // #5770: defined outside this file: a (c-extern ...) C function or an
        // export of a required subset module. `header` is what declares it
        // ("" for a c-extern without one: the .c gets a prototype).
        bool external = false;
        std::string header;
        bool from_module = false;
        [[nodiscard]] const std::string& internal_name() const {
            return impl_name.empty() ? c_name : impl_name;
        }
    };

    struct Constant {
        Ty ty;
        std::int64_t ival = 0;
        double fval = 0.0;
        bool bval = false;
    };

    enum class Access : std::uint8_t { Get, Set };

    struct Accessor {
        std::size_t strukt = 0;
        std::size_t field = 0;
        Access access = Access::Get;
    };

    struct Line {
        std::string text;
        int indent = 0;
        std::uint32_t src_line = 0;
        std::uint32_t src_col = 0;
        std::string kind;
        std::string function;
    };

    struct Val {
        Ty ty;
        std::string c;   // side-effect-free C expression (or empty for Void)
        Prov prov;       // regions a pointer value may point into
        int region = -1; // a Region value: its id
        bool constant = false;
        bool stable = false; // never reassigned (a literal, a temp, a pointer binding)
    };

    class Program {
    public:
        explicit Program(const Options& opt)
            : opt_(opt) {}

        Result run(std::string_view source);

        // shared with FnEmitter
        void diag(const Node& at, std::string_view rule, std::string msg) {
            diag_at(at.line, at.column, rule, std::move(msg));
        }
        void diag_at(std::uint32_t line, std::uint32_t col, std::string_view rule,
                     std::string msg) {
            ++total_diags_;
            if (diags_.size() >= kMaxDiagnostics) {
                truncated_ = true;
                return;
            }
            diags_.push_back(
                Diagnostic{line, col == 0 ? 1 : col, std::string(rule), std::move(msg)});
        }
        [[nodiscard]] std::optional<Ty> parse_type(const Node& n, bool allow_void, bool allow_array,
                                                   bool allow_region);
        [[nodiscard]] const Struct* find_struct(std::string_view name) const {
            const auto it = struct_index_.find(name);
            return it == struct_index_.end() ? nullptr : &structs_[it->second];
        }
        [[nodiscard]] std::string c_type(const Ty& t);
        [[nodiscard]] std::string fn_typedef(const Ty& fn);

        static constexpr std::size_t kMaxDiagnostics = 50;
        // #5770: fixed-width types are accepted only where storage is parsed
        bool narrow_ok_ = false;
        bool uses_math_ = false; // #5770 step 4: hosted output includes <math.h>
        struct NarrowScope {
            bool& flag;
            bool saved;
            NarrowScope(bool& f, bool on) noexcept
                : flag(f)
                , saved(f) {
                flag = on;
            }
            ~NarrowScope() { flag = saved; }
            NarrowScope(const NarrowScope&) = delete;
            NarrowScope& operator=(const NarrowScope&) = delete;
        };

        const Options& opt_;
        std::vector<Diagnostic> diags_;
        bool truncated_ = false;
        std::size_t total_diags_ = 0;
        std::set<std::string> poisoned_; // #5768: names of rejected fields / accessors
        std::vector<Struct> structs_;
        std::map<std::string, std::size_t, std::less<>> struct_index_;
        std::map<std::string, Accessor> accessors_;
        std::map<std::string, Constant> constants_;
        std::deque<Function> functions_; // stable references: lambdas are appended mid-walk
        std::map<std::string, std::size_t> fn_index_;
        std::map<std::string, std::string> fn_typedefs_; // show(Fn) -> typedef name
        std::vector<std::string> fn_typedef_order_;
        std::vector<std::string> lifted_bodies_; // emitted lambda functions
        std::vector<Line> lifted_lines_;
        int lambda_counter_ = 0;
        std::string map_json_;
        std::string prefix_; // #5765: (c-prefix p) or --prefix p
        // #5771: functions whose address escapes as a value (named functions
        // and lifted lambdas): what an indirect call may reach
        std::set<std::string> address_taken_;
        struct StackBound {
            std::optional<std::uint64_t> region; // worst-case region bytes; none: a
                                                 // recursion carries region buffers
            bool recursive = false;              // a call chain from here recurses
            std::vector<std::string> cycle;      // the recursion that carries bytes
        };
        std::map<std::string, StackBound> stack_bounds_;
        // the LP64 C size and alignment of a sized type (false: not sized)
        [[nodiscard]] bool c_size_align(const Ty& t, std::uint64_t& sz, std::uint64_t& al) const;
        void compute_stack_bounds();
        void check_stack_budget();

    private:
        void collect(const std::vector<Node>& forms);
        void collect_prefix(const std::vector<Node>& forms);
        void collect_struct(const Node& form);
        void collect_sig(const Node& form);
        void collect_define(const Node& form);
        void collect_export(const Node& form, bool runtime);
        void collect_extern(const Node& form);
        void import_module(const Node& form);
        std::vector<std::string> module_headers_; // #5770: in require order
        bool layout(Struct& s, std::set<std::string>& visiting);
        void check_exports();
        std::string render_header();
        std::string render_c(std::vector<Line>& body);
        std::string render_map(const std::vector<std::pair<std::size_t, const Line*>>& mapping);
        std::string render_bridge();
    };

    std::optional<Ty> Program::parse_type(const Node& n, bool allow_void, bool allow_array,
                                          bool allow_region) {
        if (n.kind == NK::Sym) {
            if (n.text == "Int")
                return Ty::of(TK::Int);
            if (n.text == "U64" || n.text == "I64") {
                Ty t = Ty::of(TK::Int);
                t.width = 64;
                t.is_signed = n.text == "I64";
                return t;
            }
            if (n.text == "Float")
                return Ty::of(TK::Float);
            if (n.text == "Bool")
                return Ty::of(TK::Bool);
            for (const auto& [nm, w, sg] :
                 {std::tuple{"U8", 8, false}, std::tuple{"U16", ::aura::scale::kBits16, false},
                  std::tuple{"U32", ::aura::scale::kBits32, false}, std::tuple{"I8", 8, true},
                  std::tuple{"I16", ::aura::scale::kBits16, true},
                  std::tuple{"I32", ::aura::scale::kBits32, true}}) {
                if (n.text != nm)
                    continue;
                if (!narrow_ok_) {
                    diag(n, "S006",
                         std::format("{} is a storage type: use it for a struct field or an array "
                                     "element; its values are Int",
                                     n.text));
                    return std::nullopt;
                }
                Ty t = Ty::of(TK::Int);
                t.width = static_cast<std::uint8_t>(w);
                t.is_signed = sg;
                return t;
            }
            if (n.text == "Void") {
                if (!allow_void) {
                    diag(n, "S006", "Void is only a return type");
                    return std::nullopt;
                }
                return Ty::of(TK::Void);
            }
            if (n.text == "Region") {
                if (!allow_region) {
                    diag(n, "S014",
                         "Region is only a parameter type: a region cannot be stored, "
                         "returned or allocated");
                    return std::nullopt;
                }
                return Ty::of(TK::Region);
            }
            if (n.text == "Any" || n.text == "Dynamic" || n.text == ":?" || n.text == "_") {
                diag(n, "S005",
                     std::format("type '{}' is dynamic; the subset needs a static C type", n.text));
                return std::nullopt;
            }
            if (n.text == "String" || n.text == "List" || n.text == "Pair" || n.text == "Vector" ||
                n.text == "Hash" || n.text == "Symbol") {
                diag(n, "S008",
                     std::format("type '{}' is a runtime heap object; use a c-struct or an Array "
                                 "in a region",
                                 n.text));
                return std::nullopt;
            }
            if (find_struct(n.text) != nullptr) {
                Ty t;
                t.kind = TK::Struct;
                t.name = n.text;
                return t;
            }
            if (!poisoned_.contains(n.text))
                diag(n, "S005", std::format("unknown type '{}'", n.text));
            return std::nullopt;
        }
        if (!n.is_list() || n.kids.empty() || n.kids[0].kind != NK::Sym) {
            diag(n, "S005", std::format("not a subset type: {}", unparse(n)));
            return std::nullopt;
        }
        const auto head = n.kids[0].text;
        if (head == "Ptr" || head == "ConstPtr") {
            if (n.kids.size() != 2) {
                diag(n, "S021", std::format("({} T) takes one type", head));
                return std::nullopt;
            }
            std::optional<Ty> to;
            {
                const NarrowScope ns(narrow_ok_, false); // (Ptr U8): use (Ptr (Array U8 N))
                to = parse_type(n.kids[1], false, true, false);
            }
            if (!to)
                return std::nullopt;
            if (to->kind == TK::Fn) {
                diag(n.kids[1], "S006",
                     "a pointer to a function is not in the subset; use (Fn ...)");
                return std::nullopt;
            }
            return Ty::ptr(std::move(*to), head == "ConstPtr");
        }
        if (head == "Array") {
            if (n.kids.size() != 3) {
                diag(n, "S021", "(Array T N) takes an element type and a length");
                return std::nullopt;
            }
            if (!allow_array) {
                diag(n, "S023",
                     "an Array is not a value: use it as a struct field, (alloc r (Array T N)) or "
                     "through (Ptr (Array T N))");
                return std::nullopt;
            }
            std::optional<Ty> el;
            {
                const NarrowScope ns(narrow_ok_, true); // #5770: (Array U8 N)
                el = parse_type(n.kids[1], false, false, false);
            }
            if (!el)
                return std::nullopt;
            std::int64_t len = 0;
            const Node& ln = n.kids[2];
            if (ln.kind == NK::Int) {
                len = ln.ival;
            } else if (ln.kind == NK::Sym && constants_.contains(ln.text) &&
                       constants_[ln.text].ty.kind == TK::Int) {
                len = constants_[ln.text].ival;
            } else {
                diag(ln, "S006", "array length must be an Int literal or a top-level Int constant");
                return std::nullopt;
            }
            // 1 << 24, spelled as a decimal so the bound is not a signed shift.
            if (len <= 0 || len > 16777216) {
                diag(ln, "S006", std::format("array length {} is outside 1..16777216", len));
                return std::nullopt;
            }
            Ty t;
            t.kind = TK::Array;
            t.elem = std::make_shared<const Ty>(std::move(*el));
            t.len = len;
            return t;
        }
        if (head == "Fn") {
            if (n.kids.size() != 3 || !n.kids[1].is_list()) {
                diag(n, "S021", "(Fn (T ...) R) takes a parameter type list and a return type");
                return std::nullopt;
            }
            Ty t;
            t.kind = TK::Fn;
            for (const auto& p : n.kids[1].kids) {
                auto pt = parse_type(p, false, false, false);
                if (!pt)
                    return std::nullopt;
                if (!pt->scalar() && pt->kind != TK::Ptr) {
                    diag(p, "S006",
                         "a function-value parameter must be Int, Float, Bool or a pointer");
                    return std::nullopt;
                }
                t.params.push_back(std::move(*pt));
            }
            auto rt = parse_type(n.kids[2], true, false, false);
            if (!rt)
                return std::nullopt;
            if (rt->kind == TK::Ptr) {
                diag(n.kids[2], "S010", "a function value may not return a pointer");
                return std::nullopt;
            }
            t.ret = std::make_shared<const Ty>(std::move(*rt));
            return t;
        }
        if (head == "List" || head == "Vector" || head == "Hash" || head == "Pair") {
            diag(n, "S008", std::format("({} ...) is a runtime heap object", head));
            return std::nullopt;
        }
        diag(n, "S005", std::format("unknown type constructor '{}'", head));
        return std::nullopt;
    }

    std::string Program::fn_typedef(const Ty& fn) {
        const auto key = show(fn);
        if (const auto it = fn_typedefs_.find(key); it != fn_typedefs_.end())
            return it->second;
        // #5770 step 3: the name spells the signature, so the same callback
        // type in two modules' headers is one typedef (guarded), and a header
        // that exports a (Fn ...) parameter can declare it
        const std::function<std::string(const Ty&)> code = [&](const Ty& t) -> std::string {
            switch (t.kind) {
                case TK::Int:
                    return "i";
                case TK::Float:
                    return "d";
                case TK::Bool:
                    return "b";
                case TK::Void:
                    return "v";
                case TK::Region:
                    return "r";
                case TK::Ptr: {
                    const Ty& to = t.elem->kind == TK::Array ? *t.elem->elem : *t.elem;
                    std::string inner = code(to);
                    if (to.kind == TK::Struct) {
                        const auto sn = sanitize(c_type(to));
                        inner = std::format("s{}{}", sn.size(), sn);
                    }
                    return std::format("{}p{}_", t.is_const ? "c" : "", inner);
                }
                default:
                    return sanitize(c_type(t));
            }
        };
        std::string name = "aura_sub_fn_";
        for (const auto& pt : fn.params)
            name += code(pt);
        if (fn.params.empty())
            name += "v";
        name += "_" + code(*fn.ret);
        fn_typedefs_.emplace(key, name);
        std::string params;
        for (std::size_t i = 0; i < fn.params.size(); ++i) {
            if (i != 0)
                params += ", ";
            params += c_type(fn.params[i]);
        }
        if (params.empty())
            params = "void";
        std::string guard = "AURA_SUB_FNT_";
        for (const char c : name.substr(std::string_view("aura_sub_fn_").size()))
            guard += static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
        fn_typedef_order_.push_back(
            std::format("#ifndef {}\n#define {}\ntypedef {} (*{})({});\n#endif", guard, guard,
                        c_type(*fn.ret), name, params));
        return name;
    }

    std::string Program::c_type(const Ty& t) {
        switch (t.kind) {
            case TK::Int:
                if (t.wide64())
                    return t.is_signed ? "int64_t" : "uint64_t";
                if (t.narrow())
                    return std::format("{}int{}_t", t.is_signed ? "" : "u", t.width);
                return "int64_t";
            case TK::Float:
                return "double";
            case TK::Bool:
                return "aura_sub_bool";
            case TK::Void:
                return "void";
            case TK::Region:
                return "aura_sub_region *";
            case TK::Struct:
                if (const Struct* st = find_struct(t.name); st != nullptr && !st->c_name.empty())
                    return st->c_name;
                return t.name;
            case TK::Array:
                return c_type(*t.elem);
            case TK::Ptr: {
                const Ty& to = t.elem->kind == TK::Array ? *t.elem->elem : *t.elem;
                return std::format("{}{} *", t.is_const ? "const " : "", c_type(to));
            }
            case TK::Fn:
                return fn_typedef(t);
            case TK::Error:
                return "int";
        }
        return "int";
    }

    void Program::collect_struct(const Node& form) {
        if (form.kids.size() < 3 || form.kids[1].kind != NK::Sym) {
            diag(form, "S019",
                 "(c-struct Name (field Type) ...) needs a name and at least one field");
            return;
        }
        const Node& nm = form.kids[1];
        const std::string c_name = prefix_ + nm.text;
        if (!c_identifier(c_name) || c_reserved(c_name, NameUse::Struct)) {
            diag(nm, "S019",
                 std::format("struct name '{}' (C typedef '{}') must be a C identifier that is "
                             "not reserved (a C/C++ keyword, a standard library name, '__', "
                             "'_X' or 'aura_')",
                             nm.text, c_name));
            poisoned_.insert(nm.text);
            return;
        }
        if (struct_index_.contains(nm.text) || nm.text == "Int" || nm.text == "Float" ||
            nm.text == "Bool" || nm.text == "Region" || nm.text == "Void" || nm.text == "U64" ||
            nm.text == "I64") {
            diag(nm, "S019", std::format("struct '{}' is already defined", nm.text));
            return;
        }
        Struct s;
        s.name = nm.text;
        s.c_name = c_name;
        s.line = form.line;
        s.column = form.column;
        struct_index_.emplace(s.name, structs_.size());
        structs_.push_back(std::move(s));
    }

    void Program::collect_sig(const Node& form) {
        // (c-sig name (T ...) -> R)
        if (form.kids.size() != 5 || form.kids[1].kind != NK::Sym || !form.kids[2].is_list() ||
            !form.kids[3].is_sym("->")) {
            diag(form, "S004", "(c-sig name (ParamType ...) -> ReturnType) is malformed");
            return;
        }
        const auto& name = form.kids[1].text;
        FnSig sig;
        sig.line = form.line;
        sig.column = form.column;
        sig.text = unparse(form);
        bool ok = true;
        for (const auto& p : form.kids[2].kids) {
            auto t = parse_type(p, false, false, true);
            if (!t) {
                ok = false;
                continue;
            }
            if (t->kind == TK::Struct) {
                diag(p, "S023",
                     std::format("struct '{}' passed by value; pass (Ptr {}) or (ConstPtr {})",
                                 t->name, t->name, t->name));
                ok = false;
                continue;
            }
            sig.params.push_back(std::move(*t));
        }
        auto r = parse_type(form.kids[4], true, false, false);
        if (!r) {
            ok = false;
        } else if (r->kind == TK::Struct) {
            diag(form.kids[4], "S023", "a struct is returned by pointer, not by value");
            ok = false;
        } else {
            sig.ret = std::move(*r);
        }
        auto it = fn_index_.find(name);
        if (it == fn_index_.end()) {
            Function f;
            f.name = name;
            fn_index_.emplace(name, functions_.size());
            functions_.push_back(std::move(f));
            it = fn_index_.find(name);
        }
        auto& fn = functions_[it->second];
        if (!ok) {
            fn.sig_failed = true;
            return;
        }
        if (fn.sig) {
            diag(form, "S004", std::format("second c-sig for '{}'", name));
            return;
        }
        fn.sig = std::move(sig);
    }

    void Program::collect_extern(const Node& form) {
        // #5770: (c-extern name (T ...) -> R ["header.h" | "<header.h>"])
        const bool has_header = form.kids.size() == 6;
        if ((form.kids.size() != 5 && !has_header) || form.kids[1].kind != NK::Sym ||
            !form.kids[2].is_list() || !form.kids[3].is_sym("->") ||
            (has_header && (form.kids[5].kind != NK::Other || form.kids[5].text != "string"))) {
            diag(form, "S004",
                 "(c-extern name (ParamType ...) -> ReturnType \"header.h\") is malformed");
            return;
        }
        const auto& name = form.kids[1].text;
        if (fn_index_.contains(name) || constants_.contains(name)) {
            diag(form.kids[1], "S018", std::format("'{}' is defined twice", name));
            return;
        }
        FnSig sig;
        sig.line = form.line;
        sig.column = form.column;
        sig.text = unparse(form);
        bool ok = true;
        for (const auto& pt : form.kids[2].kids) {
            auto t = parse_type(pt, false, false, false);
            if (!t) {
                ok = false;
                continue;
            }
            if (t->kind == TK::Struct) {
                diag(pt, "S023",
                     std::format("struct '{}' passed by value; pass (Ptr {}) or (ConstPtr {})",
                                 t->name, t->name, t->name));
                ok = false;
                continue;
            }
            sig.params.push_back(std::move(*t)); // #5770 step 3: (Fn ...) is a C callback
        }
        auto r = parse_type(form.kids[4], true, false, false);
        if (!r || r->kind == TK::Struct || r->kind == TK::Fn) {
            if (r)
                diag(form.kids[4], "S016",
                     "a c-extern function returns a scalar, a pointer or Void");
            ok = false;
        } else {
            sig.ret = std::move(*r);
        }
        Function f;
        f.name = name;
        f.c_name = export_spelling(name);
        f.external = true;
        if (has_header) {
            f.header = form.kids[5].str;
            const bool angled =
                f.header.size() > 2 && f.header.front() == '<' && f.header.back() == '>';
            if (f.header.empty() || f.header.find_first_of("\"\n") != std::string::npos ||
                (f.header.front() == '<') != angled) {
                diag(form.kids[5], "S016",
                     std::format("c-extern header '{}' is not \"name.h\" or \"<name.h>\"",
                                 f.header));
                ok = false;
            }
        }
        if (!c_identifier(f.c_name) || f.c_name.starts_with("aura_") ||
            f.c_name.find("__") != std::string::npos) {
            diag(form.kids[1], "S016",
                 std::format("'{}' names C function '{}', which is not a valid C identifier or "
                             "is reserved ('__' or 'aura_')",
                             name, f.c_name));
            ok = false;
        }
        if (!ok) {
            f.sig_failed = true;
        } else {
            f.sig = std::move(sig);
        }
        fn_index_.emplace(name, functions_.size());
        functions_.push_back(std::move(f));
    }

    void Program::import_module(const Node& form) {
        // #5770: (require "./util") of another subset file. Its exported
        // functions and its structs become usable here; the C side includes
        // util.h and links util.c, which `aura --emit-c --no-runtime util.aura`
        // writes.
        const auto& spec = form.kids[1].str;
        auto dir = std::filesystem::path(opt_.source_path).parent_path();
        auto path = dir / spec;
        if (path.extension() != ".aura")
            path += ".aura";
        path = path.lexically_normal();
        const auto key = path.string();
        if (std::ranges::find(opt_.import_stack, key) != opt_.import_stack.end() ||
            key == std::filesystem::path(opt_.source_path).lexically_normal().string()) {
            diag(form, "S018", std::format("require cycle through '{}'", spec));
            return;
        }
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            diag(form, "S018", std::format("cannot read subset module '{}' ({})", spec, key));
            return;
        }
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        Options sub_opt;
        sub_opt.source_path = key;
        sub_opt.header_name = path.stem().string() + ".h";
        sub_opt.c_name = path.stem().string() + ".c";
        sub_opt.freestanding = opt_.freestanding;
        sub_opt.import_stack = opt_.import_stack;
        sub_opt.import_stack.push_back(
            std::filesystem::path(opt_.source_path).lexically_normal().string());
        Program sub(sub_opt);
        const auto r = sub.run(text);
        if (!r.ok()) {
            const auto& d = r.diagnostics.front();
            diag(form, "S018",
                 std::format("subset module '{}' does not compile ({} violation(s)); first: "
                             "{}:{}:{}: {} {}",
                             spec,
                             r.diagnostic_total == 0 ? r.diagnostics.size() : r.diagnostic_total,
                             key, d.line, d.column, d.rule, d.message));
            return;
        }
        // its header, once, and the headers it includes itself come first
        for (const auto& h : sub.module_headers_)
            if (std::ranges::find(module_headers_, h) == module_headers_.end())
                module_headers_.push_back(h);
        if (std::ranges::find(module_headers_, sub_opt.header_name) == module_headers_.end())
            module_headers_.push_back(sub_opt.header_name);
        for (const auto& st : sub.structs_) {
            if (const auto it = struct_index_.find(st.name); it != struct_index_.end()) {
                if (structs_[it->second].imported && structs_[it->second].c_name == st.c_name)
                    continue; // the same struct through two requires
                diag(form, "S019",
                     std::format("struct '{}' from '{}' is already defined here", st.name, spec));
                continue;
            }
            Struct copy = st;
            copy.imported = true;
            copy.line = form.line;
            copy.column = form.column;
            struct_index_.emplace(copy.name, structs_.size());
            structs_.push_back(std::move(copy));
            const auto idx = structs_.size() - 1;
            for (std::size_t k = 0; k < structs_[idx].fields.size(); ++k) {
                const auto& fname = structs_[idx].fields[k].name;
                accessors_[std::format("{}-{}", st.name, fname)] = Accessor{idx, k, Access::Get};
                accessors_[std::format("set-{}-{}!", st.name, fname)] =
                    Accessor{idx, k, Access::Set};
            }
        }
        for (const auto& fn : sub.functions_) {
            if (!fn.exported || !fn.sig || fn.lifted)
                continue;
            if (fn_index_.contains(fn.name)) {
                diag(form, "S018",
                     std::format("'{}' from '{}' is already defined here", fn.name, spec));
                continue;
            }
            Function f;
            f.name = fn.name;
            f.c_name = fn.c_name;
            f.sig = fn.sig;
            f.external = true;
            f.from_module = true;
            f.header = sub_opt.header_name;
            // the callee module's own worst case counts toward this file's
            if (const auto b = sub.stack_bounds_.find(fn.name);
                b != sub.stack_bounds_.end() && b->second.region)
                f.region_bytes = *b->second.region;
            fn_index_.emplace(f.name, functions_.size());
            functions_.push_back(std::move(f));
        }
    }

    void Program::collect_define(const Node& form) {
        if (form.kids.size() == 2 && form.kids[1].is_list() && !form.kids[1].kids.empty() &&
            form.kids[1].kids[0].kind == NK::Sym) {
            // #5768: (define (f)) is a function with no body: one S001, and
            // its c-sig is not reported as unmatched
            const auto& name = form.kids[1].kids[0].text;
            auto it = fn_index_.find(name);
            if (it == fn_index_.end()) {
                Function f;
                f.name = name;
                fn_index_.emplace(name, functions_.size());
                functions_.push_back(std::move(f));
                it = fn_index_.find(name);
            }
            functions_[it->second].def_failed = true;
            diag(form, "S001", std::format("(define ({} ...)) has no body", name));
            return;
        }
        if (form.kids.size() < 3) {
            diag(form, "S018", "(define ...) needs a name and a value");
            return;
        }
        const Node& target = form.kids[1];
        if (target.kind == NK::Sym) {
            // top-level constant: literal only
            if (form.kids.size() != 3) {
                diag(form, "S018", "a top-level constant is (define NAME literal)");
                return;
            }
            const Node& v = form.kids[2];
            Constant c;
            if (v.kind == NK::Int && (v.hex || v.big)) {
                c.ty = Ty::of(TK::Int);
                c.ty.width = 64;
                c.ival = static_cast<std::int64_t>(v.bits);
            } else if (v.kind == NK::Int) {
                c.ty = Ty::of(TK::Int);
                c.ival = v.ival;
            } else if (v.kind == NK::Float) {
                c.ty = Ty::of(TK::Float);
                c.fval = v.fval;
            } else if (v.kind == NK::Bool) {
                c.ty = Ty::of(TK::Bool);
                c.bval = v.bval;
            } else {
                diag(v, "S018",
                     std::format("top-level '{}' must be an Int, Float or Bool literal: the subset "
                                 "has no mutable globals and no runtime initialisation",
                                 target.text));
                return;
            }
            if (constants_.contains(target.text) || fn_index_.contains(target.text)) {
                diag(target, "S018", std::format("'{}' is defined twice", target.text));
                return;
            }
            constants_.emplace(target.text, c);
            return;
        }
        if (!target.is_list() || target.kids.empty() || target.kids[0].kind != NK::Sym) {
            diag(target, "S018", "expected (define (name param ...) body ...)");
            return;
        }
        const auto& name = target.kids[0].text;
        auto it = fn_index_.find(name);
        if (it == fn_index_.end()) {
            Function f;
            f.name = name;
            fn_index_.emplace(name, functions_.size());
            functions_.push_back(std::move(f));
            it = fn_index_.find(name);
        }
        auto& fn = functions_[it->second];
        for (const auto& p : target.kids | std::views::drop(1)) {
            if (p.kind != NK::Sym) {
                if (p.is_list() && p.head() == ":") {
                    diag(p, "S004",
                         "write parameter types in (c-sig ...); the (: x T) form cannot spell "
                         "pointer, array or region types");
                } else {
                    diag(p, "S001", "a parameter is a plain name");
                }
                fn.def_failed = true;
                return;
            }
        }
        if (fn.def != nullptr) {
            diag(form, "S018", std::format("'{}' is defined twice", name));
            return;
        }
        fn.def = &form;
    }

    void Program::collect_export(const Node& form, bool runtime) {
        for (const auto& n : form.kids | std::views::drop(1)) {
            if (n.kind != NK::Sym) {
                diag(n, "S016", "export a function by name");
                continue;
            }
            const auto it = fn_index_.find(n.text);
            if (it == fn_index_.end()) {
                diag(n, "S016", std::format("cannot export '{}': no such function", n.text));
                continue;
            }
            auto& fn = functions_[it->second];
            fn.exported = true;
            fn.runtime = fn.runtime || runtime;
            fn.export_line = n.line;
            fn.export_column = n.column;
        }
    }

    // #5770 step 4: the interpreter's Float math primitives and their C names
    [[nodiscard]] std::string_view math_c_name(std::string_view head) noexcept {
        static constexpr std::array<std::pair<std::string_view, std::string_view>, 16> kMath{{
            {"sqrt", "sqrt"},
            {"sin", "sin"},
            {"cos", "cos"},
            {"tan", "tan"},
            {"asin", "asin"},
            {"acos", "acos"},
            {"atan", "atan"},
            {"exp", "exp"},
            {"log", "log"},
            {"log10", "log10"},
            {"pow", "pow"},
            {"floor", "floor"},
            {"ceil", "ceil"},
            {"ceiling", "ceil"},
            {"trunc", "trunc"},
            {"truncate", "trunc"},
        }};
        for (const auto& [aura, c] : kMath)
            if (aura == head)
                return c;
        return {};
    }

    // names the subset does not compile, with what to use instead
    [[nodiscard]] std::string_view math_hint(std::string_view head) noexcept {
        if (head == "round")
            return "'round' returns an Int or a Float depending on the value; (c-extern rint "
                   "(Float) -> Float \"<math.h>\") rounds halves to even as the interpreter does";
        if (head == "expt" || head == "atan2" || head == "fmod" || head == "hypot" ||
            head == "cbrt" || head == "exp2" || head == "log2" || head == "fabs" ||
            head == "sinh" || head == "cosh" || head == "tanh")
            return "the subset compiles sqrt sin cos tan asin acos atan exp log log10 pow floor "
                   "ceil/ceiling trunc/truncate on Float; declare any other C math function, e.g. "
                   "(c-extern fmod (Float Float) -> Float \"<math.h>\")";
        return {};
    }

    [[nodiscard]] std::string_view forbidden_reason(std::string_view head) noexcept {
        if (head == "eval" || head == "eval-ir" || head.starts_with("mutate:") ||
            head == "safe-refactor" || head.starts_with("refactor:") || head.starts_with("ast:"))
            return "self-modifying code needs the Aura runtime";
        if (head.starts_with("fiber") || head == "spawn" || head.starts_with("channel") ||
            head.starts_with("chan-") || head.starts_with("agent") || head.starts_with("orch:") ||
            head == "yield" || head.starts_with("bus:"))
            return "fibers, channels and agents need the Aura scheduler";
        if (head == "call/cc" || head == "call-with-current-continuation" ||
            head == "dynamic-wind" || head == "raise" || head == "guard" ||
            head == "with-exception-handler" || head == "try")
            return "non-local control needs the Aura runtime";
        if (head == "defmacro" || head == "define-syntax" || head == "define-hygienic-macro" ||
            head == "define-hygienic-macro*" || head == "quasiquote" || head == "quote")
            return "macros and quoted data are not compiled to C";
        if (head == "cons" || head == "list" || head == "car" || head == "cdr" ||
            head == "vector" || head == "make-vector" || head == "vector-ref" ||
            head == "vector-set!" || head.starts_with("hash") || head == "make-hash-table" ||
            head.starts_with("string") || head == "append" || head == "map" || head == "filter" ||
            head == "apply")
            return "lists, vectors, hashes and strings are runtime heap objects";
        if (head == "display" || head == "print" || head == "println" || head == "newline" ||
            head == "write" || head.starts_with("file") || head == "read")
            return "I/O goes through the embedding C program, not the subset";
        if (head == "define-type" || head == "match" || head == "define-record-type" ||
            head == "define-struct")
            return "use c-struct; tagged ADTs are runtime objects";
        if (head == "letrec" || head == "letrec*" || head == "do" || head == "case" ||
            head == "let-values" || head == "define-values" || head == "delay" || head == "force")
            return "this form is not in subset v1 (docs/subset-c.md lists the allowed forms)";
        return {};
    }

    // ── Function bodies: check and emit in one walk ─────────────────────────

    struct Var {
        std::string cname;
        Ty ty;
        Prov prov;
        int region = -1;
        bool assignable = true;
    };

    struct LoopCtx {
        std::string name;
        std::vector<std::string> cvars;
        std::vector<Ty> tys;
        std::vector<Prov> provs;
        bool is_self = false;
    };

    // "(a == b)" -> "a == b": an if already supplies the parentheses, and clang
    // warns about doubled ones around a comparison (-Wparentheses-equality).
    std::string bare(const std::string& c) {
        if (c.size() < 2 || c.front() != '(' || c.back() != ')')
            return c;
        int depth = 0;
        for (std::size_t i = 0; i < c.size(); ++i) {
            if (c[i] == '(')
                ++depth;
            else if (c[i] == ')')
                --depth;
            if (depth == 0 && i + 1 < c.size())
                return c; // "(a) + (b)": the outer pair is not one group
        }
        return c.substr(1, c.size() - 2);
    }

    struct Tail {
        bool to_return = true;
        std::string result_var;
        std::optional<Ty> want;
        Prov prov;                     // union of finished values (loop results)
        int dest_depth = 0;            // region depth the value must outlive
        const LoopCtx* loop = nullptr; // the C loop a tail call may `continue`
    };

    // #5771: the (alloc R T) forms under n that run exactly once each time n
    // runs: arguments, let/let*/begin bodies and nested with-region bodies,
    // but not if/cond/when/unless branches, and/or tails, loops or lambdas.
    void straight_allocs(const Node& n, std::string_view r, std::set<const Node*>& out) {
        if (n.kind != NK::List || n.kids.empty())
            return;
        const auto h = n.head();
        const auto rest = [&](std::size_t from) {
            for (std::size_t i = from; i < n.kids.size(); ++i)
                straight_allocs(n.kids[i], r, out);
        };
        if (h == "quote" || h == "lambda" || h == "named-lambda")
            return;
        if (h == "alloc") {
            if (n.kids.size() == 3 && n.kids[1].kind == NK::Sym && n.kids[1].text == r)
                out.insert(&n);
            return;
        }
        if (h == "if" || h == "when" || h == "unless" || h == "and" || h == "or") {
            if (n.kids.size() > 1)
                straight_allocs(n.kids[1], r, out); // the test (first operand) always runs
            return;
        }
        if (h == "cond") {
            if (n.kids.size() > 1 && n.kids[1].kind == NK::List && !n.kids[1].kids.empty())
                straight_allocs(n.kids[1].kids[0], r, out);
            return;
        }
        if (h == "let" || h == "let*") {
            if (n.kids.size() < 2)
                return;
            if (n.kids[1].kind == NK::Sym) { // named let: only the initial values
                if (n.kids.size() > 2 && n.kids[2].kind == NK::List)
                    for (const auto& b : n.kids[2].kids)
                        if (b.kind == NK::List && b.kids.size() == 2)
                            straight_allocs(b.kids[1], r, out);
                return;
            }
            bool shadows = false;
            if (n.kids[1].kind == NK::List)
                for (const auto& b : n.kids[1].kids)
                    if (b.kind == NK::List && b.kids.size() == 2) {
                        straight_allocs(b.kids[1], r, out);
                        if (b.kids[0].kind == NK::Sym && b.kids[0].text == r)
                            shadows = true;
                    }
            if (!shadows)
                rest(2);
            return;
        }
        if (h == "with-region") {
            if (n.kids.size() == 3) {
                straight_allocs(n.kids[1], r, out);
                const Node& lam = n.kids[2];
                if (lam.head() == "lambda" && lam.kids.size() >= 3 &&
                    lam.kids[1].kind == NK::List && lam.kids[1].kids.size() == 1 &&
                    lam.kids[1].kids[0].text != r)
                    for (std::size_t i = 2; i < lam.kids.size(); ++i)
                        straight_allocs(lam.kids[i], r, out);
            }
            return;
        }
        rest(h.empty() ? 0 : 1);
    }

    class FnEmitter {
    public:
        FnEmitter(Program& p, Function& f, std::vector<Line>& out, const FnEmitter* outer)
            : p_(p)
            , f_(f)
            , out_(out)
            , outer_(outer) {}

        // params: the parameter name nodes; body: body forms.
        void emit(std::span<const Node> params, std::span<const Node> body, const Node& at);

    private:
        // ── output helpers
        std::size_t stmt(std::string text, const Node& at, std::string_view kind = "stmt") {
            out_.push_back(
                Line{std::move(text), indent_, at.line, at.column, std::string(kind), f_.name});
            return out_.size() - 1;
        }
        std::size_t placeholder(const Node& at) { return stmt("", at, "decl"); }
        void open(std::string text, const Node& at) {
            stmt(std::move(text) + " {", at, "control");
            ++indent_;
        }
        void close(const Node& at, std::string_view suffix = "") {
            --indent_;
            stmt("}" + std::string(suffix), at, "control");
        }
        std::string fresh(std::string_view base) { return std::format("{}_{}", base, ++tmp_); }

        Val error_val() {
            Val v;
            v.ty = Ty::of(TK::Error);
            v.c = "0";
            return v;
        }
        Val void_val() {
            Val v;
            v.ty = Ty::of(TK::Void);
            return v;
        }
        [[nodiscard]] std::string default_value(const Ty& t) {
            switch (t.kind) {
                case TK::Int:
                    return "INT64_C(0)";
                case TK::Float:
                    return "0.0";
                case TK::Bool:
                    return "AURA_SUB_FALSE";
                case TK::Ptr:
                case TK::Fn:
                    return "NULL";
                default:
                    return "0";
            }
        }
        // An impure C expression: bind it to a temp (value) or run it (discard).
        Val bind(Ty ty, const std::string& expr, const Node& at, bool discard, Prov prov = {},
                 std::string_view kind = "stmt") {
            if (ty.kind == TK::Void) {
                stmt(expr + ";", at, kind);
                return void_val();
            }
            if (discard) {
                stmt("(void)" + expr + ";", at, kind);
                return void_val();
            }
            Val v;
            v.c = fresh("t");
            v.stable = true;
            stmt(std::format("{}{} = {};", decl_prefix(ty), v.c, expr), at, kind);
            v.ty = std::move(ty);
            v.prov = std::move(prov);
            return v;
        }
        [[nodiscard]] std::string decl_prefix(const Ty& t) {
            auto ct = p_.c_type(t);
            if (!ct.ends_with('*'))
                ct += ' ';
            return ct;
        }

        // ── scopes
        void push_scope() { scopes_.emplace_back(); }
        void pop_scope() { scopes_.pop_back(); }
        Var& bind_var(const std::string& name, Var v) {
            scopes_.back().emplace_back(name, std::move(v));
            return scopes_.back().back().second;
        }
        [[nodiscard]] const Var* lookup(std::string_view name) const {
            for (const auto& scope : std::views::reverse(scopes_))
                for (const auto& entry : std::views::reverse(scope))
                    if (entry.first == name)
                        return &entry.second;
            return nullptr;
        }
        [[nodiscard]] Var* lookup_mut(std::string_view name) {
            for (auto& scope : std::views::reverse(scopes_))
                for (auto& entry : std::views::reverse(scope))
                    if (entry.first == name)
                        return &entry.second;
            return nullptr;
        }
        [[nodiscard]] bool outer_has(std::string_view name) const {
            for (const auto* o = outer_; o != nullptr; o = o->outer_)
                if (o->lookup(name) != nullptr || o->loops_.contains(name))
                    return true;
            return false;
        }
        int new_region(int depth, std::string label) {
            regions_.push_back(RegionInfo{depth, std::move(label)});
            return static_cast<int>(regions_.size()) - 1;
        }
        [[nodiscard]] int max_depth(const Prov& prov) const {
            int d = 0;
            for (const int r : prov)
                d = std::max(d, regions_[static_cast<std::size_t>(r)].depth);
            return d;
        }
        [[nodiscard]] std::string region_label(const Prov& prov, int above_depth) const {
            for (const int r : prov)
                if (regions_[static_cast<std::size_t>(r)].depth > above_depth)
                    return regions_[static_cast<std::size_t>(r)].label;
            return "a region";
        }

        // ── walkers
        Val ev(const Node& n) { return ev_impl(n, false); }
        // Native 64-bit types: the type a value is expected to have, so an
        // integer literal can take U64 / I64 from its context.
        Val ev_hint(const Node& n, const Ty* hint) {
            const HintScope hs(hint_, hint);
            return ev_impl(n, false);
        }
        struct HintScope {
            const Ty*& slot;
            const Ty* saved;
            HintScope(const Ty*& s, const Ty* h)
                : slot(s)
                , saved(s) {
                slot = h;
            }
            HintScope(const HintScope&) = delete;
            HintScope& operator=(const HintScope&) = delete;
            ~HintScope() { slot = saved; }
        };
        const Ty* hint_ = nullptr;
        [[nodiscard]] Val ev_integer_literal(const Node& n);
        [[nodiscard]] static bool is_int_literal(const Node& n) noexcept {
            return n.kind == NK::Int;
        }
        [[nodiscard]] std::vector<Val> ev_operands(std::span<const Node> args, const Ty* hint);
        [[nodiscard]] bool wide_conversion(const Node& n, std::string_view h, bool discard,
                                           Val& out);
        void ev_discard(const Node& n) { (void)ev_impl(n, true); }
        Val ev_impl(const Node& n, bool discard);
        Val ev_list(const Node& n, bool discard);
        void ev_tail(const Node& n, Tail& t);
        void finish(const Val& v, Tail& t, const Node& at);
        Val ev_body(std::span<const Node> body, const Node& at, bool discard);
        void tail_body(std::span<const Node> body, const Node& at, Tail& t);

        Val ev_if(const Node& n, bool discard);
        Val ev_cond(const Node& n, bool discard);
        Val ev_when(const Node& n, bool unless);
        Val ev_and_or(const Node& n, bool is_and);
        Val ev_let(const Node& n, bool discard, Tail* tail);
        Val ev_named_let(const Node& n, bool discard, Tail* tail);
        Val ev_set(const Node& n);
        Val ev_with_region(const Node& n, bool discard, Tail* tail);
        Val ev_alloc(const Node& n, bool discard);
        Val ev_arith(const Node& n, std::string_view op, bool discard);
        Val ev_compare(const Node& n, std::string_view op);
        Val ev_accessor(const Node& n, const Accessor& acc, bool discard);
        Val ev_array(const Node& n, std::string_view op, bool discard);
        Val ev_ptr(const Node& n, std::string_view op, bool discard);
        Val ev_call(const Node& n, Function& callee, bool discard, Tail* tail);
        Val ev_fn_value_call(const Node& n, const Var& fv, bool discard);
        bool tail_loop_call(const Node& n, Tail& t);
        std::vector<Val> ev_args(std::span<const Node> args, const std::vector<Ty>* expected,
                                 const Node& at);
        Val lift_lambda(const Node& lam, const Ty& fn_ty);
        void check_store(const Val& target, const Val& value, const Node& at);
        [[nodiscard]] bool expect(const Val& v, const Ty& want, const Node& at,
                                  std::string_view what);
        [[nodiscard]] bool arity(const Node& n, std::size_t lo, std::size_t hi);

        Program& p_;
        Function& f_;
        std::vector<Line>& out_;
        const FnEmitter* outer_;
        int indent_ = 1;
        int tmp_ = 0;
        int region_depth_ = 0;
        std::vector<std::vector<std::pair<std::string, Var>>> scopes_;
        std::vector<RegionInfo> regions_;
        std::map<std::string, const LoopCtx*, std::less<>> loops_; // named loops in scope
        std::vector<std::unique_ptr<LoopCtx>> loop_store_;
        LoopCtx self_loop_;
        bool self_loopified_ = false;
    };

    [[nodiscard]] bool is_tail_self_call(const Node& n, std::string_view name) {
        if (!n.is_list() || n.kids.empty())
            return false;
        const auto h = n.head();
        if (h == name)
            return true;
        if (h == "if") {
            for (std::size_t i = 2; i < n.kids.size(); ++i)
                if (is_tail_self_call(n.kids[i], name))
                    return true;
            return false;
        }
        if (h == "cond") {
            for (const auto& clause : n.kids | std::views::drop(1))
                if (clause.is_list() && clause.kids.size() >= 2 &&
                    is_tail_self_call(clause.kids.back(), name))
                    return true;
            return false;
        }
        if (h == "begin" || h == "let" || h == "let*" || h == "when" || h == "unless")
            return n.kids.size() >= 2 && is_tail_self_call(n.kids.back(), name);
        return false;
    }

    bool FnEmitter::arity(const Node& n, std::size_t lo, std::size_t hi) {
        const auto got = n.kids.size() - 1;
        if (got < lo || got > hi) {
            if (lo == hi)
                p_.diag(n, "S021",
                        std::format("'{}' takes {} argument(s), got {}", n.head(), lo, got));
            else
                p_.diag(
                    n, "S021",
                    std::format("'{}' takes {} to {} arguments, got {}", n.head(), lo, hi, got));
            return false;
        }
        return true;
    }

    bool FnEmitter::expect(const Val& v, const Ty& want, const Node& at, std::string_view what) {
        if (v.ty.kind == TK::Error || want.kind == TK::Error)
            return false;
        if (assignable(want, v.ty))
            return true;
        if ((want.kind == TK::Int && v.ty.kind == TK::Float) ||
            (want.kind == TK::Float && v.ty.kind == TK::Int)) {
            p_.diag(at, "S007",
                    std::format("{} is {} but {} is expected; convert with exact->inexact or "
                                "float->int",
                                what, show(v.ty), show(want)));
            return false;
        }
        p_.diag(at, "S006",
                std::format("{} is {} but {} is expected", what, show(v.ty), show(want)));
        return false;
    }

    void FnEmitter::check_store(const Val& target, const Val& value, const Node& at) {
        if (!value.ty.pointer_like())
            return;
        for (const int v : value.prov) {
            for (const int c : target.prov) {
                if (v == c)
                    continue;
                const auto& rv = regions_[static_cast<std::size_t>(v)];
                const auto& rc = regions_[static_cast<std::size_t>(c)];
                if (rv.depth < rc.depth)
                    continue;
                p_.diag(at, "S012",
                        std::format(
                            "a pointer into {} is stored into {}{}, which may outlive it", rv.label,
                            rc.label.starts_with("the object") ? "" : "an object in ", rc.label));
                return;
            }
        }
    }

    void FnEmitter::emit(std::span<const Node> params, std::span<const Node> body, const Node& at) {
        const auto& sig = *f_.sig;
        push_scope();
        std::string plist;
        for (std::size_t i = 0; i < params.size(); ++i) {
            const auto& pn = params[i];
            const Ty& ty = sig.params[i];
            Var v;
            v.cname = "p_" + sanitize(pn.text);
            v.ty = ty;
            if (ty.kind == TK::Region) {
                v.region = new_region(0, std::format("region parameter '{}'", pn.text));
                v.assignable = false;
            } else if (ty.kind == TK::Ptr) {
                v.prov = {new_region(0, std::format("the object behind parameter '{}'", pn.text))};
            }
            if (i != 0)
                plist += ", ";
            plist += decl_prefix(ty) + v.cname;
            bind_var(pn.text, std::move(v));
        }
        if (plist.empty())
            plist = "void";
        const auto ret = p_.c_type(sig.ret);
        const std::string proto =
            std::format("{}{}{}({})", f_.exported && f_.impl_name.empty() ? "" : "static ",
                        ret.ends_with('*') ? ret : ret + " ", f_.internal_name(), plist);
        indent_ = 0;
        stmt(proto, at, "function");
        stmt("{", at, "control");
        indent_ = 1;
        // Exported entry points check pointer arguments once (#5579 contract:
        // a C caller passes valid, non-NULL pointers; NULL traps with code 5).
        if (f_.exported) {
            for (std::size_t i = 0; i < params.size(); ++i) {
                const Var* v = lookup(params[i].text);
                if (v != nullptr && (v->ty.kind == TK::Ptr || v->ty.kind == TK::Region))
                    stmt(std::format("if ({} == NULL) {{ aura_sub_fail(5); }}", v->cname),
                         params[i], "contract");
            }
        }
        Tail t;
        t.to_return = true;
        t.want = sig.ret;
        if (!body.empty() && is_tail_self_call(body.back(), f_.name)) {
            self_loopified_ = true;
            self_loop_.name = f_.name;
            self_loop_.is_self = true;
            for (std::size_t i = 0; i < params.size(); ++i) {
                const Var* v = lookup(params[i].text);
                self_loop_.cvars.push_back(v->cname);
                self_loop_.tys.push_back(v->ty);
                self_loop_.provs.push_back(v->prov);
            }
            t.loop = &self_loop_;
            open("for (;;)", at);
            tail_body(body, at, t);
            close(at);
        } else {
            tail_body(body, at, t);
        }
        indent_ = 0;
        stmt("}", at, "control");
        stmt("", at, "blank");
        pop_scope();
    }

    Val FnEmitter::ev_body(std::span<const Node> body, const Node& at, bool discard) {
        if (body.empty()) {
            p_.diag(at, "S001", "empty body");
            return error_val();
        }
        for (std::size_t i = 0; i + 1 < body.size(); ++i)
            ev_discard(body[i]);
        return ev_impl(body.back(), discard);
    }

    void FnEmitter::tail_body(std::span<const Node> body, const Node& at, Tail& t) {
        if (body.empty()) {
            p_.diag(at, "S001", "empty body");
            return;
        }
        for (std::size_t i = 0; i + 1 < body.size(); ++i)
            ev_discard(body[i]);
        ev_tail(body.back(), t);
    }

    void FnEmitter::finish(const Val& v, Tail& t, const Node& at) {
        if (v.ty.kind == TK::Region) {
            p_.diag(at, "S014", "a Region cannot be returned or leave its scope");
        } else if (v.ty.kind != TK::Error) {
            if (t.want) {
                if (t.want->kind != TK::Void)
                    (void)expect(v, *t.want, at, "the result");
            } else {
                t.want = v.ty;
            }
            if (v.ty.kind == TK::Ptr && max_depth(v.prov) > t.dest_depth) {
                if (t.to_return)
                    p_.diag(
                        at, "S010",
                        std::format("a pointer into {} is returned, but that region ends when the "
                                    "function returns",
                                    region_label(v.prov, 0)));
                else
                    p_.diag(at, "S011",
                            std::format("a pointer into {} leaves the scope of that region",
                                        region_label(v.prov, t.dest_depth)));
            }
            t.prov = prov_union(t.prov, v.prov);
        }
        const bool is_void = !t.want || t.want->kind == TK::Void || v.ty.kind == TK::Void;
        if (t.to_return) {
            if (is_void)
                stmt("return;", at, "return");
            else
                stmt(std::format("return {};", v.c), at, "return");
        } else {
            if (!is_void)
                stmt(std::format("{} = {};", t.result_var, v.c), at, "stmt");
            stmt("break;", at, "control");
        }
    }

    void FnEmitter::ev_tail(const Node& n, Tail& t) {
        if (n.is_list() && !n.kids.empty() && n.kids[0].kind == NK::Sym &&
            lookup(n.head()) == nullptr) {
            const auto h = n.head();
            if (h == "if" && (n.kids.size() == 4)) {
                const Val c = ev(n.kids[1]);
                (void)expect(c, Ty::of(TK::Bool), n.kids[1], "the condition");
                open(std::format("if ({})", bare(c.c)), n);
                ev_tail(n.kids[2], t);
                close(n);
                open("else", n);
                ev_tail(n.kids[3], t);
                close(n);
                return;
            }
            if (h == "if" && n.kids.size() == 3) {
                const Val c = ev(n.kids[1]);
                (void)expect(c, Ty::of(TK::Bool), n.kids[1], "the condition");
                open(std::format("if ({})", bare(c.c)), n);
                ev_tail(n.kids[2], t);
                close(n);
                open("else", n);
                finish(void_val(), t, n);
                close(n);
                return;
            }
            if ((h == "when" || h == "unless") && n.kids.size() >= 3) {
                const Val c = ev(n.kids[1]);
                (void)expect(c, Ty::of(TK::Bool), n.kids[1], "the condition");
                open(h == "when" ? std::format("if ({})", bare(c.c))
                                 : std::format("if (!({}))", c.c),
                     n);
                tail_body(std::span(n.kids).subspan(2), n, t);
                close(n);
                open("else", n);
                finish(void_val(), t, n);
                close(n);
                return;
            }
            if (h == "cond" && n.kids.size() >= 2) {
                bool all_ok = true;
                for (std::size_t i = 1; i < n.kids.size(); ++i)
                    if (!n.kids[i].is_list() || n.kids[i].kids.size() < 2 ||
                        (n.kids[i].kids[0].is_sym("else") && i + 1 != n.kids.size()))
                        all_ok = false;
                if (all_ok) {
                    std::size_t opened = 0;
                    bool has_else = false;
                    for (std::size_t i = 1; i < n.kids.size(); ++i) {
                        const Node& cl = n.kids[i];
                        const auto body = std::span(cl.kids).subspan(1);
                        if (cl.kids[0].is_sym("else")) {
                            tail_body(body, cl, t);
                            has_else = true;
                            break;
                        }
                        const Val c = ev(cl.kids[0]);
                        (void)expect(c, Ty::of(TK::Bool), cl.kids[0], "the condition");
                        open(std::format("if ({})", bare(c.c)), cl);
                        tail_body(body, cl, t);
                        close(cl);
                        open("else", cl);
                        ++opened;
                    }
                    if (!has_else)
                        finish(void_val(), t, n);
                    for (std::size_t k = 0; k < opened; ++k)
                        close(n);
                    return;
                }
                const Val v = ev_cond(n, false);
                finish(v, t, n);
                return;
            }
            if (h == "begin" && n.kids.size() >= 2) {
                tail_body(std::span(n.kids).subspan(1), n, t);
                return;
            }
            if ((h == "let" || h == "let*") && n.kids.size() >= 3) {
                if (h == "let" && n.kids[1].kind == NK::Sym)
                    (void)ev_named_let(n, false, &t);
                else
                    (void)ev_let(n, false, &t);
                return;
            }
            if (h == "with-region") {
                (void)ev_with_region(n, false, &t);
                return;
            }
            if (tail_loop_call(n, t))
                return;
        }
        const Val v = t.want ? ev_hint(n, &*t.want) : ev(n);
        finish(v, t, n);
    }

    // A tail call to the loop we are directly inside: rebind and continue.
    bool FnEmitter::tail_loop_call(const Node& n, Tail& t) {
        if (t.loop == nullptr || n.head() != t.loop->name)
            return false;
        if (t.loop->is_self && loops_.contains(t.loop->name))
            return false;
        const auto* loop = t.loop;
        const auto args = std::span(n.kids).subspan(1);
        if (args.size() != loop->cvars.size()) {
            p_.diag(n, "S021",
                    std::format("'{}' takes {} argument(s), got {}", loop->name, loop->cvars.size(),
                                args.size()));
            return true;
        }
        auto vals = ev_args(args, &loop->tys, n);
        std::vector<std::string> temps;
        for (std::size_t i = 0; i < vals.size(); ++i) {
            if (vals[i].ty.kind == TK::Ptr && !prov_subset(vals[i].prov, loop->provs[i])) {
                p_.diag(args[i], "S011",
                        std::format("loop variable {} of '{}' would point into {}, which it may "
                                    "outlive",
                                    i + 1, loop->name, region_label(vals[i].prov, -1)));
            }
            const auto tmp = fresh("n");
            stmt(std::format("{}{} = {};", decl_prefix(loop->tys[i]), tmp, vals[i].c), args[i]);
            temps.push_back(tmp);
        }
        for (std::size_t i = 0; i < temps.size(); ++i)
            stmt(std::format("{} = {};", loop->cvars[i], temps[i]), n);
        stmt("continue;", n, "control");
        return true;
    }

    std::vector<Val> FnEmitter::ev_args(std::span<const Node> args, const std::vector<Ty>* expected,
                                        const Node& at) {
        std::vector<Val> vals;
        std::vector<std::size_t> after;
        for (std::size_t i = 0; i < args.size(); ++i) {
            Val v;
            const bool fn_expected =
                expected != nullptr && i < expected->size() && (*expected)[i].kind == TK::Fn;
            if (fn_expected && args[i].head() == "lambda")
                v = lift_lambda(args[i], (*expected)[i]);
            else if (expected != nullptr && i < expected->size())
                v = ev_hint(args[i], &(*expected)[i]);
            else
                v = ev(args[i]);
            if (expected != nullptr && i < expected->size())
                (void)expect(v, (*expected)[i], args[i], std::format("argument {}", i + 1));
            vals.push_back(std::move(v));
            after.push_back(out_.size());
        }
        // Left-to-right evaluation: a pure argument read before a later
        // argument emitted statements (a set!, a call) is captured first.
        for (std::size_t i = vals.size(); i-- > 0;) {
            if (after[i] == out_.size() || vals[i].constant || vals[i].stable ||
                vals[i].ty.kind == TK::Void || vals[i].ty.kind == TK::Error ||
                vals[i].ty.kind == TK::Region)
                continue;
            const auto tmp = fresh("a");
            out_.insert(out_.begin() + static_cast<std::ptrdiff_t>(after[i]),
                        Line{std::format("{}{} = {};", decl_prefix(vals[i].ty), tmp, vals[i].c),
                             indent_, args[i].line, args[i].column, "stmt", f_.name});
            vals[i].c = tmp;
        }
        (void)at;
        return vals;
    }

    namespace {
        [[nodiscard]] std::string c_u64_literal(std::uint64_t v) {
            return std::format("UINT64_C({})", v);
        }
        [[nodiscard]] std::string c_i64_bits_literal(std::uint64_t bits) {
            const auto sv = static_cast<std::int64_t>(bits);
            if (sv >= 0)
                return std::format("INT64_C({})", sv);
            // INT64_MIN and other values with bit 63 set: spell through unsigned.
            return std::format("((int64_t)UINT64_C({}))", bits);
        }
    } // namespace

    // Integer literal. Decimal literals are Int unless the context expects
    // U64 / I64; 0x... literals are U64 unless the context expects I64 or Int.
    // A literal takes the contextual type only when its value fits it.
    Val FnEmitter::ev_integer_literal(const Node& n) {
        constexpr std::int64_t kFixMax = 4611686018427387903LL;
        constexpr std::uint64_t kFixMaxU = 4611686018427387903ULL;
        const Ty* hint = hint_;
        const bool hint_u = hint != nullptr && hint->unsigned64();
        const bool hint_i = hint != nullptr && hint->wide64() && hint->is_signed;
        const bool neg = !n.text.empty() && n.text.front() == '-';
        Val v;
        v.constant = true;
        auto fail_fit = [&](std::string_view ty) {
            p_.diag(n, "S006", std::format("literal {} does not fit {}", n.text, ty));
            return error_val();
        };
        if (n.hex) {
            if (hint_i) {
                v.ty = *hint;
                v.c = c_i64_bits_literal(n.bits);
                return v;
            }
            if (hint != nullptr && hint->kind == TK::Int && !hint->wide64()) {
                if (n.bits > kFixMaxU || neg)
                    return fail_fit("Int");
                v.ty = Ty::of(TK::Int);
                v.c = c_int_literal(static_cast<std::int64_t>(n.bits));
                return v;
            }
            if (neg) {
                // -0x... : an I64 bit pattern only in an I64 context
                return fail_fit("U64");
            }
            v.ty = Ty::of(TK::Int);
            v.ty.width = 64;
            v.ty.is_signed = false;
            v.c = c_u64_literal(n.bits);
            return v;
        }
        if (hint_u && !n.big) {
            if (n.ival < 0)
                return fail_fit("U64");
            v.ty = *hint;
            v.c = c_u64_literal(static_cast<std::uint64_t>(n.ival));
            return v;
        }
        if (hint_u && n.big) {
            v.ty = *hint;
            v.c = c_u64_literal(n.bits);
            return v;
        }
        if (hint_i) {
            if (n.big)
                return fail_fit("I64");
            v.ty = *hint;
            v.c = c_int_literal(n.ival);
            return v;
        }
        if (n.big) {
            // decimal above INT64_MAX: a U64 value
            v.ty = Ty::of(TK::Int);
            v.ty.width = 64;
            v.c = c_u64_literal(n.bits);
            return v;
        }
        // 2^62 - 1. A signed 1 << 62 is a tidy finding and easy to misread.
        if (n.ival > kFixMax || n.ival < -kFixMax - 1) {
            p_.diag(n, "S006",
                    std::format("Int literal {} is outside Aura's fixnum range "
                                "[-2^62, 2^62-1]; the interpreter reads it as a Float",
                                n.ival));
            return error_val();
        }
        v.ty = Ty::of(TK::Int);
        v.c = c_int_literal(n.ival);
        return v;
    }

    Val FnEmitter::ev_impl(const Node& n, bool discard) {
        switch (n.kind) {
            case NK::Int:
                return ev_integer_literal(n);
            case NK::Float: {
                Val v;
                v.ty = Ty::of(TK::Float);
                v.c = c_float_literal(n.fval);
                v.constant = true;
                return v;
            }
            case NK::Bool: {
                Val v;
                v.ty = Ty::of(TK::Bool);
                v.c = n.bval ? "AURA_SUB_TRUE" : "AURA_SUB_FALSE";
                v.constant = true;
                return v;
            }
            case NK::Other:
                if (n.text == "string" || n.text == "vector")
                    p_.diag(n, "S008",
                            std::format("a {} literal is a runtime heap object", n.text));
                else if (n.text == "quote")
                    p_.diag(n, "S002", "quoted data is not compiled to C");
                else
                    p_.diag(n, "S001", std::format("'{}' is not in the subset", n.text));
                return error_val();
            case NK::Sym: {
                if (const Var* v = lookup(n.text)) {
                    Val out;
                    out.ty = v->ty;
                    out.c = v->cname;
                    out.prov = v->prov;
                    out.region = v->region;
                    out.stable = !v->assignable || v->ty.kind == TK::Ptr;
                    return out;
                }
                if (const auto it = p_.constants_.find(n.text); it != p_.constants_.end()) {
                    Val out;
                    out.ty = it->second.ty;
                    out.constant = true;
                    if (out.ty.kind == TK::Int && out.ty.unsigned64())
                        out.c = std::format("UINT64_C({})",
                                            static_cast<std::uint64_t>(it->second.ival));
                    else if (out.ty.kind == TK::Int)
                        out.c = c_int_literal(it->second.ival);
                    else if (out.ty.kind == TK::Float)
                        out.c = c_float_literal(it->second.fval);
                    else
                        out.c = it->second.bval ? "AURA_SUB_TRUE" : "AURA_SUB_FALSE";
                    return out;
                }
                if (const auto it = p_.fn_index_.find(n.text); it != p_.fn_index_.end()) {
                    const auto& fn = p_.functions_[it->second];
                    if (!fn.sig)
                        return error_val();
                    for (const auto& pt : fn.sig->params)
                        if (pt.kind == TK::Region || pt.kind == TK::Fn) {
                            p_.diag(
                                n, "S009",
                                std::format("'{}' takes a Region or function argument and cannot "
                                            "be used as a function value",
                                            n.text));
                            return error_val();
                        }
                    if (fn.sig->ret.kind == TK::Ptr) {
                        p_.diag(
                            n, "S010",
                            std::format("'{}' returns a pointer and cannot be used as a function "
                                        "value",
                                        n.text));
                        return error_val();
                    }
                    Val out;
                    out.ty.kind = TK::Fn;
                    out.ty.params = fn.sig->params;
                    out.ty.ret = std::make_shared<const Ty>(fn.sig->ret);
                    out.c = fn.internal_name();
                    out.constant = true;
                    f_.calls.insert(fn.name);
                    p_.address_taken_.insert(fn.name); // #5771
                    return out;
                }
                if (outer_has(n.text)) {
                    p_.diag(
                        n, "S009",
                        std::format("lambda captures local '{}'; a subset lambda may only use its "
                                    "parameters and top-level names",
                                    n.text));
                    return error_val();
                }
                if (n.text == "Int" || n.text == "Float" || n.text == "Bool" || n.text == "U64" ||
                    n.text == "I64")
                    p_.diag(n, "S006",
                            std::format("type '{}' is only an argument of alloc", n.text));
                else
                    p_.diag(n, "S003", std::format("unbound name '{}'", n.text));
                return error_val();
            }
            case NK::List:
                return ev_list(n, discard);
        }
        return error_val();
    }

    Val FnEmitter::ev_list(const Node& n, bool discard) {
        if (n.kids.empty()) {
            p_.diag(n, "S008", "() is the empty list, a runtime heap object");
            return error_val();
        }
        if (n.kids[0].kind != NK::Sym) {
            if (n.kids[0].head() == "lambda")
                p_.diag(n, "S009", "an immediately applied lambda is not in the subset; use let");
            else
                p_.diag(n, "S001", "the callee must be a name");
            return error_val();
        }
        const std::string h = n.kids[0].text;
        if (const Var* v = lookup(h)) {
            if (v->ty.kind == TK::Fn)
                return ev_fn_value_call(n, *v, discard);
            p_.diag(n.kids[0], "S006", std::format("'{}' is {}, not a function", h, show(v->ty)));
            return error_val();
        }
        if (loops_.contains(h)) {
            p_.diag(n, "S015",
                    std::format("call to loop '{}' is not in tail position (or is inside a nested "
                                "loop); the subset compiles named let to a C loop",
                                h));
            return error_val();
        }
        // special forms
        if (h == "if")
            return ev_if(n, discard);
        if (h == "cond")
            return ev_cond(n, discard);
        if (h == "when" || h == "unless")
            return ev_when(n, h == "unless");
        if (h == "and" || h == "or")
            return ev_and_or(n, h == "and");
        if (h == "begin") {
            if (n.kids.size() < 2) {
                p_.diag(n, "S001", "(begin) needs at least one expression");
                return error_val();
            }
            return ev_body(std::span(n.kids).subspan(1), n, discard);
        }
        if (h == "let" && n.kids.size() >= 2 && n.kids[1].kind == NK::Sym)
            return ev_named_let(n, discard, nullptr);
        if (h == "let" || h == "let*")
            return ev_let(n, discard, nullptr);
        if (h == "set!")
            return ev_set(n);
        if (h == "with-region")
            return ev_with_region(n, discard, nullptr);
        if (h == "alloc")
            return ev_alloc(n, discard);
        if (h == "lambda") {
            p_.diag(
                n, "S009",
                "a lambda is only allowed as an argument whose parameter type is (Fn ...), or as "
                "the body of with-region; it may not escape");
            return error_val();
        }
        if (h == "define" || h == "c-sig" || h == "c-extern" || h == "c-struct" ||
            h == "c-export" || h == "c-export-runtime" || h == "c-prefix") {
            p_.diag(n, "S018", std::format("({} ...) is only allowed at top level", h));
            return error_val();
        }
        if (h == "c-assert") {
            if (!arity(n, 1, 1))
                return error_val();
            const Val c = ev(n.kids[1]);
            if (expect(c, Ty::of(TK::Bool), n.kids[1], "the asserted condition")) {
                stmt(std::format("if (!{}) {{ aura_sub_fail(4); }}", c.c), n, "contract");
                f_.asserts.emplace_back(n.line, unparse(n));
            }
            return void_val();
        }
        if (h == "int->u64" || h == "u64->int" || h == "int->i64" || h == "i64->int" ||
            h == "u64->i64" || h == "i64->u64" || h == "u32->u64" || h == "i32->i64" ||
            h == "u64->u32" || h == "i64->i32" || h == "i32->u64" || h == "u32->i64" ||
            h == "u64->i32" || h == "i64->u32") {
            Val out;
            if (wide_conversion(n, h, discard, out))
                return out;
        }
        // arithmetic and comparisons
        if (h == "+" || h == "-" || h == "*" || h == "/" || h == "quotient" || h == "remainder" ||
            h == "modulo" || h == "abs" || h == "min" || h == "max")
            return ev_arith(n, h, discard);
        if (h == "=" || h == "<" || h == ">" || h == "<=" || h == ">=")
            return ev_compare(n, h);
        if (h == "not" || h == "zero?" || h == "positive?" || h == "negative?" || h == "even?" ||
            h == "odd?") {
            if (!arity(n, 1, 1))
                return error_val();
            const Val a = ev(n.kids[1]);
            Val out;
            out.ty = Ty::of(TK::Bool);
            if (h == "not") {
                if (!expect(a, Ty::of(TK::Bool), n.kids[1], "the operand"))
                    return error_val();
                out.c = std::format("(!{})", a.c);
                return out;
            }
            const bool even_odd = h == "even?" || h == "odd?";
            if (a.ty.kind != TK::Int && (even_odd || a.ty.kind != TK::Float)) {
                if (a.ty.kind != TK::Error)
                    p_.diag(n.kids[1], "S006",
                            std::format("'{}' needs {}, got {}", h,
                                        even_odd ? "Int" : "Int or Float", show(a.ty)));
                return error_val();
            }
            const std::string zero = a.ty.kind == TK::Int ? "INT64_C(0)" : "0.0";
            if (h == "zero?")
                out.c = std::format("({} == {})", a.c, zero);
            else if (h == "positive?")
                out.c = std::format("({} > {})", a.c, zero);
            else if (h == "negative?")
                out.c = std::format("({} < {})", a.c, zero);
            else if (h == "even?")
                out.c = std::format("(({} % INT64_C(2)) == INT64_C(0))", a.c);
            else
                out.c = std::format("(({} % INT64_C(2)) != INT64_C(0))", a.c);
            return out;
        }
        if (h == "exact->inexact" || h == "inexact") {
            if (!arity(n, 1, 1))
                return error_val();
            const Val a = ev(n.kids[1]);
            if (!expect(a, Ty::of(TK::Int), n.kids[1], "the operand"))
                return error_val();
            Val out;
            out.ty = Ty::of(TK::Float);
            out.c = std::format("((double){})", a.c);
            return out;
        }
        if (h == "float->int") {
            if (!arity(n, 1, 1))
                return error_val();
            const Val a = ev(n.kids[1]);
            if (!expect(a, Ty::of(TK::Float), n.kids[1], "the operand"))
                return error_val();
            Val out;
            out.ty = Ty::of(TK::Int);
            out.c = std::format("aura_sub_f2i({})", a.c);
            return discard ? void_val() : out;
        }
        if (h == "bitwise-and" || h == "bitwise-ior" || h == "bitwise-xor" || h == "bitwise-not" ||
            h == "shift-left" || h == "shift-right") {
            // #5770: on Int; and/ior/xor/not cannot leave the fixnum range,
            // shift-left traps 1 like *, shift-right is arithmetic (floor)
            // Native U64 / I64: wrapping, shifts of 0..63 (trap 1 outside),
            // shift-right is logical for U64 and arithmetic for I64.
            const bool unary = h == "bitwise-not";
            if (!arity(n, unary ? 1 : 2, unary ? 1 : 2))
                return error_val();
            const bool shift = h == "shift-left" || h == "shift-right";
            Val a;
            Val b;
            if (unary) {
                a = ev(n.kids[1]);
            } else if (shift) {
                // the count is an Int; only the value takes the context type
                const bool lit_first = is_int_literal(n.kids[1]);
                if (!lit_first)
                    a = ev(n.kids[1]);
                b = ev_hint(n.kids[2], nullptr);
                if (lit_first) {
                    const Ty* hint = hint_ != nullptr && hint_->wide64() ? hint_ : nullptr;
                    a = ev_hint(n.kids[1], hint);
                }
            } else {
                auto vals = ev_operands(std::span(n.kids).subspan(1), hint_);
                a = vals[0];
                b = vals[1];
            }
            if (a.ty.kind == TK::Error)
                return error_val();
            if (a.ty.wide64()) {
                Val out;
                out.ty = a.ty;
                const std::string_view pfx = a.ty.is_signed ? "i64" : "u64";
                if (unary) {
                    out.c = std::format("(({})~{})", p_.c_type(a.ty), a.c);
                    return discard ? void_val() : out;
                }
                if (!shift) {
                    if (b.ty.kind == TK::Error)
                        return error_val();
                    if (!same(b.ty, a.ty)) {
                        p_.diag(n.kids[2], "S007",
                                std::format("'{}' mixes {} and {}; convert explicitly", h,
                                            show(a.ty), show(b.ty)));
                        return error_val();
                    }
                    const std::string_view cop = h == "bitwise-and"   ? "&"
                                                 : h == "bitwise-ior" ? "|"
                                                                      : "^";
                    out.c = std::format("(({})({} {} {}))", p_.c_type(a.ty), a.c, cop, b.c);
                    return discard ? void_val() : out;
                }
                if (!expect(b, Ty::of(TK::Int), n.kids[2], "the shift count"))
                    return error_val();
                out.c = std::format("aura_sub_{}_{}({}, {})", pfx,
                                    h == "shift-left" ? "shl" : "shr", a.c, b.c);
                return bind(out.ty, out.c, n, discard, {}, "arith");
            }
            if (!expect(a, Ty::of(TK::Int), n.kids[1], "the operand"))
                return error_val();
            Val out;
            out.ty = Ty::of(TK::Int);
            if (unary) {
                out.c = std::format("aura_sub_bnot({})", a.c);
                return discard ? void_val() : out;
            }
            if (!expect(b, Ty::of(TK::Int), n.kids[2], "the operand"))
                return error_val();
            const std::string_view fn = h == "bitwise-and"   ? "band"
                                        : h == "bitwise-ior" ? "bor"
                                        : h == "bitwise-xor" ? "bxor"
                                        : h == "shift-left"  ? "shl"
                                                             : "shr";
            out.c = std::format("aura_sub_{}({}, {})", fn, a.c, b.c);
            if (h == "shift-left" || h == "shift-right")
                return bind(out.ty, out.c, n, discard, {}, "arith");
            return discard ? void_val() : out;
        }
        if (h == "mmio-read8" || h == "mmio-read16" || h == "mmio-read32" || h == "mmio-write8!" ||
            h == "mmio-write16!" || h == "mmio-write32!") {
            // #5770 step 3: a device register at an Int address, through a
            // volatile pointer; the address must be >= 0 and aligned (trap
            // 2), a written value must fit the width (trap 1)
            const bool write = h.starts_with("mmio-write");
            if (!arity(n, write ? 2 : 1, write ? 2 : 1))
                return error_val();
            const Val a = ev(n.kids[1]);
            if (!expect(a, Ty::of(TK::Int), n.kids[1], "the register address"))
                return error_val();
            const auto width = h.ends_with("8") || h.ends_with("8!")     ? "8"
                               : h.ends_with("16") || h.ends_with("16!") ? "16"
                                                                         : "32";
            if (write) {
                const Val v = ev(n.kids[2]);
                if (!expect(v, Ty::of(TK::Int), n.kids[2], "the register value"))
                    return error_val();
                stmt(std::format("aura_sub_mmio_w{}({}, {});", width, a.c, v.c), n, "deref");
                return void_val();
            }
            return bind(Ty::of(TK::Int), std::format("aura_sub_mmio_r{}({})", width, a.c), n,
                        discard, {}, "deref");
        }
        if (const auto cm = math_c_name(h); !cm.empty() && !p_.fn_index_.contains(h)) {
            // #5770 step 4: Float -> Float, as the interpreter's std::sin etc.
            // Hosted C calls <math.h>; --freestanding calls __builtin_<f>,
            // which the compiler inlines or turns into a libm call.
            const bool binary = h == "pow";
            if (!arity(n, binary ? 2 : 1, binary ? 2 : 1))
                return error_val();
            const Val a = ev(n.kids[1]);
            if (!expect(a, Ty::of(TK::Float), n.kids[1], "the operand"))
                return error_val();
            std::string args = a.c;
            if (binary) {
                const Val b = ev(n.kids[2]);
                if (!expect(b, Ty::of(TK::Float), n.kids[2], "the exponent"))
                    return error_val();
                args += ", " + b.c;
            }
            p_.uses_math_ = true;
            Val out;
            out.ty = Ty::of(TK::Float);
            out.c = std::format("{}{}({})", p_.opt_.freestanding ? "__builtin_" : "", cm, args);
            return discard ? void_val() : out;
        }
        if (h == "aref" || h == "aset!" || h == "alen")
            return ev_array(n, h, discard);
        if (h == "ptr-ref" || h == "ptr-set!")
            return ev_ptr(n, h, discard);
        if (const auto it = p_.accessors_.find(h); it != p_.accessors_.end())
            return ev_accessor(n, it->second, discard);
        if (const auto it = p_.fn_index_.find(h); it != p_.fn_index_.end())
            return ev_call(n, p_.functions_[it->second], discard, nullptr);
        if (const auto why = forbidden_reason(h); !why.empty()) {
            p_.diag(n, "S002", std::format("'{}' is not in the subset: {}", h, why));
            return error_val();
        }
        if (outer_has(h)) {
            p_.diag(n, "S009", std::format("lambda captures local '{}'", h));
            return error_val();
        }
        if (p_.poisoned_.contains(h))
            return error_val(); // the rejected field / struct is already reported
        if (const auto hint = math_hint(h); !hint.empty()) {
            p_.diag(n.kids[0], "S003", std::format("'{}' is not a subset primitive: {}", h, hint));
            return error_val();
        }
        p_.diag(n.kids[0], "S003",
                std::format("'{}' is not a subset primitive or a function of this file", h));
        return error_val();
    }

    Val FnEmitter::ev_if(const Node& n, bool discard) {
        if (!arity(n, 2, 3))
            return error_val();
        const Val c = ev(n.kids[1]);
        (void)expect(c, Ty::of(TK::Bool), n.kids[1], "the condition");
        const auto slot = placeholder(n);
        const auto result = fresh("r");
        open(std::format("if ({})", bare(c.c)), n);
        const Val a = ev_impl(n.kids[2], discard || n.kids.size() == 3);
        const bool has_value =
            !discard && n.kids.size() == 4 && a.ty.kind != TK::Void && a.ty.kind != TK::Error;
        if (has_value)
            stmt(std::format("{} = {};", result, a.c), n.kids[2]);
        close(n);
        Val out = void_val();
        if (n.kids.size() == 4) {
            open("else", n);
            const Ty* ehint = has_value && a.ty.wide64() ? &a.ty : hint_;
            Val b;
            {
                const HintScope hs(hint_, ehint);
                b = ev_impl(n.kids[3], discard || !has_value);
            }
            if (has_value) {
                if (expect(b, a.ty, n.kids[3], "the else branch"))
                    stmt(std::format("{} = {};", result, b.c), n.kids[3]);
            }
            close(n);
            if (has_value) {
                out.ty = a.ty;
                out.c = result;
                out.prov = prov_union(a.prov, b.prov);
                out_[slot].text =
                    std::format("{}{} = {};", decl_prefix(a.ty), result, default_value(a.ty));
            }
            if (a.ty.kind == TK::Error || b.ty.kind == TK::Error)
                return error_val();
        }
        return out;
    }

    Val FnEmitter::ev_cond(const Node& n, bool discard) {
        if (n.kids.size() < 2) {
            p_.diag(n, "S001", "(cond) needs at least one clause");
            return error_val();
        }
        const auto slot = placeholder(n);
        const auto result = fresh("r");
        std::optional<Ty> ty;
        Prov prov;
        bool has_else = false;
        int opened = 0;
        bool bad = false;
        for (std::size_t i = 1; i < n.kids.size(); ++i) {
            const Node& clause = n.kids[i];
            if (!clause.is_list() || clause.kids.size() < 2) {
                p_.diag(clause, "S001", "a cond clause is (test expr ...)");
                bad = true;
                break;
            }
            const auto body = std::span(clause.kids).subspan(1);
            const bool is_else = clause.kids[0].is_sym("else");
            if (is_else) {
                if (i + 1 != n.kids.size()) {
                    p_.diag(clause, "S001", "else must be the last cond clause");
                    bad = true;
                }
                has_else = true;
            } else {
                const Val c = ev(clause.kids[0]);
                (void)expect(c, Ty::of(TK::Bool), clause.kids[0], "the cond test");
                open(std::format("if ({})", bare(c.c)), clause);
            }
            Val v;
            {
                const Ty* chint = ty && ty->wide64() ? &*ty : hint_;
                const HintScope hs(hint_, chint);
                v = ev_body(body, clause, discard);
            }
            if (!discard && v.ty.kind != TK::Void && v.ty.kind != TK::Error) {
                if (!ty)
                    ty = v.ty;
                if (expect(v, *ty, body.back(), "the cond clause"))
                    stmt(std::format("{} = {};", result, v.c), body.back());
                prov = prov_union(prov, v.prov);
            } else if (v.ty.kind == TK::Error) {
                bad = true;
            }
            if (!is_else) {
                close(clause);
                open("else", clause);
                ++opened;
            }
        }
        for (int i = 0; i < opened; ++i)
            close(n);
        if (bad)
            return error_val();
        if (discard || !ty || !has_else) {
            if (ty && !has_else && !discard)
                p_.diag(n, "S006", "a cond whose value is used needs an else clause");
            return void_val();
        }
        out_[slot].text = std::format("{}{} = {};", decl_prefix(*ty), result, default_value(*ty));
        Val out;
        out.ty = *ty;
        out.c = result;
        out.prov = prov;
        return out;
    }

    Val FnEmitter::ev_when(const Node& n, bool unless) {
        if (n.kids.size() < 3) {
            p_.diag(n, "S021", std::format("({} test expr ...) needs a body", n.head()));
            return error_val();
        }
        const Val c = ev(n.kids[1]);
        (void)expect(c, Ty::of(TK::Bool), n.kids[1], "the condition");
        open(unless ? std::format("if (!{})", c.c) : std::format("if ({})", bare(c.c)), n);
        (void)ev_body(std::span(n.kids).subspan(2), n, true);
        close(n);
        return void_val();
    }

    Val FnEmitter::ev_and_or(const Node& n, bool is_and) {
        Val out;
        out.ty = Ty::of(TK::Bool);
        if (n.kids.size() == 1) {
            out.c = is_and ? "AURA_SUB_TRUE" : "AURA_SUB_FALSE";
            out.constant = true;
            return out;
        }
        const Val first = ev(n.kids[1]);
        if (!expect(first, Ty::of(TK::Bool), n.kids[1], "the operand"))
            return error_val();
        if (n.kids.size() == 2)
            return first;
        out.c = fresh("b");
        stmt(std::format("aura_sub_bool {} = {};", out.c, first.c), n);
        for (std::size_t i = 2; i < n.kids.size(); ++i) {
            open(is_and ? std::format("if ({})", bare(out.c)) : std::format("if (!{})", out.c),
                 n.kids[i]);
            const Val v = ev(n.kids[i]);
            if (expect(v, Ty::of(TK::Bool), n.kids[i], "the operand"))
                stmt(std::format("{} = {};", out.c, v.c), n.kids[i]);
            close(n.kids[i]);
        }
        return out;
    }

    Val FnEmitter::ev_let(const Node& n, bool discard, Tail* tail) {
        const bool star = n.head() == "let*";
        if (n.kids.size() < 3 || !n.kids[1].is_list()) {
            p_.diag(n, "S001",
                    std::format("({} ((name expr) ...) body ...) is malformed", n.head()));
            return error_val();
        }
        std::vector<std::pair<std::string, Var>> pending;
        if (star)
            push_scope();
        for (const auto& b : n.kids[1].kids) {
            if (!b.is_list() || b.kids.size() != 2 || b.kids[0].kind != NK::Sym) {
                p_.diag(b, "S001", "a binding is (name expr)");
                continue;
            }
            const Ty* bhint = nullptr;
            Ty bhint_ty;
            if (tail != nullptr && tail->want && tail->want->wide64() && n.kids.size() >= 3) {
                const Node& last = n.kids.back();
                if (last.is_sym(b.kids[0].text)) {
                    bhint_ty = *tail->want;
                    bhint = &bhint_ty;
                }
            }
            const Val v = ev_hint(b.kids[1], bhint);
            if (v.ty.kind == TK::Error)
                continue;
            if (v.ty.kind == TK::Void) {
                p_.diag(b.kids[1], "S006", "cannot bind a Void expression");
                continue;
            }
            Var var;
            var.ty = v.ty;
            var.prov = v.prov;
            var.region = v.region;
            if (v.ty.kind == TK::Region) {
                var.cname = v.c; // an alias of the same region
                var.assignable = false;
            } else {
                var.cname = fresh(sanitize(b.kids[0].text));
                stmt(std::format("{}{} = {};", decl_prefix(v.ty), var.cname, v.c), b, "decl");
            }
            if (star)
                bind_var(b.kids[0].text, std::move(var));
            else
                pending.emplace_back(b.kids[0].text, std::move(var));
        }
        if (!star) {
            push_scope();
            for (auto& [name, var] : pending)
                bind_var(name, std::move(var));
        }
        const auto body = std::span(n.kids).subspan(2);
        Val out = void_val();
        if (tail != nullptr)
            tail_body(body, n, *tail);
        else
            out = ev_body(body, n, discard);
        pop_scope();
        return out;
    }

    Val FnEmitter::ev_named_let(const Node& n, bool discard, Tail* tail) {
        // (let loop ((v init) ...) body ...)
        if (n.kids.size() < 4 || !n.kids[2].is_list()) {
            p_.diag(n, "S001", "(let name ((var init) ...) body ...) is malformed");
            return error_val();
        }
        const std::string name = n.kids[1].text;
        loop_store_.push_back(std::make_unique<LoopCtx>());
        LoopCtx* ctx = loop_store_.back().get();
        ctx->name = name;
        std::vector<std::pair<std::string, Var>> vars;
        bool bad = false;
        for (const auto& b : n.kids[2].kids) {
            if (!b.is_list() || b.kids.size() != 2 || b.kids[0].kind != NK::Sym) {
                p_.diag(b, "S001", "a loop binding is (name init)");
                bad = true;
                continue;
            }
            const Val v = ev(b.kids[1]);
            if (v.ty.kind == TK::Error) {
                bad = true;
                continue;
            }
            if (v.ty.kind == TK::Void || v.ty.kind == TK::Region || v.ty.kind == TK::Fn) {
                p_.diag(b.kids[1], "S006", std::format("a loop variable cannot be {}", show(v.ty)));
                bad = true;
                continue;
            }
            Var var;
            var.ty = v.ty;
            var.prov = v.prov;
            var.cname = fresh(sanitize(b.kids[0].text));
            stmt(std::format("{}{} = {};", decl_prefix(v.ty), var.cname, v.c), b, "decl");
            ctx->cvars.push_back(var.cname);
            ctx->tys.push_back(var.ty);
            ctx->provs.push_back(var.prov);
            vars.emplace_back(b.kids[0].text, std::move(var));
        }
        if (bad)
            return error_val();
        push_scope();
        for (auto& [vn, var] : vars) {
            var.assignable = var.ty.kind != TK::Ptr;
            bind_var(vn, std::move(var));
        }
        const auto body = std::span(n.kids).subspan(3);
        Val out = void_val();
        const LoopCtx* saved = nullptr;
        if (const auto it = loops_.find(name); it != loops_.end())
            saved = it->second;
        if (tail != nullptr && tail->to_return) {
            Tail inner = *tail;
            inner.loop = ctx;
            loops_.erase(name);
            open("for (;;)", n);
            loops_[name] = ctx;
            // the loop's own name is callable only in tail position (handled by
            // tail_loop_call before ev_list sees it)
            tail_body(body, n, inner);
            close(n);
        } else {
            const auto slot = placeholder(n);
            Tail inner;
            inner.to_return = false;
            inner.result_var = fresh("loop");
            inner.loop = ctx;
            inner.dest_depth = region_depth_;
            open("for (;;)", n);
            loops_[name] = ctx;
            tail_body(body, n, inner);
            close(n);
            if (inner.want && inner.want->kind != TK::Void && inner.want->kind != TK::Error) {
                out_[slot].text = std::format("{}{} = {};", decl_prefix(*inner.want),
                                              inner.result_var, default_value(*inner.want));
                out.ty = *inner.want;
                out.c = inner.result_var;
                out.prov = inner.prov;
            }
            if (tail != nullptr) {
                loops_.erase(name);
                if (saved != nullptr)
                    loops_[name] = saved;
                pop_scope();
                finish(out, *tail, n);
                return void_val();
            }
        }
        loops_.erase(name);
        if (saved != nullptr)
            loops_[name] = saved;
        pop_scope();
        (void)discard;
        return out;
    }

    Val FnEmitter::ev_set(const Node& n) {
        if (!arity(n, 2, 2) || n.kids[1].kind != NK::Sym) {
            p_.diag(n, "S001", "(set! name expr)");
            return error_val();
        }
        Var* var = lookup_mut(n.kids[1].text);
        if (var == nullptr) {
            if (p_.constants_.contains(n.kids[1].text) || p_.fn_index_.contains(n.kids[1].text))
                p_.diag(n.kids[1], "S018",
                        std::format("'{}' is a top-level constant or function; the subset has no "
                                    "mutable globals",
                                    n.kids[1].text));
            else if (outer_has(n.kids[1].text))
                p_.diag(n.kids[1], "S009",
                        std::format("lambda assigns captured local '{}'", n.kids[1].text));
            else
                p_.diag(n.kids[1], "S003", std::format("unbound name '{}'", n.kids[1].text));
            return error_val();
        }
        if (var->ty.kind == TK::Ptr || var->ty.kind == TK::Region || var->ty.kind == TK::Fn) {
            p_.diag(n, "S013",
                    std::format("'{}' is {}; a pointer, region or function variable is bound once "
                                "(its region is fixed where it is bound)",
                                n.kids[1].text, show(var->ty)));
            return error_val();
        }
        if (!var->assignable) {
            p_.diag(n, "S013", std::format("'{}' cannot be assigned", n.kids[1].text));
            return error_val();
        }
        const Val v = ev_hint(n.kids[2], &var->ty);
        if (expect(v, var->ty, n.kids[2], "the new value"))
            stmt(std::format("{} = {};", var->cname, v.c), n);
        return void_val();
    }

    Val FnEmitter::ev_with_region(const Node& n, bool discard, Tail* tail) {
        // (with-region CAP (lambda (r) body ...))
        if (n.kids.size() != 3 || n.kids[2].head() != "lambda" || n.kids[2].kids.size() < 3 ||
            !n.kids[2].kids[1].is_list() || n.kids[2].kids[1].kids.size() != 1 ||
            n.kids[2].kids[1].kids[0].kind != NK::Sym) {
            p_.diag(n, "S014", "expected (with-region CAPACITY (lambda (r) body ...))");
            return error_val();
        }
        std::int64_t cap = 0;
        const Node& capn = n.kids[1];
        if (capn.kind == NK::Int)
            cap = capn.ival;
        else if (capn.kind == NK::Sym && p_.constants_.contains(capn.text) &&
                 p_.constants_[capn.text].ty.kind == TK::Int)
            cap = p_.constants_[capn.text].ival;
        else {
            p_.diag(capn, "S022",
                    "region capacity must be an Int literal or top-level Int constant");
            return error_val();
        }
        constexpr std::int64_t kMaxCap = 1048576; // 1 << 20
        if (cap <= 0 || cap > kMaxCap) {
            p_.diag(
                capn, "S022",
                std::format("region capacity {} bytes is outside 1..{} (the buffer lives on the "
                            "C stack)",
                            cap, kMaxCap));
            return error_val();
        }
        const Node& lam = n.kids[2];
        const std::string rname = lam.kids[1].kids[0].text;
        f_.region_bytes += static_cast<std::uint64_t>(cap); // #5771
        std::size_t slot = 0;
        std::string result;
        if (tail == nullptr) {
            slot = placeholder(n);
            result = fresh("r");
        }
        const auto base = fresh(sanitize(rname));
        open("", n); // a C block bounds the buffer's lifetime
        out_.back().text = "{";
        ++region_depth_;
        stmt(std::format("_Alignas(16) unsigned char {}_buf[{}u];", base, cap), n, "region");
        stmt(std::format("aura_sub_region {}_hdr;", base), n, "region");
        stmt(std::format("aura_sub_region *const {} = &{}_hdr;", base, base), n, "region");
        stmt(std::format("aura_sub_region_init({}, {}_buf, (size_t){}u);", base, base, cap), n,
             "region");
        push_scope();
        Var rv;
        rv.cname = base;
        rv.ty = Ty::of(TK::Region);
        rv.region = new_region(region_depth_, std::format("region '{}' (line {})", rname, n.line));
        {
            // #5771: the allocs that run once on every entry are summed at
            // compile time, so a literal capacity that cannot hold them is S022
            auto& ri = regions_[static_cast<std::size_t>(rv.region)];
            ri.cap = static_cast<std::uint64_t>(cap);
            for (const auto& form : std::span(lam.kids).subspan(2))
                straight_allocs(form, rname, ri.straight);
        }
        rv.assignable = false;
        bind_var(rname, std::move(rv));
        const auto body = std::span(lam.kids).subspan(2);
        Val out = void_val();
        if (tail != nullptr) {
            tail_body(body, n, *tail);
        } else {
            const Val v = ev_body(body, n, discard);
            if (v.ty.kind == TK::Region) {
                p_.diag(body.back(), "S014", "a Region cannot leave with-region");
                out = error_val();
            } else if (v.ty.kind == TK::Ptr && max_depth(v.prov) >= region_depth_) {
                p_.diag(body.back(), "S011",
                        std::format("the value of with-region points into {}, which ends here",
                                    region_label(v.prov, region_depth_ - 1)));
                out = error_val();
            } else if (v.ty.kind != TK::Void && v.ty.kind != TK::Error && !discard) {
                stmt(std::format("{} = {};", result, v.c), body.back());
                out_[slot].text =
                    std::format("{}{} = {};", decl_prefix(v.ty), result, default_value(v.ty));
                out.ty = v.ty;
                out.c = result;
                out.prov = v.prov;
            } else if (v.ty.kind == TK::Error) {
                out = error_val();
            }
        }
        pop_scope();
        --region_depth_;
        close(n);
        return out;
    }

    Val FnEmitter::ev_alloc(const Node& n, bool discard) {
        if (!arity(n, 2, 2))
            return error_val();
        const Val r = ev(n.kids[1]);
        if (r.ty.kind != TK::Region) {
            if (r.ty.kind != TK::Error)
                p_.diag(
                    n.kids[1], "S014",
                    std::format("alloc needs a Region, got {}; every allocation names its region",
                                show(r.ty)));
            return error_val();
        }
        auto ty = p_.parse_type(n.kids[2], false, true, false);
        if (!ty)
            return error_val();
        if (ty->kind == TK::Array && ty->elem->kind == TK::Array) {
            p_.diag(n.kids[2], "S019", "arrays of arrays are not in subset v1");
            return error_val();
        }
        if (r.region >= 0) {
            auto& ri = regions_[static_cast<std::size_t>(r.region)];
            std::uint64_t sz = 0;
            std::uint64_t al = 1;
            if (ri.cap != 0 && !ri.overflowed && ri.straight.contains(&n) &&
                p_.c_size_align(*ty, sz, al)) {
                // #5771: aura_sub_alloc's rule: align the offset, then take sz
                const std::uint64_t off = (ri.used + al - 1) / al * al;
                if (off + sz > ri.cap) {
                    ri.overflowed = true;
                    p_.diag(n, "S022",
                            std::format("alloc of {} ({} bytes at offset {}) does not fit {}, "
                                        "which holds {} bytes: every call would trap 7",
                                        show(*ty), sz, off, ri.label, ri.cap));
                }
                ri.used = off + sz; // the C still emits, so its uses do not cascade
            }
        }
        std::string size_expr;
        std::string align_expr;
        if (ty->kind == TK::Array) {
            const auto el = p_.c_type(*ty->elem);
            size_expr = std::format("sizeof({}) * (size_t){}u", el, ty->len);
            align_expr = std::format("_Alignof({})", el);
        } else {
            const auto ct = p_.c_type(*ty);
            size_expr = std::format("sizeof({})", ct);
            align_expr = std::format("_Alignof({})", ct);
        }
        Ty pt = Ty::ptr(*ty, false);
        const auto ct = p_.c_type(pt);
        return bind(pt,
                    std::format("({})aura_sub_alloc({}, {}, {})", ct, r.c, size_expr, align_expr),
                    n, discard, Prov{r.region}, "alloc");
    }

    // Operands of an arithmetic, bitwise or comparison operator. Integer
    // literals take their type from the context: the expected type when it
    // is U64 / I64, otherwise the type of a non-literal operand. Literals
    // have no side effects, so evaluating the other operands first keeps
    // the left-to-right order of every effect.
    std::vector<Val> FnEmitter::ev_operands(std::span<const Node> args, const Ty* hint) {
        std::vector<Val> vals(args.size());
        std::vector<std::size_t> after(args.size(), 0);
        const bool hint_wide = hint != nullptr && hint->wide64();
        bool any_literal = false;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (is_int_literal(args[i])) {
                any_literal = true;
                continue;
            }
            vals[i] = ev(args[i]);
            after[i] = out_.size();
        }
        const Ty* lit_hint = hint_wide ? hint : nullptr;
        Ty found;
        if (any_literal && lit_hint == nullptr) {
            for (std::size_t i = 0; i < args.size(); ++i) {
                if (!is_int_literal(args[i]) && vals[i].ty.wide64()) {
                    found = vals[i].ty;
                    lit_hint = &found;
                    break;
                }
            }
        }
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (!is_int_literal(args[i]))
                continue;
            vals[i] = ev_hint(args[i], lit_hint);
            after[i] = out_.size();
        }
        // Left-to-right evaluation: a pure operand read before a later
        // operand emitted statements is captured first.
        for (std::size_t i = args.size(); i-- > 0;) {
            if (after[i] == out_.size() || vals[i].constant || vals[i].stable ||
                vals[i].ty.kind == TK::Void || vals[i].ty.kind == TK::Error ||
                vals[i].ty.kind == TK::Region)
                continue;
            const auto tmp = fresh("a");
            out_.insert(out_.begin() + static_cast<std::ptrdiff_t>(after[i]),
                        Line{std::format("{}{} = {};", decl_prefix(vals[i].ty), tmp, vals[i].c),
                             indent_, args[i].line, args[i].column, "stmt", f_.name});
            vals[i].c = tmp;
        }
        return vals;
    }

    // Explicit conversions between Int, U32, I32, U64 and I64. U32 / I32
    // are not value types, so they name the 32-bit range of an Int.
    //   int->u64  Int in 0..2^62-1, exact; negative traps 1
    //   u64->int  U64 <= 2^62-1, exact; otherwise trap 1
    //   int->i64  exact
    //   i64->int  I64 in the fixnum range, exact; otherwise trap 1
    //   u64->i64 / i64->u64  reinterpret the 64 bits
    //   u32->u64 / u32->i64  Int in 0..2^32-1, zero-extended; otherwise trap 1
    //   i32->i64 / i32->u64  Int in -2^31..2^31-1, sign-extended (then
    //                        reinterpreted as unsigned for u64); otherwise trap 1
    //   u64->u32 / i64->u32  low 32 bits, zero-extended, as Int
    //   i64->i32 / u64->i32  low 32 bits, sign-extended, as Int
    bool FnEmitter::wide_conversion(const Node& n, std::string_view h, bool discard, Val& out) {
        if (p_.fn_index_.contains(std::string(h)))
            return false;
        if (!arity(n, 1, 1)) {
            out = error_val();
            return true;
        }
        const auto src = h.substr(0, h.find('-'));
        const auto dst = h.substr(h.find('>') + 1);
        auto wide = [](std::string_view t, bool sgn) {
            Ty ty = Ty::of(TK::Int);
            if (t == "u64" || t == "i64") {
                ty.width = 64;
                ty.is_signed = sgn;
            }
            return ty;
        };
        const Ty from = wide(src, src == "i64" || src == "i32" || src == "int");
        const Ty to = wide(dst, dst == "i64" || dst == "i32" || dst == "int");
        const Val a = ev_hint(n.kids[1], &from);
        if (a.ty.kind == TK::Error) {
            out = error_val();
            return true;
        }
        if (!same(a.ty, from)) {
            p_.diag(n.kids[1], "S006",
                    std::format("'{}' converts {}, got {}", h, show(from), show(a.ty)));
            out = error_val();
            return true;
        }
        out = Val{};
        out.ty = to;
        out.c = std::format("aura_sub_{}_to_{}({})", src, dst, a.c);
        if (discard)
            out = void_val();
        return true;
    }

    Val FnEmitter::ev_arith(const Node& n, std::string_view op, bool discard) {
        const auto args = std::span(n.kids).subspan(1);
        if (args.empty()) {
            p_.diag(n, "S021", std::format("'{}' needs at least one argument", op));
            return error_val();
        }
        if ((op == "quotient" || op == "remainder" || op == "modulo" || op == "min" ||
             op == "max") &&
            args.size() != 2) {
            p_.diag(n, "S021", std::format("'{}' takes 2 arguments in the subset", op));
            return error_val();
        }
        if (op == "abs" && args.size() != 1) {
            p_.diag(n, "S021", "'abs' takes 1 argument");
            return error_val();
        }
        auto vals = ev_operands(args, hint_);
        Ty ty;
        for (std::size_t i = 0; i < vals.size(); ++i) {
            const auto& v = vals[i];
            if (v.ty.kind == TK::Error)
                return error_val();
            if (v.ty.kind != TK::Int && v.ty.kind != TK::Float) {
                p_.diag(args[i], "S006",
                        std::format("'{}' needs Int or Float, got {}", op, show(v.ty)));
                return error_val();
            }
            if (i == 0) {
                ty = v.ty;
            } else if (v.ty.kind != ty.kind) {
                p_.diag(args[i], "S007",
                        std::format("'{}' mixes Int and Float; the subset has no implicit numeric "
                                    "coercion (use exact->inexact)",
                                    op));
                return error_val();
            }
        }
        const bool is_int = ty.kind == TK::Int;
        if (is_int && ty.wide64()) {
            // Native 64-bit arithmetic wraps modulo 2^64; no fixnum trap.
            for (std::size_t i = 0; i < vals.size(); ++i) {
                if (!same(vals[i].ty, ty)) {
                    p_.diag(args[i], "S007",
                            std::format("'{}' mixes {} and {}; convert explicitly", op, show(ty),
                                        show(vals[i].ty)));
                    return error_val();
                }
            }
            if (op == "/") {
                p_.diag(n, "S007", "'/' is not defined on U64 / I64; use quotient");
                return error_val();
            }
            const std::string_view pfx = ty.is_signed ? "i64" : "u64";
            Val out;
            out.ty = ty;
            if (op == "abs") {
                if (!ty.is_signed) {
                    p_.diag(n, "S006", "'abs' is not defined on U64");
                    return error_val();
                }
                out.c = std::format("aura_sub_i64_abs({})", vals[0].c);
                return discard ? void_val() : out;
            }
            if (op == "min" || op == "max") {
                out.c = std::format("aura_sub_{}_{}({}, {})", pfx, op, vals[0].c, vals[1].c);
                return discard ? void_val() : out;
            }
            if (op == "-" && vals.size() == 1) {
                out.c = std::format("aura_sub_{}_neg({})", pfx, vals[0].c);
                return discard ? void_val() : out;
            }
            if (vals.size() == 1)
                return vals[0];
            std::string_view fn = "add";
            if (op == "-")
                fn = "sub";
            else if (op == "*")
                fn = "mul";
            else if (op == "quotient")
                fn = "quot";
            else if (op == "remainder")
                fn = "rem";
            else if (op == "modulo")
                fn = "mod";
            std::string acc = vals[0].c;
            for (std::size_t i = 1; i < vals.size(); ++i)
                acc = std::format("aura_sub_{}_{}({}, {})", pfx, fn, acc, vals[i].c);
            out.c = acc;
            return discard ? void_val() : out;
        }
        for (std::size_t i = 0; i < vals.size(); ++i) {
            if (vals[i].ty.wide64()) {
                p_.diag(args[i], "S007",
                        std::format("'{}' mixes {} and {}; convert explicitly", op,
                                    show(vals[i].ty), show(ty)));
                return error_val();
            }
        }
        if (is_int && op == "/") {
            p_.diag(n, "S007", "'/' on Int yields a rational or Float at run time; use quotient");
            return error_val();
        }
        if (!is_int && (op == "quotient" || op == "remainder" || op == "modulo")) {
            p_.diag(n, "S006", std::format("'{}' needs Int", op));
            return error_val();
        }
        Val out;
        out.ty = ty;
        if (!is_int) {
            // IEEE double arithmetic: pure, never traps.
            if (op == "abs") {
                out.c = std::format("aura_sub_fabs({})", vals[0].c);
            } else if (op == "min" || op == "max") {
                out.c = std::format("aura_sub_f{}({}, {})", op, vals[0].c, vals[1].c);
            } else if (op == "-" && vals.size() == 1) {
                out.c = std::format("(-{})", vals[0].c);
            } else {
                std::string acc = vals[0].c;
                for (std::size_t i = 1; i < vals.size(); ++i)
                    acc = std::format("({} {} {})", acc, op, vals[i].c);
                out.c = acc;
            }
            if (discard)
                return void_val();
            return out;
        }
        if (op == "min" || op == "max") {
            out.c = std::format("aura_sub_i{}({}, {})", op, vals[0].c, vals[1].c);
            return discard ? void_val() : out;
        }
        if (op == "abs")
            return bind(ty, std::format("aura_sub_iabs({})", vals[0].c), n, discard, {}, "arith");
        if (op == "-" && vals.size() == 1)
            return bind(ty, std::format("aura_sub_neg({})", vals[0].c), n, discard, {}, "arith");
        std::string_view helper;
        if (op == "+")
            helper = "aura_sub_add";
        else if (op == "-")
            helper = "aura_sub_sub";
        else if (op == "*")
            helper = "aura_sub_mul";
        else if (op == "quotient")
            helper = "aura_sub_quot";
        else if (op == "remainder")
            helper = "aura_sub_rem";
        else
            helper = "aura_sub_mod";
        if (vals.size() == 1)
            return vals[0]; // (+ x) / (* x)
        std::string acc = vals[0].c;
        for (std::size_t i = 1; i < vals.size(); ++i) {
            const bool last = i + 1 == vals.size();
            const Val step = bind(ty, std::format("{}({}, {})", helper, acc, vals[i].c), n,
                                  last && discard, {}, "arith");
            acc = step.c;
        }
        if (discard)
            return void_val();
        out.c = acc;
        return out;
    }

    Val FnEmitter::ev_compare(const Node& n, std::string_view op) {
        if (!arity(n, 2, 2))
            return error_val();
        auto vals = ev_operands(std::span(n.kids).subspan(1), nullptr);
        const auto& a = vals[0];
        const auto& b = vals[1];
        if (a.ty.kind != TK::Error && b.ty.kind != TK::Error && (a.ty.wide64() || b.ty.wide64()) &&
            !same(a.ty, b.ty)) {
            p_.diag(n, "S007",
                    std::format("'{}' compares {} with {}; convert explicitly", op, show(a.ty),
                                show(b.ty)));
            return error_val();
        }
        if (a.ty.kind == TK::Error || b.ty.kind == TK::Error)
            return error_val();
        if ((a.ty.kind != TK::Int && a.ty.kind != TK::Float) || a.ty.kind != b.ty.kind) {
            if (a.ty.kind == TK::Int || a.ty.kind == TK::Float)
                p_.diag(n, (b.ty.kind == TK::Int || b.ty.kind == TK::Float) ? "S007" : "S006",
                        std::format("'{}' compares {} with {}", op, show(a.ty), show(b.ty)));
            else
                p_.diag(n, "S006", std::format("'{}' needs Int or Float, got {}", op, show(a.ty)));
            return error_val();
        }
        Val out;
        out.ty = Ty::of(TK::Bool);
        out.c = std::format("({} {} {})", a.c, op == "=" ? "==" : op, b.c);
        return out;
    }

    Val FnEmitter::ev_accessor(const Node& n, const Accessor& acc, bool discard) {
        const auto& s = p_.structs_[acc.strukt];
        const auto& f = s.fields[acc.field];
        if (!arity(n, acc.access == Access::Get ? 1 : 2, acc.access == Access::Get ? 1 : 2))
            return error_val();
        const Val p = ev(n.kids[1]);
        if (p.ty.kind == TK::Error)
            return error_val();
        if (p.ty.kind != TK::Ptr || p.ty.elem->kind != TK::Struct || p.ty.elem->name != s.name) {
            p_.diag(n.kids[1], "S006",
                    std::format("'{}' needs (Ptr {}), got {}", n.head(), s.name, show(p.ty)));
            return error_val();
        }
        const bool through_const = p.ty.is_const;
        if (acc.access == Access::Set) {
            if (through_const) {
                p_.diag(n, "S020", std::format("write through (ConstPtr {})", s.name));
                return error_val();
            }
            if (f.ty.kind == TK::Struct || f.ty.kind == TK::Array) {
                p_.diag(n, "S023",
                        std::format("field '{}' is {}; set its members instead of copying it",
                                    f.name, show(f.ty)));
                return error_val();
            }
            const Val v = ev_hint(n.kids[2], &f.ty);
            if (!expect(v, value_ty(f.ty), n.kids[2], "the stored value"))
                return error_val();
            check_store(p, v, n);
            stmt(std::format("{}->{} = {};", p.c, f.c_name, narrow_store(f.ty, v.c)), n, "field");
            return void_val();
        }
        Val out;
        out.prov = p.prov;
        if (f.ty.kind == TK::Struct) {
            out.ty = Ty::ptr(f.ty, through_const);
            out.c = std::format("(&{}->{})", p.c, f.c_name);
        } else if (f.ty.kind == TK::Array) {
            out.ty = Ty::ptr(f.ty, through_const);
            out.c = std::format("(&{}->{}[0])", p.c, f.c_name);
        } else if (f.ty.kind == TK::Ptr) {
            out = bind(f.ty, std::format("{}->{}", p.c, f.c_name), n, false, p.prov, "field");
            stmt(std::format("if ({} == NULL) {{ aura_sub_fail(5); }}", out.c), n, "field");
            return discard ? void_val() : out;
        } else {
            out.ty = value_ty(f.ty);
            out.prov = {};
            out.c = narrow_load(f.ty, std::format("{}->{}", p.c, f.c_name));
        }
        return discard ? void_val() : out;
    }

    Val FnEmitter::ev_array(const Node& n, std::string_view op, bool discard) {
        const std::size_t want = op == "alen" ? 1 : (op == "aref" ? 2 : 3);
        if (!arity(n, want, want))
            return error_val();
        const Val a = ev(n.kids[1]);
        if (a.ty.kind == TK::Error)
            return error_val();
        if (a.ty.kind != TK::Ptr || a.ty.elem->kind != TK::Array) {
            p_.diag(n.kids[1], "S006",
                    std::format("'{}' needs (Ptr (Array T N)), got {}", op, show(a.ty)));
            return error_val();
        }
        const Ty& el = *a.ty.elem->elem;
        const auto len = a.ty.elem->len;
        if (op == "alen") {
            Val out;
            out.ty = Ty::of(TK::Int);
            out.c = c_int_literal(len);
            out.constant = true;
            return out;
        }
        const Val i = ev_hint(n.kids[2], nullptr);
        if (!expect(i, Ty::of(TK::Int), n.kids[2], "the index"))
            return error_val();
        const auto idx = std::format("{}[aura_sub_index({}, {})]", a.c, i.c, c_int_literal(len));
        if (op == "aset!") {
            if (a.ty.is_const) {
                p_.diag(n, "S020", "write through a ConstPtr array");
                return error_val();
            }
            if (el.kind == TK::Struct) {
                p_.diag(n, "S023",
                        "array element is a struct; set its fields instead of copying it");
                return error_val();
            }
            const Val v = ev_hint(n.kids[3], &el);
            if (!expect(v, value_ty(el), n.kids[3], "the stored value"))
                return error_val();
            check_store(a, v, n);
            stmt(std::format("{} = {};", idx, narrow_store(el, v.c)), n, "index");
            return void_val();
        }
        if (el.kind == TK::Struct)
            return bind(Ty::ptr(el, a.ty.is_const), std::format("(&{})", idx), n, discard, a.prov,
                        "index");
        Val out = bind(value_ty(el), narrow_load(el, idx), n, false,
                       el.kind == TK::Ptr ? a.prov : Prov{}, "index");
        if (el.kind == TK::Ptr)
            stmt(std::format("if ({} == NULL) {{ aura_sub_fail(5); }}", out.c), n, "index");
        return discard ? void_val() : out;
    }

    Val FnEmitter::ev_ptr(const Node& n, std::string_view op, bool discard) {
        if (!arity(n, op == "ptr-ref" ? 1 : 2, op == "ptr-ref" ? 1 : 2))
            return error_val();
        const Val p = ev(n.kids[1]);
        if (p.ty.kind == TK::Error)
            return error_val();
        if (p.ty.kind != TK::Ptr || !(p.ty.elem->scalar() || p.ty.elem->kind == TK::Ptr)) {
            p_.diag(n.kids[1], "S006",
                    std::format("'{}' needs a pointer to Int, Float, Bool or a pointer, got {}", op,
                                show(p.ty)));
            return error_val();
        }
        const Ty& to = *p.ty.elem;
        if (op == "ptr-set!") {
            if (p.ty.is_const) {
                p_.diag(n, "S020", "write through a ConstPtr");
                return error_val();
            }
            const Val v = ev_hint(n.kids[2], &to);
            if (!expect(v, to, n.kids[2], "the stored value"))
                return error_val();
            check_store(p, v, n);
            stmt(std::format("*{} = {};", p.c, v.c), n, "deref");
            return void_val();
        }
        if (to.kind == TK::Ptr) {
            Val out = bind(to, std::format("*{}", p.c), n, false, p.prov, "deref");
            stmt(std::format("if ({} == NULL) {{ aura_sub_fail(5); }}", out.c), n, "deref");
            return discard ? void_val() : out;
        }
        Val out;
        out.ty = to;
        out.c = std::format("(*{})", p.c);
        return discard ? void_val() : out;
    }

    Val FnEmitter::lift_lambda(const Node& lam, const Ty& fn_ty) {
        if (lam.kids.size() < 3 || !lam.kids[1].is_list()) {
            p_.diag(lam, "S001", "(lambda (param ...) body ...) is malformed");
            return error_val();
        }
        if (lam.kids[1].kids.size() != fn_ty.params.size()) {
            p_.diag(lam, "S021",
                    std::format("lambda takes {} parameter(s) but {} expects {}",
                                lam.kids[1].kids.size(), show(fn_ty), fn_ty.params.size()));
            return error_val();
        }
        for (const auto& pn : lam.kids[1].kids)
            if (pn.kind != NK::Sym) {
                p_.diag(pn, "S001", "a lambda parameter is a plain name");
                return error_val();
            }
        Function lifted;
        lifted.name = std::format("lambda@{}:{}", lam.line, lam.column);
        lifted.c_name = std::format("aura_sub_lambda{}", p_.lambda_counter_++);
        lifted.lifted = true;
        FnSig sig;
        sig.params = fn_ty.params;
        sig.ret = *fn_ty.ret;
        sig.line = lam.line;
        sig.column = lam.column;
        lifted.sig = std::move(sig);
        p_.functions_.push_back(std::move(lifted));
        const std::size_t idx = p_.functions_.size() - 1;
        f_.lifted_children.insert(p_.functions_[idx].name); // #5771 call graph
        p_.address_taken_.insert(p_.functions_[idx].name);
        std::vector<Line> lines;
        {
            // the lambda's own walker: outer locals are visible only to report S009
            FnEmitter inner(p_, p_.functions_[idx], lines, this);
            inner.emit(lam.kids[1].kids, std::span(lam.kids).subspan(2), lam);
        }
        for (auto& l : lines)
            p_.lifted_lines_.push_back(std::move(l));
        Val out;
        out.ty = fn_ty;
        out.c = p_.functions_[idx].internal_name();
        out.constant = true;
        return out;
    }

    Val FnEmitter::ev_fn_value_call(const Node& n, const Var& fv, bool discard) {
        const auto args = std::span(n.kids).subspan(1);
        if (args.size() != fv.ty.params.size()) {
            p_.diag(n, "S021",
                    std::format("'{}' takes {} argument(s), got {}", n.head(), fv.ty.params.size(),
                                args.size()));
            return error_val();
        }
        auto vals = ev_args(args, &fv.ty.params, n);
        f_.indirect_calls = true; // #5771: may reach any address-taken function
        std::string call = fv.cname + "(";
        for (std::size_t i = 0; i < vals.size(); ++i) {
            if (i != 0)
                call += ", ";
            call += vals[i].c;
        }
        call += ")";
        return bind(*fv.ty.ret, call, n, discard, {}, "call");
    }

    Val FnEmitter::ev_call(const Node& n, Function& callee, bool discard, Tail* tail) {
        (void)tail;
        if (!callee.sig || (callee.def == nullptr && !callee.external))
            return error_val(); // reported at the definition
        const auto& sig = *callee.sig;
        const auto args = std::span(n.kids).subspan(1);
        if (args.size() != sig.params.size()) {
            p_.diag(n, "S021",
                    std::format("'{}' takes {} argument(s), got {}", callee.name, sig.params.size(),
                                args.size()));
            return error_val();
        }
        auto vals = ev_args(args, &sig.params, n);
        Prov prov;
        std::string call = callee.internal_name() + "(";
        for (std::size_t i = 0; i < vals.size(); ++i) {
            if (i != 0)
                call += ", ";
            call += vals[i].c;
            if (vals[i].ty.kind == TK::Ptr)
                prov = prov_union(prov, vals[i].prov);
            if (vals[i].ty.kind == TK::Region && vals[i].region >= 0)
                prov = prov_union(prov, Prov{vals[i].region});
        }
        call += ")";
        f_.calls.insert(callee.name);
        if (sig.ret.kind == TK::Ptr && prov.empty())
            prov = {new_region(0, std::format("the result of '{}'", callee.name))};
        return bind(sig.ret, call, n, discard, sig.ret.kind == TK::Ptr ? prov : Prov{}, "call");
    }

    // ── Driver: collect, check, emit, render ────────────────────────────────

    bool Program::layout(Struct& s, std::set<std::string>& visiting) {
        if (s.laid_out)
            return true;
        if (visiting.contains(s.name)) {
            diag_at(s.line, s.column, "S019",
                    std::format("struct '{}' contains itself by value; use a (Ptr {}) field",
                                s.name, s.name));
            return false;
        }
        visiting.insert(s.name);
        std::uint64_t off = 0;
        std::uint64_t align = 1;
        bool ok = true;
        const auto size_align = [&](const Ty& t, std::uint64_t& sz, std::uint64_t& al) -> bool {
            switch (t.kind) {
                case TK::Int:
                case TK::Float:
                case TK::Ptr:
                    sz = t.narrow() ? t.width / 8U : 8U;
                    al = sz;
                    return true;
                case TK::Bool:
                    sz = 1;
                    al = 1;
                    return true;
                case TK::Struct: {
                    auto& inner = structs_[struct_index_.at(t.name)];
                    if (!layout(inner, visiting))
                        return false;
                    sz = inner.size;
                    al = inner.align;
                    return true;
                }
                default:
                    return false;
            }
        };
        for (auto& f : s.fields) {
            std::uint64_t sz = 0;
            std::uint64_t al = 1;
            std::uint64_t count = 1;
            const Ty* el = &f.ty;
            if (f.ty.kind == TK::Array) {
                el = f.ty.elem.get();
                count = static_cast<std::uint64_t>(f.ty.len);
            }
            if (!size_align(*el, sz, al)) {
                ok = false;
                continue;
            }
            if (el->kind == TK::Ptr)
                s.has_pointer = true;
            if (el->kind == TK::Struct && structs_[struct_index_.at(el->name)].has_pointer)
                s.has_pointer = true;
            off = (off + al - 1) / al * al;
            f.offset = off;
            off += sz * count;
            align = std::max(align, al);
        }
        s.size = (off + align - 1) / align * align;
        s.align = align;
        s.laid_out = ok;
        visiting.erase(s.name);
        return ok;
    }

    bool Program::c_size_align(const Ty& t, std::uint64_t& sz, std::uint64_t& al) const {
        switch (t.kind) {
            case TK::Int:
            case TK::Float:
            case TK::Ptr:
            case TK::Fn:
                sz = t.narrow() ? t.width / 8U : 8U;
                al = sz;
                return true;
            case TK::Bool:
                sz = 1;
                al = 1;
                return true;
            case TK::Struct: {
                const auto* st = find_struct(t.name);
                if (st == nullptr || !st->laid_out)
                    return false;
                sz = st->size;
                al = st->align;
                return true;
            }
            case TK::Array: {
                if (!t.elem || t.len <= 0 || !c_size_align(*t.elem, sz, al))
                    return false;
                sz *= static_cast<std::uint64_t>(t.len);
                return true;
            }
            default:
                return false;
        }
    }

    // #5771: the region bytes a call can put on the C stack, over the call
    // graph (direct calls, lifted lambdas, and for a call through a function
    // value every function whose address is taken). Tarjan SCCs: a cyclic
    // component with region bytes is unbounded, one without them only marks
    // the chain recursive (its frames are the C compiler's -fstack-usage).
    void Program::compute_stack_bounds() {
        std::map<std::string, const Function*> nodes;
        for (const auto& fn : functions_)
            if (fn.sig && (fn.def != nullptr || fn.lifted || fn.external) && !fn.def_failed)
                nodes.emplace(fn.name, &fn);
        const auto edges = [&](const Function& fn) {
            std::set<std::string> out;
            const auto add = [&](const std::set<std::string>& names) {
                for (const auto& c : names)
                    if (nodes.contains(c))
                        out.insert(c);
            };
            add(fn.calls);
            add(fn.lifted_children);
            if (fn.indirect_calls)
                add(address_taken_);
            return out;
        };
        std::map<std::string, std::set<std::string>> graph;
        for (const auto& [name, fn] : nodes)
            graph.emplace(name, edges(*fn));
        std::map<std::string, int> index;
        std::map<std::string, int> low;
        std::set<std::string> on_stack;
        std::vector<std::string> stack;
        std::map<std::string, std::size_t> comp_of;
        std::vector<std::vector<std::string>> comps; // reverse topological order
        int counter = 0;
        const auto strong = [&](const auto& self, const std::string& v) -> void {
            index[v] = low[v] = counter++;
            stack.push_back(v);
            on_stack.insert(v);
            for (const auto& w : graph[v]) {
                if (!index.contains(w)) {
                    self(self, w);
                    low[v] = std::min(low[v], low[w]);
                } else if (on_stack.contains(w)) {
                    low[v] = std::min(low[v], index[w]);
                }
            }
            if (low[v] == index[v]) {
                std::vector<std::string> comp;
                std::string w;
                do {
                    w = stack.back();
                    stack.pop_back();
                    on_stack.erase(w);
                    comp_of[w] = comps.size();
                    comp.push_back(w);
                } while (w != v);
                std::ranges::sort(comp);
                comps.push_back(std::move(comp));
            }
        };
        for (const auto& [name, _] : graph)
            if (!index.contains(name))
                strong(strong, name);
        std::vector<StackBound> cb(comps.size());
        for (std::size_t c = 0; c < comps.size(); ++c) { // successors come first
            const auto& comp = comps[c];
            bool cyclic = comp.size() > 1 || graph[comp[0]].contains(comp[0]);
            std::uint64_t own = 0;
            for (const auto& m : comp)
                own = std::max(own, nodes[m]->region_bytes);
            StackBound b;
            b.recursive = cyclic;
            std::uint64_t below = 0;
            bool bounded = true;
            for (const auto& m : comp)
                for (const auto& w : graph[m]) {
                    const auto wc = comp_of[w];
                    if (wc == c)
                        continue;
                    b.recursive = b.recursive || cb[wc].recursive;
                    if (!cb[wc].region) {
                        bounded = false;
                        if (b.cycle.empty())
                            b.cycle = cb[wc].cycle;
                    } else {
                        below = std::max(below, *cb[wc].region);
                    }
                }
            if (cyclic && own > 0) {
                bounded = false;
                b.cycle = comp;
            }
            if (bounded)
                b.region = own + below;
            cb[c] = std::move(b);
        }
        for (const auto& [name, c] : comp_of)
            stack_bounds_[name] = cb[c];
    }

    void Program::check_stack_budget() {
        // report at the source: a recursion that carries region buffers once,
        // and a function over the budget only when no callee already is
        std::set<std::vector<std::string>> cycles;
        for (const auto& fn : functions_) {
            const auto it = stack_bounds_.find(fn.name);
            if (it == stack_bounds_.end() || fn.def == nullptr)
                continue;
            const auto& b = it->second;
            const auto line = fn.def->line;
            const auto col = fn.def->column;
            if (!b.region) {
                if (std::ranges::find(b.cycle, fn.name) == b.cycle.end() ||
                    !cycles.insert(b.cycle).second)
                    continue;
                std::string chain;
                std::uint64_t per_level = 0;
                for (const auto& m : b.cycle) {
                    chain += (chain.empty() ? "" : ", ") + m;
                    for (const auto& g : functions_)
                        if (g.name == m)
                            per_level += g.region_bytes;
                }
                diag_at(line, col, "S022",
                        std::format("'{}' is recursive ({}) and every level puts {} bytes of "
                                    "region buffers on the C stack, so --max-stack {} cannot "
                                    "bound it",
                                    fn.name, chain, per_level, opt_.max_stack));
                continue;
            }
            if (*b.region <= opt_.max_stack)
                continue;
            bool callee_over = false;
            for (const auto& c : fn.calls) {
                const auto ct = stack_bounds_.find(c);
                if (ct != stack_bounds_.end() &&
                    (!ct->second.region || *ct->second.region > opt_.max_stack))
                    callee_over = true;
            }
            if (callee_over)
                continue;
            diag_at(line, col, "S022",
                    std::format("'{}' can put {} bytes of region buffers on the C stack "
                                "({} of its own), over --max-stack {}",
                                fn.name, *b.region, fn.region_bytes, opt_.max_stack));
        }
    }

    void Program::collect_prefix(const std::vector<Node>& forms) {
        // #5765: (c-prefix mb-) prepends mb_ to every exported function and
        // struct typedef; --prefix on the command line overrides it
        const Node* seen = nullptr;
        for (const auto& form : forms) {
            if (form.head() != "c-prefix")
                continue;
            if (seen != nullptr) {
                diag(form, "S018",
                     std::format("a second (c-prefix ...); the first is on line {}", seen->line));
                continue;
            }
            seen = &form;
            if (form.kids.size() != 2 || form.kids[1].kind != NK::Sym) {
                diag(form, "S016", "(c-prefix name-) takes one symbol, e.g. (c-prefix mb-)");
                continue;
            }
            if (opt_.prefix.empty())
                prefix_ = export_spelling(form.kids[1].text);
        }
        if (!opt_.prefix.empty())
            prefix_ = opt_.prefix;
        if (prefix_.empty())
            return;
        // the prefix must itself start a valid, non-reserved C identifier
        const std::string probe = prefix_ + "x";
        if (!c_identifier(probe) || prefix_.starts_with("aura_") ||
            probe.find("__") != std::string::npos ||
            (prefix_[0] == '_' &&
             (prefix_.size() == 1 || std::isupper(static_cast<unsigned char>(prefix_[1])) != 0))) {
            if (seen != nullptr && opt_.prefix.empty())
                diag(*seen, "S016",
                     std::format("C prefix '{}' does not start a valid non-reserved C identifier",
                                 prefix_));
            else
                diag_at(1, 1, "S016",
                        std::format("--prefix '{}' does not start a valid non-reserved C "
                                    "identifier",
                                    prefix_));
            prefix_.clear();
        }
    }

    void Program::collect(const std::vector<Node>& forms) {
        collect_prefix(forms);
        // #5770: required subset modules first (their structs are types here)
        for (const auto& form : forms)
            if (form.head() == "require" && form.kids.size() >= 2 &&
                form.kids[1].kind == NK::Other && form.kids[1].text == "string" &&
                form.kids[1].str != "std/csub" && !form.kids[1].str.starts_with("std/"))
                import_module(form);
        // pass 1: names of structs and constants (types and lengths refer to them)
        for (const auto& form : forms) {
            const auto h = form.head();
            if (h == "c-struct")
                collect_struct(form);
            else if (h == "define" && form.kids.size() >= 2 && form.kids[1].kind == NK::Sym)
                collect_define(form);
        }
        // pass 2: struct fields, signatures, functions, exports
        for (const auto& form : forms) {
            const auto h = form.head();
            if (h == "c-struct") {
                if (form.kids.size() < 3 || form.kids[1].kind != NK::Sym)
                    continue;
                const auto it = struct_index_.find(form.kids[1].text);
                if (it == struct_index_.end() || !structs_[it->second].fields.empty() ||
                    structs_[it->second].line != form.line)
                    continue;
                auto& s = structs_[it->second];
                std::set<std::string> seen;
                for (const auto& fd : form.kids | std::views::drop(2)) {
                    s.field_errors = true; // cleared below when the field is accepted
                    if (!fd.is_list() || fd.kids.size() != 2 || fd.kids[0].kind != NK::Sym) {
                        diag(fd, "S019", "a field is (name Type)");
                        continue;
                    }
                    const auto& fname = fd.kids[0].text;
                    const auto cfield = export_spelling(fname);
                    if (!c_identifier(cfield) || c_reserved(cfield, NameUse::Field)) {
                        diag(fd.kids[0], "S019",
                             std::format("field '{}' becomes C member '{}', which is not a valid "
                                         "C identifier or is reserved (a C/C++ keyword, a "
                                         "standard macro or type, '__', '_X' or 'aura_')",
                                         fname, cfield));
                        continue;
                    }
                    if (!seen.insert(cfield).second) {
                        diag(fd.kids[0], "S019", std::format("duplicate field '{}'", fname));
                        continue;
                    }
                    std::optional<Ty> ty;
                    {
                        const NarrowScope ns(narrow_ok_, true); // #5770: a U8 field
                        ty = parse_type(fd.kids[1], false, true, false);
                    }
                    if (!ty)
                        continue;
                    if (ty->kind == TK::Array && ty->elem->kind == TK::Array) {
                        diag(fd.kids[1], "S019", "arrays of arrays are not in subset v1");
                        continue;
                    }
                    if (ty->kind == TK::Fn) {
                        diag(fd.kids[1], "S019", "function-valued fields are not in subset v1");
                        continue;
                    }
                    s.fields.push_back(Field{fname, std::move(*ty), fd.line, fd.column, 0, cfield});
                    s.field_errors = false;
                    const std::string getter = std::format("{}-{}", s.name, fname);
                    const std::string setter = std::format("set-{}-{}!", s.name, fname);
                    accessors_[getter] = Accessor{it->second, s.fields.size() - 1, Access::Get};
                    accessors_[setter] = Accessor{it->second, s.fields.size() - 1, Access::Set};
                }
            } else if (h == "c-sig") {
                collect_sig(form);
            } else if (h == "c-extern") {
                collect_extern(form);
            } else if (h == "define") {
                if (form.kids.size() >= 2 && form.kids[1].kind == NK::Sym)
                    continue; // constants: pass 1
                collect_define(form);
            } else if (h == "c-export" || h == "c-export-runtime" || h == "c-prefix") {
                continue; // after every define is known / handled first
            } else if (h == "require") {
                const bool str = form.kids.size() >= 2 && form.kids[1].kind == NK::Other &&
                                 form.kids[1].text == "string";
                // std/csub, or another subset file (imported above, #5770)
                if (!str ||
                    (form.kids[1].str.starts_with("std/") && form.kids[1].str != "std/csub"))
                    diag(form, "S018",
                         "a subset file requires std/csub and other subset files only "
                         "(require \"./util\")");
            } else if (form.is_list() && !form.kids.empty()) {
                if (const auto why = forbidden_reason(h); !why.empty())
                    diag(form, "S002", std::format("'{}' is not in the subset: {}", h, why));
                else
                    diag(form, "S018",
                         std::format("top-level ({} ...) is not allowed; a subset file holds "
                                     "c-struct, c-sig, c-extern, define and c-export forms only",
                                     h.empty() ? "?" : h));
            } else {
                diag(form, "S018", "a bare top-level expression is not allowed in a subset file");
            }
        }
        // #5768: a rejected struct or field already has its diagnostic; its
        // name and accessors must not cascade into S003/S005 at every use
        for (const auto& form : forms) {
            if (form.head() != "c-struct" || form.kids.size() < 2 || form.kids[1].kind != NK::Sym)
                continue;
            const auto& sname = form.kids[1].text;
            if (find_struct(sname) == nullptr)
                poisoned_.insert(sname);
            for (const auto& fd : form.kids | std::views::drop(2)) {
                if (!fd.is_list() || fd.kids.empty() || fd.kids[0].kind != NK::Sym)
                    continue;
                const auto getter = std::format("{}-{}", sname, fd.kids[0].text);
                const auto setter = std::format("set-{}-{}!", sname, fd.kids[0].text);
                if (!accessors_.contains(getter))
                    poisoned_.insert(getter);
                if (!accessors_.contains(setter))
                    poisoned_.insert(setter);
            }
        }
        for (const auto& form : forms) {
            const auto h = form.head();
            if (h == "c-export" || h == "c-export-runtime")
                collect_export(form, h == "c-export-runtime");
        }
        std::set<std::string> visiting;
        for (auto& s : structs_)
            if (!s.fields.empty())
                (void)layout(s, visiting);
            else if (!s.field_errors)
                diag_at(s.line, s.column, "S019", std::format("struct '{}' has no fields", s.name));
    }

    void Program::check_exports() {
        std::map<std::string, std::string> c_names;
        // every name used inside a function body (a call or a function value)
        std::set<std::string> referenced;
        const std::function<void(const Node&)> walk = [&](const Node& n) {
            if (n.kind == NK::Sym)
                referenced.insert(n.text);
            for (const auto& k : n.kids)
                walk(k);
        };
        for (const auto& fn : functions_)
            if (!fn.lifted && fn.def != nullptr)
                for (const auto& form : fn.def->kids | std::views::drop(2))
                    walk(form);
        for (auto& fn : functions_) {
            if (fn.lifted || fn.external)
                continue;
            if (fn.def == nullptr) {
                if (fn.sig && !fn.def_failed)
                    diag_at(fn.sig->line, fn.sig->column, "S004",
                            std::format("c-sig for '{}' has no matching define", fn.name));
                continue;
            }
            if (!fn.sig) {
                if (fn.sig_failed)
                    continue;
                diag(*fn.def, "S004",
                     std::format("function '{}' has no (c-sig {} (ParamType ...) -> ReturnType)",
                                 fn.name, fn.name));
                continue;
            }
            const auto nparams = fn.def->kids[1].kids.size() - 1;
            if (nparams != fn.sig->params.size()) {
                diag(*fn.def, "S004",
                     std::format("'{}' has {} parameter(s) but its c-sig lists {}", fn.name,
                                 nparams, fn.sig->params.size()));
                fn.sig.reset();
                continue;
            }
            if (fn.exported) {
                fn.c_name = prefix_ + export_spelling(fn.name);
                if (!c_identifier(fn.c_name) || c_reserved(fn.c_name, NameUse::Export)) {
                    diag_at(fn.export_line, fn.export_column, "S016",
                            std::format("'{}' exports as C symbol '{}', which is not a valid "
                                        "C identifier or is reserved (a C/C++ keyword, a "
                                        "standard library name, '__', '_X' or 'aura_')",
                                        fn.name, fn.c_name));
                    continue;
                }
                if (referenced.contains(fn.name)) {
                    fn.impl_name = "aura_fn_" + sanitize(fn.name);
                    if (const auto [it, inserted] = c_names.emplace(fn.impl_name, fn.name);
                        !inserted)
                        diag(*fn.def, "S016",
                             std::format("'{}' and '{}' both map to C name '{}'", it->second,
                                         fn.name, fn.impl_name));
                }
                if (fn.runtime) {
                    bool bad = false;
                    for (const auto& t : fn.sig->params)
                        if (t.kind != TK::Int && t.kind != TK::Float)
                            bad = true;
                    if (fn.sig->ret.kind != TK::Int && fn.sig->ret.kind != TK::Float)
                        bad = true;
                    if (bad)
                        diag_at(
                            fn.export_line, fn.export_column, "S017",
                            std::format("'{}' is exported to the Aura runtime, so its signature "
                                        "may only use Int and Float: a region pointer must not "
                                        "reach the runtime heap, and Bool/Void have no std/ffi "
                                        "class",
                                        fn.name));
                }
            } else {
                fn.c_name = "aura_fn_" + sanitize(fn.name);
            }
            if (const auto [it, inserted] = c_names.emplace(fn.c_name, fn.name); !inserted)
                diag(*fn.def, "S016",
                     std::format("'{}' and '{}' both map to C name '{}'", it->second, fn.name,
                                 fn.c_name));
        }
    }

    Result Program::run(std::string_view source) {
        Result result;
        std::vector<Node> forms;
        {
            Reader reader(source);
            Diagnostic err;
            if (!reader.read_all(forms, err)) {
                result.diagnostics.push_back(std::move(err));
                return result;
            }
        }
        // #5768: without (require "std/csub" all:) the same file cannot run in
        // the interpreter (c-sig and friends are unbound there), so the
        // differential check would be impossible
        if (!std::ranges::any_of(forms,
                                 [](const Node& f) {
                                     return f.head() == "require" && f.kids.size() >= 2 &&
                                            f.kids[1].str == "std/csub";
                                 }) &&
            !forms.empty())
            diag(forms.front(), "S018",
                 "a subset file starts with (require \"std/csub\" all:), so the same source "
                 "also runs in the interpreter");
        collect(forms);
        check_exports();
        std::vector<Line> body;
        for (std::size_t i = 0; i < functions_.size(); ++i) {
            auto& fn = functions_[i];
            if (fn.lifted || fn.def == nullptr || !fn.sig)
                continue;
            // #5768: past the cap of 50 the walk goes on, counting only, so the
            // summary gives the real total
            FnEmitter emitter(*this, fn, body, nullptr);
            const auto& target = fn.def->kids[1];
            emitter.emit(std::span(target.kids).subspan(1), std::span(fn.def->kids).subspan(2),
                         *fn.def);
        }
        compute_stack_bounds(); // #5771
        if (opt_.max_stack != 0)
            check_stack_budget();
        if (functions_.empty() && diags_.empty())
            diag_at(1, 1, "S018",
                    "no function to compile: define one and list it in (c-export ...)");
        std::ranges::stable_sort(diags_, [](const Diagnostic& a, const Diagnostic& b) {
            return std::tie(a.line, a.column) < std::tie(b.line, b.column);
        });
        if (!diags_.empty()) {
            if (truncated_)
                diags_.push_back(
                    Diagnostic{0, 0, "S000",
                               std::format("stopped after {} diagnostics ({} in total)",
                                           kMaxDiagnostics, total_diags_)});
            result.diagnostics = std::move(diags_);
            result.diagnostic_total = total_diags_;
            return result;
        }
        result.header = render_header();
        result.c_source = render_c(body);
        if (!opt_.bridge_library.empty())
            result.bridge = render_bridge();
        return result;
    }

    [[nodiscard]] std::string guard_of(std::string_view header_name) {
        std::string g = "AURA_SUB_";
        for (const char c : header_name)
            g.push_back(std::isalnum(static_cast<unsigned char>(c)) != 0
                            ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                            : '_');
        return g;
    }

    constexpr std::string_view kCommonBlock = R"(#ifndef AURA_SUB_COMMON_DEFINED
#define AURA_SUB_COMMON_DEFINED 1
/* Shared by every header that aura --emit-c --no-runtime writes. */
#ifdef __cplusplus
typedef bool aura_sub_bool;
#define AURA_SUB_NORETURN [[noreturn]]
#else
typedef _Bool aura_sub_bool;
#define AURA_SUB_NORETURN _Noreturn
#endif
#define AURA_SUB_TRUE ((aura_sub_bool)1)
#define AURA_SUB_FALSE ((aura_sub_bool)0)
/* A region is a bump allocator over caller-owned bytes; it never frees
   piecemeal and never calls malloc. Initialise one around your own buffer
   (aligned to 16) to pass it to an exported function taking Region. */
typedef struct aura_sub_region {
    unsigned char *base;
    size_t used;
    size_t cap;
} aura_sub_region;
static inline void aura_sub_region_init(aura_sub_region *r, unsigned char *buf, size_t cap)
{
    r->base = buf;
    r->used = 0u;
    r->cap = cap;
}
/* Trap codes: 1 Int overflow, 2 index out of range, 3 division by zero,
   4 c-assert failed, 5 NULL pointer, 7 region capacity exhausted
   (6 is reserved). */
#endif
)";

    // #5764: the helpers are emitted only when the generated code names them
    // (plus their dependencies), so clang's -Wunused-function stays quiet.
    struct Helper {
        std::string_view name; // aura_sub_<name>
        std::string_view deps; // space-separated helper names, all earlier in the table
        std::string_view text;
    };
    constexpr std::array<Helper, 75> kHelperTable{{
        {"fixdefs", "",
         R"(/* ---- subset helpers (static; no runtime library) ----
   Aura Int is a 62-bit fixnum carried in int64_t (#5558): +, -, * and
   negation that leave [AURA_SUB_FIX_MIN, AURA_SUB_FIX_MAX] trap with
   code 1, as the interpreter raises "integer overflow"; abs, quotient and
   float->int saturate into that range, as the interpreter does. */
#define AURA_SUB_FIX_MAX INT64_C(4611686018427387903)
#define AURA_SUB_FIX_MIN (-INT64_C(4611686018427387903) - INT64_C(1))
)"},
        {"fix", "fixdefs fail",
         R"(static inline int64_t aura_sub_fix(int64_t v)
{
    if ((v > AURA_SUB_FIX_MAX) || (v < AURA_SUB_FIX_MIN)) {
        aura_sub_fail(1);
    }
    return v;
}
)"},
        {"sat", "fixdefs",
         R"(static inline int64_t aura_sub_sat(int64_t v)
{
    return (v > AURA_SUB_FIX_MAX) ? AURA_SUB_FIX_MAX : ((v < AURA_SUB_FIX_MIN) ? AURA_SUB_FIX_MIN : v);
}
)"},
        {"add", "fix fail",
         R"(static inline int64_t aura_sub_add(int64_t a, int64_t b)
{
    if (((b > INT64_C(0)) && (a > (INT64_MAX - b))) || ((b < INT64_C(0)) && (a < (INT64_MIN - b)))) {
        aura_sub_fail(1);
    }
    return aura_sub_fix(a + b);
}
)"},
        {"sub", "fix fail",
         R"(static inline int64_t aura_sub_sub(int64_t a, int64_t b)
{
    if (((b < INT64_C(0)) && (a > (INT64_MAX + b))) || ((b > INT64_C(0)) && (a < (INT64_MIN + b)))) {
        aura_sub_fail(1);
    }
    return aura_sub_fix(a - b);
}
)"},
        {"mul", "fix fail",
         R"(static inline int64_t aura_sub_mul(int64_t a, int64_t b)
{
    aura_sub_bool bad = AURA_SUB_FALSE;
    if (a > INT64_C(0)) {
        if (b > INT64_C(0)) {
            bad = (a > (INT64_MAX / b));
        } else {
            bad = (b < (INT64_MIN / a));
        }
    } else if (a < INT64_C(0)) {
        if (b > INT64_C(0)) {
            bad = (a < (INT64_MIN / b));
        } else {
            bad = (b < (INT64_MAX / a));
        }
    } else {
        bad = AURA_SUB_FALSE;
    }
    if (bad) {
        aura_sub_fail(1);
    }
    return aura_sub_fix(a * b);
}
)"},
        {"neg", "fix fail",
         R"(static inline int64_t aura_sub_neg(int64_t a)
{
    if (a == INT64_MIN) {
        aura_sub_fail(1);
    }
    return aura_sub_fix(-a);
}
)"},
        {"iabs", "fixdefs sat",
         R"(static inline int64_t aura_sub_iabs(int64_t a)
{
    if (a >= INT64_C(0)) {
        return aura_sub_sat(a);
    }
    return (a < -AURA_SUB_FIX_MAX) ? AURA_SUB_FIX_MAX : -a;
}
)"},
        {"divcheck", "fail",
         R"(static inline void aura_sub_divcheck(int64_t b)
{
    if (b == INT64_C(0)) {
        aura_sub_fail(3);
    }
}
)"},
        {"quot", "fixdefs divcheck sat",
         R"(static inline int64_t aura_sub_quot(int64_t a, int64_t b)
{
    aura_sub_divcheck(b);
    if (b == INT64_C(-1)) {
        return (a < -AURA_SUB_FIX_MAX) ? AURA_SUB_FIX_MAX : aura_sub_sat(-a);
    }
    return aura_sub_sat(a / b);
}
)"},
        {"rem", "divcheck",
         R"(static inline int64_t aura_sub_rem(int64_t a, int64_t b)
{
    aura_sub_divcheck(b);
    if (b == INT64_C(-1)) {
        return INT64_C(0);
    }
    return a % b;
}
)"},
        {"mod", "divcheck",
         R"(static inline int64_t aura_sub_mod(int64_t a, int64_t b)
{
    int64_t r;
    aura_sub_divcheck(b);
    if (b == INT64_C(-1)) {
        return INT64_C(0);
    }
    r = a % b;
    if ((r != INT64_C(0)) && ((r < INT64_C(0)) != (b < INT64_C(0)))) {
        r += b;
    }
    return r;
}
)"},
        {"imin", "",
         R"(static inline int64_t aura_sub_imin(int64_t a, int64_t b) { return (b < a) ? b : a; }
)"},
        {"imax", "",
         R"(static inline int64_t aura_sub_imax(int64_t a, int64_t b) { return (a < b) ? b : a; }
)"},
        {"fabs", "",
         R"(/* abs is std::abs in the interpreter: -0.0 gives +0.0 (#5763). */
static inline double aura_sub_fabs(double a) { return (a < 0.0) ? -a : ((a == 0.0) ? 0.0 : a); }
)"},
        {"fmin", "",
         R"(/* min/max: exactly the interpreter's std::min/std::max (#5763): the first
   argument wins unless the second compares strictly smaller (larger), so a
   NaN or a +0.0/-0.0 tie gives the same bits as the interpreter. */
static inline double aura_sub_fmin(double a, double b) { return (b < a) ? b : a; }
)"},
        {"fmax", "",
         R"(static inline double aura_sub_fmax(double a, double b) { return (a < b) ? b : a; }
)"},
        {"f2i", "fixdefs",
         R"(static inline int64_t aura_sub_f2i(double f)
{
    /* truncate toward zero, saturating like the interpreter's exact
       (NaN saturates to the maximum, as it does there) */
    if (!(f < 4611686018427387903.0)) {
        return AURA_SUB_FIX_MAX;
    }
    if (f <= -4611686018427387904.0) {
        return AURA_SUB_FIX_MIN;
    }
    return (int64_t)f;
}
)"},
        {"index", "fail",
         R"(static inline size_t aura_sub_index(int64_t i, int64_t n)
{
#ifndef AURA_SUB_NO_BOUNDS_CHECKS
    if ((i < INT64_C(0)) || (i >= n)) {
        aura_sub_fail(2);
    }
#else
    (void)n;
#endif
    return (size_t)i;
}
)"},
        {"alloc", "fail",
         R"(static inline void *aura_sub_alloc(aura_sub_region *r, size_t size, size_t align)
{
    size_t off = r->used;
    size_t i;
    unsigned char *p;
    if ((off % align) != 0u) {
        off += align - (off % align);
    }
    if ((off > r->cap) || (size > (r->cap - off))) {
        aura_sub_fail(7);
    }
    p = &r->base[off];
    for (i = 0u; i < size; ++i) {
        p[i] = 0u;
    }
    r->used = off + size;
    return p;
}
)"},
        {"band", "",
         R"(static inline int64_t aura_sub_band(int64_t a, int64_t b)
{
    return (int64_t)((uint64_t)a & (uint64_t)b);
}
)"},
        {"bor", "",
         R"(static inline int64_t aura_sub_bor(int64_t a, int64_t b)
{
    return (int64_t)((uint64_t)a | (uint64_t)b);
}
)"},
        {"bxor", "",
         R"(static inline int64_t aura_sub_bxor(int64_t a, int64_t b)
{
    return (int64_t)((uint64_t)a ^ (uint64_t)b);
}
)"},
        {"bnot", "",
         R"(static inline int64_t aura_sub_bnot(int64_t a)
{
    return (int64_t)(~(uint64_t)a);
}
)"},
        {"shl", "mul fail",
         R"(static inline int64_t aura_sub_shl(int64_t a, int64_t n)
{
    if ((n < INT64_C(0)) || (n > INT64_C(61))) {
        aura_sub_fail(1);
    }
    return aura_sub_mul(a, (int64_t)((uint64_t)1u << (uint64_t)n));
}
)"},
        {"shr", "fail",
         R"(static inline int64_t aura_sub_shr(int64_t a, int64_t n)
{
    int64_t r;
    if ((n < INT64_C(0)) || (n > INT64_C(63))) {
        aura_sub_fail(1);
    }
    if (a >= INT64_C(0)) {
        r = (int64_t)((uint64_t)a >> (uint64_t)n);
    } else {
        r = (int64_t)(~((~(uint64_t)a) >> (uint64_t)n));
    }
    return r;
}
)"},
        {"u8", "fail",
         R"(static inline uint8_t aura_sub_u8(int64_t v)
{
    if ((v < INT64_C(0)) || (v > INT64_C(255))) {
        aura_sub_fail(1);
    }
    return (uint8_t)v;
}
)"},
        {"u16", "fail",
         R"(static inline uint16_t aura_sub_u16(int64_t v)
{
    if ((v < INT64_C(0)) || (v > INT64_C(65535))) {
        aura_sub_fail(1);
    }
    return (uint16_t)v;
}
)"},
        {"u32", "fail",
         R"(static inline uint32_t aura_sub_u32(int64_t v)
{
    if ((v < INT64_C(0)) || (v > INT64_C(4294967295))) {
        aura_sub_fail(1);
    }
    return (uint32_t)v;
}
)"},
        {"i8", "fail",
         R"(static inline int8_t aura_sub_i8(int64_t v)
{
    if ((v < INT64_C(-128)) || (v > INT64_C(127))) {
        aura_sub_fail(1);
    }
    return (int8_t)v;
}
)"},
        {"i16", "fail",
         R"(static inline int16_t aura_sub_i16(int64_t v)
{
    if ((v < INT64_C(-32768)) || (v > INT64_C(32767))) {
        aura_sub_fail(1);
    }
    return (int16_t)v;
}
)"},
        {"i32", "fail",
         R"(static inline int32_t aura_sub_i32(int64_t v)
{
    if ((v < (-INT64_C(2147483647) - INT64_C(1))) || (v > INT64_C(2147483647))) {
        aura_sub_fail(1);
    }
    return (int32_t)v;
}
)"},
        {"mmio_r8", "fail",
         R"(/* #5770: device register access; the address is an Aura Int (R11.4/R11.6
   advisory: an integer becomes a pointer to a volatile register). */
static inline int64_t aura_sub_mmio_r8(int64_t a)
{
    if (a < INT64_C(0)) {
        aura_sub_fail(2);
    }
    return (int64_t)(*(volatile const uint8_t *)(uintptr_t)a);
}
)"},
        {"mmio_w8", "fail u8",
         R"(static inline void aura_sub_mmio_w8(int64_t a, int64_t v)
{
    if (a < INT64_C(0)) {
        aura_sub_fail(2);
    }
    *(volatile uint8_t *)(uintptr_t)a = aura_sub_u8(v);
}
)"},
        {"mmio_r16", "fail",
         R"(static inline int64_t aura_sub_mmio_r16(int64_t a)
{
    if ((a < INT64_C(0)) || ((a & INT64_C(1)) != INT64_C(0))) {
        aura_sub_fail(2);
    }
    return (int64_t)(*(volatile const uint16_t *)(uintptr_t)a);
}
)"},
        {"mmio_w16", "fail u16",
         R"(static inline void aura_sub_mmio_w16(int64_t a, int64_t v)
{
    if ((a < INT64_C(0)) || ((a & INT64_C(1)) != INT64_C(0))) {
        aura_sub_fail(2);
    }
    *(volatile uint16_t *)(uintptr_t)a = aura_sub_u16(v);
}
)"},
        {"mmio_r32", "fail",
         R"(static inline int64_t aura_sub_mmio_r32(int64_t a)
{
    if ((a < INT64_C(0)) || ((a & INT64_C(3)) != INT64_C(0))) {
        aura_sub_fail(2);
    }
    return (int64_t)(*(volatile const uint32_t *)(uintptr_t)a);
}
)"},
        {"mmio_w32", "fail u32",
         R"(static inline void aura_sub_mmio_w32(int64_t a, int64_t v)
{
    if ((a < INT64_C(0)) || ((a & INT64_C(3)) != INT64_C(0))) {
        aura_sub_fail(2);
    }
    *(volatile uint32_t *)(uintptr_t)a = aura_sub_u32(v);
}
)"},
        {"u64_add", "",
         R"(/* Native U64 / I64: arithmetic wraps modulo 2^64 (no fixnum trap). */
static inline uint64_t aura_sub_u64_add(uint64_t a, uint64_t b) { return (uint64_t)(a + b); }
)"},
        {"u64_sub", "",
         R"(static inline uint64_t aura_sub_u64_sub(uint64_t a, uint64_t b) { return (uint64_t)(a - b); }
)"},
        {"u64_mul", "",
         R"(static inline uint64_t aura_sub_u64_mul(uint64_t a, uint64_t b) { return (uint64_t)(a * b); }
)"},
        {"u64_neg", "",
         R"(static inline uint64_t aura_sub_u64_neg(uint64_t a) { return (uint64_t)(UINT64_C(0) - a); }
)"},
        {"u64_min", "",
         R"(static inline uint64_t aura_sub_u64_min(uint64_t a, uint64_t b) { return (b < a) ? b : a; }
)"},
        {"u64_max", "",
         R"(static inline uint64_t aura_sub_u64_max(uint64_t a, uint64_t b) { return (a < b) ? b : a; }
)"},
        {"i64_neg", "",
         R"(/* Signed 64-bit operations compute in uint64_t, so wraparound is defined. */
static inline int64_t aura_sub_i64_neg(int64_t a) { return (int64_t)(UINT64_C(0) - (uint64_t)a); }
)"},
        {"i64_add", "",
         R"(static inline int64_t aura_sub_i64_add(int64_t a, int64_t b)
{
    return (int64_t)((uint64_t)a + (uint64_t)b);
}
)"},
        {"i64_sub", "",
         R"(static inline int64_t aura_sub_i64_sub(int64_t a, int64_t b)
{
    return (int64_t)((uint64_t)a - (uint64_t)b);
}
)"},
        {"i64_mul", "",
         R"(static inline int64_t aura_sub_i64_mul(int64_t a, int64_t b)
{
    return (int64_t)((uint64_t)a * (uint64_t)b);
}
)"},
        {"i64_abs", "i64_neg",
         R"(static inline int64_t aura_sub_i64_abs(int64_t a)
{
    return (a < INT64_C(0)) ? aura_sub_i64_neg(a) : a;
}
)"},
        {"i64_min", "",
         R"(static inline int64_t aura_sub_i64_min(int64_t a, int64_t b) { return (b < a) ? b : a; }
)"},
        {"i64_max", "",
         R"(static inline int64_t aura_sub_i64_max(int64_t a, int64_t b) { return (a < b) ? b : a; }
)"},
        {"u64_quot", "fail",
         R"(static inline uint64_t aura_sub_u64_quot(uint64_t a, uint64_t b)
{
    if (b == UINT64_C(0)) {
        aura_sub_fail(3);
    }
    return a / b;
}
)"},
        {"u64_rem", "fail",
         R"(static inline uint64_t aura_sub_u64_rem(uint64_t a, uint64_t b)
{
    if (b == UINT64_C(0)) {
        aura_sub_fail(3);
    }
    return a % b;
}
)"},
        {"u64_mod", "u64_rem",
         R"(static inline uint64_t aura_sub_u64_mod(uint64_t a, uint64_t b) { return aura_sub_u64_rem(a, b); }
)"},
        {"i64_quot", "fail",
         R"(/* INT64_MIN / -1 wraps to INT64_MIN; INT64_MIN % -1 is 0. */
static inline int64_t aura_sub_i64_quot(int64_t a, int64_t b)
{
    if (b == INT64_C(0)) {
        aura_sub_fail(3);
    }
    if ((a == INT64_MIN) && (b == INT64_C(-1))) {
        return INT64_MIN;
    }
    return a / b;
}
)"},
        {"i64_rem", "fail",
         R"(static inline int64_t aura_sub_i64_rem(int64_t a, int64_t b)
{
    if (b == INT64_C(0)) {
        aura_sub_fail(3);
    }
    if (b == INT64_C(-1)) {
        return INT64_C(0);
    }
    return a % b;
}
)"},
        {"i64_mod", "i64_rem i64_add",
         R"(static inline int64_t aura_sub_i64_mod(int64_t a, int64_t b)
{
    int64_t r = aura_sub_i64_rem(a, b);
    if ((r != INT64_C(0)) && ((r < INT64_C(0)) != (b < INT64_C(0)))) {
        r = aura_sub_i64_add(r, b);
    }
    return r;
}
)"},
        {"u64_shl", "fail",
         R"(/* Shift counts are 0..63; outside traps 1. Right shift: logical (U64). */
static inline uint64_t aura_sub_u64_shl(uint64_t a, int64_t n)
{
    if ((n < INT64_C(0)) || (n > INT64_C(63))) {
        aura_sub_fail(1);
    }
    return (uint64_t)(a << (uint64_t)n);
}
)"},
        {"u64_shr", "fail",
         R"(static inline uint64_t aura_sub_u64_shr(uint64_t a, int64_t n)
{
    if ((n < INT64_C(0)) || (n > INT64_C(63))) {
        aura_sub_fail(1);
    }
    return a >> (uint64_t)n;
}
)"},
        {"i64_shl", "fail",
         R"(/* Shift counts are 0..63; outside traps 1. Right shift: arithmetic (I64). */
static inline int64_t aura_sub_i64_shl(int64_t a, int64_t n)
{
    if ((n < INT64_C(0)) || (n > INT64_C(63))) {
        aura_sub_fail(1);
    }
    return (int64_t)((uint64_t)a << (uint64_t)n);
}
)"},
        {"i64_shr", "fail",
         R"(static inline int64_t aura_sub_i64_shr(int64_t a, int64_t n)
{
    if ((n < INT64_C(0)) || (n > INT64_C(63))) {
        aura_sub_fail(1);
    }
    if (a >= INT64_C(0)) {
        return (int64_t)((uint64_t)a >> (uint64_t)n);
    }
    return (int64_t)(~((~(uint64_t)a) >> (uint64_t)n));
}
)"},
        {"u32_to_u64", "fail",
         R"(static inline uint64_t aura_sub_u32_to_u64(int64_t a)
{
    if ((a < INT64_C(0)) || (a > INT64_C(4294967295))) {
        aura_sub_fail(1);
    }
    return (uint64_t)a;
}
)"},
        {"i32_to_i64", "fail",
         R"(static inline int64_t aura_sub_i32_to_i64(int64_t a)
{
    if ((a < -INT64_C(2147483648)) || (a > INT64_C(2147483647))) {
        aura_sub_fail(1);
    }
    return a;
}
)"},
        {"int_to_u64", "fail",
         R"(/* Explicit conversions. A value outside the source range traps 1. */
static inline uint64_t aura_sub_int_to_u64(int64_t a)
{
    if (a < INT64_C(0)) {
        aura_sub_fail(1);
    }
    return (uint64_t)a;
}
)"},
        {"u64_to_int", "fail",
         R"(static inline int64_t aura_sub_u64_to_int(uint64_t a)
{
    if (a > UINT64_C(4611686018427387903)) {
        aura_sub_fail(1);
    }
    return (int64_t)a;
}
)"},
        {"int_to_i64", "",
         R"(static inline int64_t aura_sub_int_to_i64(int64_t a) { return a; }
)"},
        {"i64_to_int", "fail",
         R"(static inline int64_t aura_sub_i64_to_int(int64_t a)
{
    if ((a > INT64_C(4611686018427387903)) || (a < (-INT64_C(4611686018427387903) - INT64_C(1)))) {
        aura_sub_fail(1);
    }
    return a;
}
)"},
        {"u64_to_i64", "",
         R"(static inline int64_t aura_sub_u64_to_i64(uint64_t a) { return (int64_t)a; }
)"},
        {"i64_to_u64", "",
         R"(static inline uint64_t aura_sub_i64_to_u64(int64_t a) { return (uint64_t)a; }
)"},
        {"u32_to_i64", "u32_to_u64",
         R"(static inline int64_t aura_sub_u32_to_i64(int64_t a) { return (int64_t)aura_sub_u32_to_u64(a); }
)"},
        {"i32_to_u64", "i32_to_i64",
         R"(static inline uint64_t aura_sub_i32_to_u64(int64_t a) { return (uint64_t)aura_sub_i32_to_i64(a); }
)"},
        {"u64_to_u32", "",
         R"(static inline int64_t aura_sub_u64_to_u32(uint64_t a) { return (int64_t)(uint32_t)a; }
)"},
        {"i64_to_u32", "",
         R"(static inline int64_t aura_sub_i64_to_u32(int64_t a) { return (int64_t)(uint32_t)(uint64_t)a; }
)"},
        {"i64_to_i32", "",
         R"(static inline int64_t aura_sub_i64_to_i32(int64_t a)
{
    return (int64_t)(int32_t)(uint32_t)(uint64_t)a;
}
)"},
        {"u64_to_i32", "",
         R"(static inline int64_t aura_sub_u64_to_i32(uint64_t a) { return (int64_t)(int32_t)(uint32_t)a; }
)"},
    }};

    std::string Program::render_header() {
        const auto guard = guard_of(opt_.header_name);
        std::string h;
        h += std::format("/* Generated by aura --emit-c --no-runtime{} from {}. Do not edit.\n"
                         "   Subset rules and the C ABI: docs/subset-c.md (Aura #5574). */\n",
                         opt_.freestanding ? " --freestanding" : "", opt_.source_path);
        h += std::format("#ifndef {}\n#define {}\n\n#include <stddef.h>\n#include <stdint.h>\n\n",
                         guard, guard);
        h += "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n";
        h += kCommonBlock;
        h += "\n";
        if (opt_.freestanding) {
            h += "/* freestanding: the embedder defines this; it must not return. */\n"
                 "AURA_SUB_NORETURN void aura_sub_trap(int32_t code);\n\n";
        } else {
            h += "#ifdef AURA_SUB_USER_TRAP\n"
                 "/* defined by the embedder; it must not return. Without\n"
                 "   AURA_SUB_USER_TRAP a trap calls abort(). */\n"
                 "AURA_SUB_NORETURN void aura_sub_trap(int32_t code);\n#endif\n\n";
        }
        // #5770: required subset modules declare their structs and exports
        for (const auto& mh : module_headers_)
            h += std::format("#include \"{}\"\n", mh);
        if (!module_headers_.empty())
            h += "\n";
        // structs: forward typedefs, then by-value dependency order
        bool any_struct = false;
        for (const auto& s : structs_)
            if (!s.imported) {
                h += std::format("typedef struct {} {};\n", s.c_name, s.c_name);
                any_struct = true;
            }
        if (any_struct)
            h += "\n";
        std::set<std::string> done;
        std::function<void(const Struct&)> emit_struct = [&](const Struct& s) {
            if (done.contains(s.name) || s.imported)
                return;
            done.insert(s.name);
            for (const auto& f : s.fields) {
                const Ty* el = f.ty.kind == TK::Array ? f.ty.elem.get() : &f.ty;
                if (el->kind == TK::Struct)
                    emit_struct(structs_[struct_index_.at(el->name)]);
            }
            h += std::format("struct {} {{\n", s.c_name);
            for (const auto& f : s.fields) {
                if (f.ty.kind == TK::Array)
                    h += std::format("    {} {}[{}];\n", c_type(*f.ty.elem), f.c_name, f.ty.len);
                else {
                    const auto ct = c_type(f.ty);
                    h += std::format("    {}{}{};\n", ct, ct.ends_with('*') ? "" : " ", f.c_name);
                }
            }
            h += "};\n\n";
        };
        for (const auto& s : structs_)
            emit_struct(s);
        bool any = false;
        std::string protos;
        std::set<std::string> header_fn_types;
        for (const auto& fn : functions_) {
            if (!fn.exported || fn.lifted || !fn.sig)
                continue;
            for (const auto& t : fn.sig->params)
                if (t.kind == TK::Fn)
                    header_fn_types.insert(fn_typedef(t)); // #5770 step 3: callbacks
            std::string params;
            for (std::size_t i = 0; i < fn.sig->params.size(); ++i) {
                if (i != 0)
                    params += ", ";
                params += c_type(fn.sig->params[i]);
            }
            if (params.empty())
                params = "void";
            const auto ret = c_type(fn.sig->ret);
            protos += std::format("/* {} */\n{}{}{}({});\n", fn.sig->text, ret,
                                  ret.ends_with('*') ? "" : " ", fn.c_name, params);
            any = true;
        }
        if (!header_fn_types.empty()) {
            h += "/* callback types of the exported functions (#5770) */\n";
            for (const auto& td : fn_typedef_order_)
                for (const auto& name : header_fn_types)
                    if (td.find(std::format("(*{})", name)) != std::string::npos) {
                        h += td + "\n";
                        break;
                    }
            h += "\n";
        }
        h += protos;
        if (any)
            h += "\n";
        h += std::format("#ifdef __cplusplus\n}}\n#endif\n\n#endif /* {} */\n", guard);
        return h;
    }

    std::string Program::render_c(std::vector<Line>& body) {
        std::vector<std::string> pre;
        const auto add = [&](std::string_view text) {
            std::size_t start = 0;
            while (start <= text.size()) {
                const auto nl = text.find('\n', start);
                if (nl == std::string_view::npos) {
                    if (start < text.size())
                        pre.emplace_back(text.substr(start));
                    break;
                }
                pre.emplace_back(text.substr(start, nl - start));
                start = nl + 1;
            }
        };
        add(std::format("/* Generated by aura --emit-c --no-runtime{} from {}. Do not edit.\n"
                        "   No Aura runtime: no GC, no boxing, no libaura_rt. Memory comes only\n"
                        "   from regions; see docs/subset-c.md (Aura #5574). */",
                        opt_.freestanding ? " --freestanding" : "", opt_.source_path));
        add(std::format("#include \"{}\"", opt_.header_name));
        if (uses_math_ && !opt_.freestanding)
            add("#include <math.h>"); // #5770 step 4
        // #5770: the headers that declare the c-extern functions
        {
            std::vector<std::string> seen;
            for (const auto& fn : functions_) {
                if (!fn.external || fn.from_module || fn.header.empty() || !fn.sig ||
                    std::ranges::find(seen, fn.header) != seen.end())
                    continue;
                seen.push_back(fn.header);
                add(fn.header.front() == '<' ? std::format("#include {}", fn.header)
                                             : std::format("#include \"{}\"", fn.header));
            }
        }
        // #5764: emit only the helpers the code names, plus their dependencies
        std::set<std::string_view> used;
        {
            std::string all;
            for (const auto* lines : {&body, &lifted_lines_})
                for (const auto& l : *lines) {
                    all += l.text;
                    all += '\n';
                }
            const std::function<void(std::string_view)> need = [&](std::string_view name) {
                if (!used.insert(name).second)
                    return;
                for (const auto& hp : kHelperTable) {
                    if (hp.name != name)
                        continue;
                    std::string_view deps = hp.deps;
                    while (!deps.empty()) {
                        const auto sp = deps.find(' ');
                        need(deps.substr(0, sp));
                        deps =
                            sp == std::string_view::npos ? std::string_view{} : deps.substr(sp + 1);
                    }
                }
            };
            if (all.find("aura_sub_fail(") != std::string::npos)
                need("fail");
            for (const auto& hp : kHelperTable)
                if (hp.name != "fixdefs" &&
                    all.find(std::format("aura_sub_{}(", hp.name)) != std::string::npos)
                    need(hp.name);
        }
        // #5767: with --bridge, a trap inside a call that came through the
        // runtime bridge returns to the bridge shim (setjmp/longjmp) and is
        // reported as a catchable Aura error instead of ending the process.
        bool bridge_traps = false;
        if (!opt_.bridge_library.empty() && !opt_.freestanding)
            for (const auto& fn : functions_)
                if (fn.runtime && fn.sig)
                    bridge_traps = true;
        if (bridge_traps)
            used.insert("fail");
        if (used.contains("fail")) {
            if (opt_.freestanding) {
                add("static AURA_SUB_NORETURN void aura_sub_fail(int32_t code)\n{\n    "
                    "aura_sub_trap(code);\n}");
            } else {
                // The include stays above any code (MISRA C:2012 Rule 20.1, #5628).
                add("#ifndef AURA_SUB_USER_TRAP\n#include <stdlib.h>\n#endif");
                if (bridge_traps)
                    add("#include <setjmp.h>\n"
                        "/* #5767: armed by an aura_sub_bridge_* shim for the duration of one\n"
                        "   call from the Aura runtime; a trap then returns to that shim. */\n"
                        "static _Thread_local jmp_buf *aura_sub_bridge_jb = NULL;\n"
                        "static _Thread_local int32_t aura_sub_bridge_code = 0;");
                const std::string_view to_bridge =
                    bridge_traps ? "    if (aura_sub_bridge_jb != NULL) {\n"
                                   "        aura_sub_bridge_code = code;\n"
                                   "        longjmp(*aura_sub_bridge_jb, 1);\n"
                                   "    }\n"
                                 : "";
                add(std::format("#ifdef AURA_SUB_USER_TRAP\nstatic AURA_SUB_NORETURN void "
                                "aura_sub_fail(int32_t code)\n{{\n{}    aura_sub_trap(code);\n}}\n"
                                "#else\nstatic AURA_SUB_NORETURN void aura_sub_fail(int32_t "
                                "code)\n{{\n{}    (void)code;\n    abort();\n}}\n#endif",
                                to_bridge, to_bridge));
            }
        }
        for (const auto& hp : kHelperTable)
            if (used.contains(hp.name))
                add(hp.text);
        bool any_assert = false;
        for (const auto& s : structs_)
            if (s.laid_out && !s.imported)
                any_assert = true;
        if (any_assert) {
            add("/* ---- layout (LP64); the header is authoritative elsewhere ---- */");
            add("#if UINTPTR_MAX == 0xFFFFFFFFFFFFFFFFu");
            for (const auto& s : structs_) {
                if (!s.laid_out || s.imported)
                    continue;
                add(std::format("_Static_assert(sizeof({}) == {}u, \"layout of {} (#5578)\");",
                                s.c_name, s.size, s.name));
                add(std::format("_Static_assert(_Alignof({}) == {}u, \"layout of {} (#5578)\");",
                                s.c_name, s.align, s.name));
                for (const auto& f : s.fields)
                    add(std::format("_Static_assert(offsetof({}, {}) == {}u, \"layout of {} "
                                    "(#5578)\");",
                                    s.c_name, f.c_name, f.offset, s.name));
            }
            add("#endif");
        }
        for (const auto& fn : functions_)
            if (fn.external && fn.sig)
                for (const auto& t : fn.sig->params)
                    if (t.kind == TK::Fn)
                        (void)fn_typedef(t); // before the prototypes below
        for (const auto& td : fn_typedef_order_)
            add(td);
        // #5770: a c-extern without a header gets its prototype here
        for (const auto& fn : functions_) {
            if (!fn.external || fn.from_module || !fn.header.empty() || !fn.sig)
                continue;
            std::string params;
            for (std::size_t i = 0; i < fn.sig->params.size(); ++i) {
                if (i != 0)
                    params += ", ";
                params += c_type(fn.sig->params[i]);
            }
            if (params.empty())
                params = "void";
            const auto ret = c_type(fn.sig->ret);
            add(std::format("extern {}{}{}({});", ret, ret.ends_with('*') ? "" : " ", fn.c_name,
                            params));
        }
        // prototypes for internal functions, lifted lambdas and the static
        // bodies behind interposition-safe exports (#5765)
        for (const auto& fn : functions_) {
            if ((fn.exported && fn.impl_name.empty()) || !fn.sig ||
                (fn.def == nullptr && !fn.lifted))
                continue;
            std::string params;
            for (std::size_t i = 0; i < fn.sig->params.size(); ++i) {
                if (i != 0)
                    params += ", ";
                params += c_type(fn.sig->params[i]);
            }
            if (params.empty())
                params = "void";
            const auto ret = c_type(fn.sig->ret);
            add(std::format("static {}{}{}({});", ret, ret.ends_with('*') ? "" : " ",
                            fn.internal_name(), params));
        }
        // #5765: the exported symbol of a function the module also calls is a
        // wrapper; the module's own calls go to the static body above
        for (const auto& fn : functions_) {
            if (!fn.exported || fn.impl_name.empty() || !fn.sig || fn.def == nullptr)
                continue;
            std::string params;
            std::string args;
            for (std::size_t i = 0; i < fn.sig->params.size(); ++i) {
                if (i != 0) {
                    params += ", ";
                    args += ", ";
                }
                const auto ct = c_type(fn.sig->params[i]);
                params += std::format("{}{}a{}", ct, ct.ends_with('*') ? "" : " ", i);
                args += std::format("a{}", i);
            }
            if (params.empty())
                params = "void";
            const auto ret = c_type(fn.sig->ret);
            add(std::format("{}{}{}({})\n{{\n    {}{}({});\n}}", ret, ret.ends_with('*') ? "" : " ",
                            fn.c_name, params, fn.sig->ret.kind == TK::Void ? "" : "return ",
                            fn.impl_name, args));
        }
        if (bridge_traps) {
            // #5767: one shim per c-export-runtime function; the generated
            // .bridge.aura calls the shim, then aura_sub_bridge_last_trap()
            add("int64_t aura_sub_bridge_last_trap(void);\n"
                "int64_t aura_sub_bridge_last_trap(void)\n{\n"
                "    return (int64_t)aura_sub_bridge_code;\n}");
            for (const auto& fn : functions_) {
                if (!fn.runtime || !fn.sig)
                    continue;
                std::string params;
                std::string args;
                for (std::size_t i = 0; i < fn.sig->params.size(); ++i) {
                    if (i != 0) {
                        params += ", ";
                        args += ", ";
                    }
                    params += std::format("{} a{}", c_type(fn.sig->params[i]), i);
                    args += std::format("a{}", i);
                }
                if (params.empty())
                    params = "void";
                const auto ret = c_type(fn.sig->ret);
                const auto shim = "aura_sub_bridge_" + fn.c_name;
                add(std::format("{} {}({});", ret, shim, params));
                add(std::format("{} {}({})\n{{\n"
                                "    jmp_buf jb;\n"
                                "    jmp_buf *const saved = aura_sub_bridge_jb;\n"
                                "    volatile {} result = {};\n"
                                "    aura_sub_bridge_code = 0;\n"
                                "    if (setjmp(jb) == 0) {{\n"
                                "        aura_sub_bridge_jb = &jb;\n"
                                "        result = {}({});\n"
                                "    }}\n"
                                "    aura_sub_bridge_jb = saved;\n"
                                "    return result;\n}}",
                                ret, shim, params, ret,
                                fn.sig->ret.kind == TK::Float ? "0.0" : "INT64_C(0)",
                                fn.internal_name(), args));
            }
        }
        add("");
        // the typedefs may have grown while prototypes were spelled; they were
        // all registered during the walk, before render
        std::string out;
        std::size_t c_line = 0;
        for (const auto& l : pre) {
            out += l;
            out += '\n';
            ++c_line;
        }
        std::vector<std::pair<std::size_t, const Line*>> mapping;
        std::uint32_t predicted = 0; // the line the C compiler assigns next
        bool in_aura = false;
        const auto emit_lines = [&](const std::vector<Line>& lines) {
            for (const auto& l : lines) {
                if (l.text.empty() && l.kind != "blank")
                    continue;
                if (l.kind == "blank") {
                    out += '\n';
                    ++c_line;
                    if (in_aura)
                        ++predicted;
                    continue;
                }
                if (opt_.line_directives && l.src_line > 0 &&
                    (!in_aura || predicted != l.src_line)) {
                    out +=
                        std::format("#line {} \"{}\"\n", l.src_line, json_escape(opt_.source_path));
                    ++c_line;
                    predicted = l.src_line;
                    in_aura = true;
                }
                out += std::string(static_cast<std::size_t>(l.indent) * 4, ' ');
                out += l.text;
                out += '\n';
                ++c_line;
                ++predicted;
                if (l.src_line > 0)
                    mapping.emplace_back(c_line, &l);
            }
        };
        emit_lines(lifted_lines_);
        emit_lines(body);
        map_json_ = render_map(mapping);
        return out;
    }

    std::string
    Program::render_map(const std::vector<std::pair<std::size_t, const Line*>>& mapping) {
        std::string j = "{\n";
        j += "  \"version\": 1,\n";
        j += std::format("  \"source\": \"{}\",\n", json_escape(opt_.source_path));
        j += std::format("  \"c\": \"{}\",\n", json_escape(opt_.c_name));
        j += std::format("  \"line_directives\": {},\n", opt_.line_directives ? "true" : "false");
        j += "  \"boilerplate\": \"C lines before the first mapped entry are the shared helper "
             "prologue (overflow, index, trap and region helpers) and the layout checks; they have "
             "no Aura source position. Every helper call site is mapped.\",\n";
        j += "  \"entries\": [\n";
        for (std::size_t i = 0; i < mapping.size(); ++i) {
            const auto& [c_line, l] = mapping[i];
            j +=
                std::format("    {{\"c_line\": {}, \"line\": {}, \"column\": {}, \"kind\": \"{}\", "
                            "\"function\": \"{}\"}}{}\n",
                            c_line, l->src_line, l->src_col, json_escape(l->kind),
                            json_escape(l->function), i + 1 == mapping.size() ? "" : ",");
        }
        j += "  ],\n  \"functions\": [\n";
        bool first = true;
        for (const auto& fn : functions_) {
            if (!fn.sig || (fn.def == nullptr && !fn.lifted))
                continue;
            if (!first)
                j += ",\n";
            first = false;
            std::string contracts = std::format("{{\"kind\": \"c-sig\", \"line\": {}, \"text\": "
                                                "\"{}\"}}",
                                                fn.sig->line, json_escape(fn.sig->text));
            for (const auto& [line, text] : fn.asserts)
                contracts +=
                    std::format(", {{\"kind\": \"c-assert\", \"line\": {}, \"text\": \"{}\"}}",
                                line, json_escape(text));
            std::string calls;
            for (const auto& c : fn.calls) {
                if (!calls.empty())
                    calls += ", ";
                calls += "\"" + json_escape(c) + "\"";
            }
            const auto line = fn.def != nullptr ? fn.def->line : fn.sig->line;
            // #5771: stack_bound is the worst-case region bytes along any call
            // chain, null when a chain recurses (frames then have no bound);
            // region_bound ignores recursion that carries no region buffer
            std::string stack_bound = "null";
            std::string region_bound = "null";
            bool recursive = false;
            if (const auto sb = stack_bounds_.find(fn.name); sb != stack_bounds_.end()) {
                recursive = sb->second.recursive;
                if (sb->second.region) {
                    region_bound = std::to_string(*sb->second.region);
                    if (!recursive)
                        stack_bound = region_bound;
                }
            }
            std::string params;
            for (const auto& t : fn.sig->params) {
                if (!params.empty())
                    params += ", ";
                params += "\"" + json_escape(show(t)) + "\"";
            }
            j += std::format(
                "    {{\"name\": \"{}\", \"c_name\": \"{}\", \"line\": {}, \"exported\": "
                "{}, \"runtime\": {}, \"params\": [{}], \"ret\": \"{}\", "
                "\"contracts\": [{}], \"calls\": [{}], \"region_bytes\": {}, "
                "\"stack_bound\": {}, \"region_bound\": {}, \"recursive\": {}}}",
                json_escape(fn.name), json_escape(fn.c_name), line, fn.exported ? "true" : "false",
                fn.runtime ? "true" : "false", params, json_escape(show(fn.sig->ret)), contracts,
                calls, fn.region_bytes, stack_bound, region_bound, recursive ? "true" : "false");
        }
        j += "\n  ],\n  \"structs\": [\n";
        for (std::size_t i = 0; i < structs_.size(); ++i) {
            const auto& s = structs_[i];
            std::string fields;
            for (std::size_t k = 0; k < s.fields.size(); ++k) {
                if (k != 0)
                    fields += ", ";
                fields += std::format(
                    "{{\"name\": \"{}\", \"c_name\": \"{}\", \"type\": \"{}\", \"offset\": {}}}",
                    s.fields[k].name, s.fields[k].c_name, json_escape(show(s.fields[k].ty)),
                    s.fields[k].offset);
            }
            j += std::format("    {{\"name\": \"{}\", \"c_name\": \"{}\", \"line\": {}, \"size\": "
                             "{}, \"align\": {}, \"fields\": [{}]}}{}\n",
                             s.name, s.c_name, s.line, s.size, s.align, fields,
                             i + 1 == structs_.size() ? "" : ",");
        }
        j += "  ]\n}\n";
        return j;
    }

    std::string Program::render_bridge() {
        std::string b;
        b += std::format(
            "; Generated by aura --emit-c --no-runtime --bridge from {}. Do not edit.\n",
            opt_.source_path);
        b += "; Calls into the pure-C functions listed in c-export-runtime, through std/ffi.\n"
             "; Boxing happens here: Int and Float cross as C int64_t / double; no region\n"
             "; pointer ever reaches the Aura heap (rule S017, docs/subset-c.md).\n"
             "; A trap inside the C code (#5767) comes back as an Aura error that try can\n"
             "; catch: \"subset C trap N: ...\" with N the trap code (docs/subset-c.md).\n";
        b += "(require \"std/ffi\" all:)\n";
        b += std::format("(define aura-sub-lib (c-load \"{}\"))\n",
                         json_escape(opt_.bridge_library));
        const bool traps = !opt_.freestanding;
        if (traps)
            b += "(define aura-sub-last-trap (c-func aura-sub-lib \"aura_sub_bridge_last_trap\" "
                 "\"() -> Int\"))\n"
                 "(define (aura-sub-trap-check name code value)\n"
                 "  (cond ((= code 0) value)\n"
                 "        ((= code 1) (error \"subset C trap 1: integer overflow in\" name))\n"
                 "        ((= code 2) (error \"subset C trap 2: index out of range in\" name))\n"
                 "        ((= code 3) (error \"subset C trap 3: division by zero in\" name))\n"
                 "        ((= code 4) (error \"subset C trap 4: c-assert failed in\" name))\n"
                 "        ((= code 5) (error \"subset C trap 5: NULL pointer in\" name))\n"
                 "        ((= code 7) (error \"subset C trap 7: region capacity exhausted in\" "
                 "name))\n"
                 "        (else (error \"subset C trap in\" name code))))\n";
        for (const auto& fn : functions_) {
            if (!fn.runtime || !fn.sig)
                continue;
            std::string sig = "(";
            std::string params;
            for (std::size_t i = 0; i < fn.sig->params.size(); ++i) {
                if (i != 0) {
                    sig += ' ';
                    params += ' ';
                }
                sig += show(fn.sig->params[i]);
                params += std::format("a{}", i);
            }
            sig += ") -> " + show(fn.sig->ret);
            if (!traps) {
                b += std::format("(define {} (c-func aura-sub-lib \"{}\" \"{}\"))\n", fn.name,
                                 fn.c_name, sig);
                continue;
            }
            const auto raw = std::format("aura-sub-raw-{}", sanitize(fn.name));
            b += std::format("(define {} (c-func aura-sub-lib \"aura_sub_bridge_{}\" \"{}\"))\n",
                             raw, fn.c_name, sig);
            b +=
                std::format("(define ({}{}{})\n  (let* ((v ({}{}{})) (code (aura-sub-last-trap)))\n"
                            "    (aura-sub-trap-check '{} code v)))\n",
                            fn.name, params.empty() ? "" : " ", params, raw,
                            params.empty() ? "" : " ", params, fn.name);
        }
        return b;
    }

} // namespace detail

export [[nodiscard]] Result compile(std::string_view source, const Options& options) {
    detail::Program program(options);
    auto result = program.run(source);
    if (result.ok())
        result.map_json = program.map_json_;
    return result;
}

// NOLINTEND(readability-identifier-length, misc-no-recursion,
// misc-non-private-member-variables-in-classes, bugprone-easily-swappable-parameters,
// bugprone-signed-bitwise, bugprone-unchecked-optional-access,
// cppcoreguidelines-pro-bounds-pointer-arithmetic, misc-const-correctness,
// misc-explicit-constructor, modernize-loop-convert, modernize-raw-string-literal,
// performance-faster-string-find, performance-prefer-single-char-overloads,
// performance-no-automatic-move)

} // namespace aura::compiler::subset_c
