module;
#include "core/ownership.hh" // Issue #4936: NoCopy

module aura.parser.parser;
import std;

namespace aura::parser::detail {

using namespace aura::ast;

namespace {

    // One allocation for prefix + text + suffix. Token text is already a view.
    [[nodiscard]] std::string concat3(std::string_view a, std::string_view b, std::string_view c) {
        std::string out;
        out.reserve(a.size() + b.size() + c.size());
        out.append(a);
        out.append(b);
        out.append(c);
        return out;
    }

    // Integer and float tokens are the whole lexeme. from_chars does not allocate
    // and does not throw; a partial match or a value outside the type is a miss.
    // Past int64, parse_number falls through to the float reader (#4462).
    [[nodiscard]] constexpr std::optional<std::int64_t>
    parse_i64_token(std::string_view text) noexcept {
        if (text.empty())
            return std::nullopt;
        std::int64_t value{};
        const char* const first = text.data();
        const char* const last = first + text.size();
        const std::from_chars_result res = std::from_chars(first, last, value);
        if (res.ec != std::errc{} || res.ptr != last)
            return std::nullopt;
        return value;
    }

    [[nodiscard]] std::optional<double> parse_f64_token(std::string_view text) noexcept {
        if (text.empty())
            return std::nullopt;
        double value{};
        const char* const first = text.data();
        const char* const last = first + text.size();
        const std::from_chars_result res = std::from_chars(first, last, value);
        if (res.ec != std::errc{} || res.ptr != last)
            return std::nullopt;
        return value;
    }

    static_assert(parse_i64_token("0") == 0);
    static_assert(parse_i64_token("1") == 1);
    static_assert(parse_i64_token("-42") == -42);
    static_assert(parse_i64_token("9223372036854775807") == 9223372036854775807LL);
    static_assert(!parse_i64_token("").has_value());
    static_assert(!parse_i64_token("-").has_value());
    static_assert(!parse_i64_token("1.5").has_value());
    static_assert(!parse_i64_token("9223372036854775808").has_value());

    // resolve() aliases the pool buffer. intern() may reallocate it, so the
    // name is copied before the call. Do not pass the view straight through.
    [[nodiscard]] SymId reintern_resolved(StringPool& pool, SymId id) {
        const std::string owned(pool.resolve(id));
        return pool.intern(owned);
    }

} // namespace

FlatParseResult parse(ParserState& s, std::string_view src,
                      std::span<const SourceLineOrigin> origins) {
    FlatParseResult r;
    try {
        // #5347: this assignment is the lexer the parse actually reads.
        // The one built in parse_to_flat is replaced here, so the file
        // baselines have to be applied again or a concatenated buffer
        // reports buffer lines in the message.
        s.lex = Lexer(src, origins);

        // Helper: record a parse error and skip to next recoverable point
        // Token kind to readable string for error messages
        auto token_desc = [&](const Token& t) -> std::string {
            switch (t.kind) {
                case TokenKind::Identifier:
                    return concat3("identifier '", t.text, "'");
                case TokenKind::Integer:
                    return concat3("integer '", t.text, "'");
                case TokenKind::Float:
                    return concat3("float '", t.text, "'");
                case TokenKind::String:
                    return concat3("string literal '", t.text, "'");
                case TokenKind::Bool:
                    return concat3("boolean '", t.text, "'");
                case TokenKind::Character: // Issue #4129
                    return concat3("character literal (code point ", t.text, ")");
                case TokenKind::LParen:
                    return "'('";
                case TokenKind::RParen:
                    return "')'";
                case TokenKind::Quote:
                    return "''";
                case TokenKind::QuasiQuote:
                    return "'`'";
                case TokenKind::Unquote:
                    return "','";
                case TokenKind::Dot:
                    return "'.'";
                case TokenKind::Ellipsis:
                    return "'...'";
                case TokenKind::EndOfFile:
                    return "end of input";
                case TokenKind::Error:
                    // Issue #4498: 1/2 lexes as one Error token.
                    if (!t.text.empty() && t.text.find('/') != std::string_view::npos &&
                        (std::isdigit(static_cast<unsigned char>(t.text[0])) || t.text[0] == '-'))
                        return concat3("unsupported rational literal '", t.text,
                                       "' (write a float such as 0.5, or (/ 1.0 2))");
                    return "invalid character";
                default:
                    return "token";
            }
        };

        // Record structured parse error with token location
        auto record_error = [&](std::string_view msg, std::optional<Token> err_tok = std::nullopt) {
            auto loc = err_tok ? aura::diag::SourceLocation{err_tok->line, err_tok->column, 0}
                               : aura::diag::SourceLocation{};
            // Both arms must be std::string: with a std::string_view arm the
            // conditional's common type is the view, and the temporary from
            // std::format dies at the end of this full expression — assigning
            // it below reads freed memory (ASan heap-use-after-free).
            auto formatted =
                loc.valid() ? std::format("{}: {}", loc.format(), msg) : std::string(msg);
            if (r.error.empty())
                r.error = formatted;
            r.errors.push_back(ParseError{std::string(msg), loc});
            // Skip tokens until we can try parsing again
            int depth = 0;
            while (!s.lex.eof()) {
                auto tok = s.lex.peek();
                if (depth == 0) {
                    // At top level, try to find the start of a new expression
                    if (tok.kind == TokenKind::LParen || tok.kind == TokenKind::Integer ||
                        tok.kind == TokenKind::Float || tok.kind == TokenKind::String ||
                        tok.kind == TokenKind::Identifier || tok.kind == TokenKind::Bool ||
                        tok.kind == TokenKind::Character || // Issue #4129: restart at a literal
                        tok.kind == TokenKind::Quote || tok.kind == TokenKind::QuasiQuote ||
                        tok.kind == TokenKind::Unquote) {
                        break;
                    }
                    s.lex.consume();
                } else {
                    // Inside parens, skip until matching close
                    if (tok.kind == TokenKind::RParen) {
                        depth--;
                    } else if (tok.kind == TokenKind::LParen) {
                        depth++;
                    }
                    s.lex.consume();
                }
            }
        };

        // Issue #4129: a malformed character literal must fail the form —
        // surface the deferred diagnostic, clear the root, and force
        // success=false so no caller evaluates a silently-truncated call.
        // Issue #4736 (reopened): the flush now carries the position that
        // s.defer() recorded, so an unclosed list/lambda reports WHERE the
        // required ')' was missing ("1:22: unclosed lambda ...") instead of a
        // bare message the eval face could not place.
        auto flush_deferred_char_error = [&r, &s]() {
            if (s.deferred_error.empty())
                return;
            auto loc = aura::diag::SourceLocation{s.deferred_line, s.deferred_column, 0};
            auto formatted = loc.valid() ? std::format("{}: {}", loc.format(), s.deferred_error)
                                         : s.deferred_error;
            if (r.error.empty())
                r.error = formatted;
            r.errors.push_back({s.deferred_error, loc});
            r.root = NULL_NODE;
            r.success = false;
        };

        r.root = parse_expr(s);
        if (r.root == NULL_NODE) {
            if (s.depth_exceeded) {
                record_error("depth exceeded", s.lex.peek());
                return r;
            }
            // Issue #4736 (reopened): flush the deferred diagnostic FIRST.
            // It is the specific cause (unclosed list / lambda / bad literal)
            // and it carries a location; record_error() below only fills
            // r.error when empty, so the located message wins over the
            // generic "expected expression" wording.
            flush_deferred_char_error();
            auto tok = s.lex.peek();
            if (tok.kind != TokenKind::EndOfFile) {
                record_error("expected expression, got " + token_desc(tok), tok);
            } else {
                record_error("expected expression, reached end of input");
            }
            // If we recovered but got nothing, return as failure
            if (r.root == NULL_NODE)
                return r;
        }

        // Check for multiple top-level expressions
        auto next = s.lex.peek();
        if (next.kind == TokenKind::EndOfFile || next.kind == TokenKind::Error) {
            // Issue #4498: a trailing 1/2 must fail, not end the program.
            if (next.kind == TokenKind::Error && s.deferred_error.empty() &&
                next.text.find('/') != std::string_view::npos && !next.text.empty() &&
                (std::isdigit(static_cast<unsigned char>(next.text[0])) || next.text[0] == '-'))
                s.deferred_error = concat3("rational literal '", next.text,
                                           "' is not supported; write a float (0.5) or (/ 1.0 2)");
            flush_deferred_char_error();
            r.success = r.root != NULL_NODE;
            return r;
        }

        // Issue #4272 / #3917 parity: extra close-paren at form top level is a
        // hard parse error for parse_to_flat (set-code / CompilerService), not
        // only the oneshot CLI sexp splitter. Soft set-code used to skip the
        // leftover ')' tokens, wrap the truncated prefix + trailing forms in
        // begin, and return success — host oneshot hard-failed (empty CASE)
        // while Soft scored full hits (soft_score_inflate / course-schedule).
        auto hard_fail_extra_close = [&](const Token& tok) {
            // Issue #4799: a nested bad literal ((list 1/3)) ends its list
            // early, so the parse stops at the leftover ')'. Report the
            // specific deferred cause first; "unexpected ')'" stays as a
            // secondary error.
            flush_deferred_char_error();
            auto loc = aura::diag::SourceLocation{tok.line, tok.column, 0};
            const std::string_view msg = "unexpected ')'";
            // std::string arm on both sides — see record_error above.
            auto formatted =
                loc.valid() ? std::format("{}: {}", loc.format(), msg) : std::string(msg);
            if (r.error.empty())
                r.error = formatted;
            r.errors.push_back(ParseError{std::string(msg), loc});
            r.root = NULL_NODE;
            r.success = false;
        };
        if (next.kind == TokenKind::RParen) {
            hard_fail_extra_close(next);
            return r;
        }

        // Multiple forms → wrap in begin
        std::vector<NodeId> exprs;
        exprs.push_back(r.root);
        do {
            auto e = parse_expr(s);
            if (e == NULL_NODE) {
                if (s.depth_exceeded) {
                    record_error("depth exceeded", s.lex.peek());
                    return r;
                }
                auto tok = s.lex.peek();
                if (tok.kind == TokenKind::RParen) {
                    // Issue #4272: do not skip-and-recover past top-level ')'
                    hard_fail_extra_close(tok);
                    return r;
                }
                if (tok.kind != TokenKind::EndOfFile) {
                    // Issue #4875: surface a specific deferred reader error
                    // (unterminated #|, bare #, bad literal) before the
                    // generic "expected expression" text. record_error only
                    // fills r.error when it is still empty.
                    flush_deferred_char_error();
                    record_error("expected expression, got " + token_desc(tok), tok);
                    e = parse_expr(s); // try again after skip
                    if (e == NULL_NODE && s.lex.peek().kind == TokenKind::RParen) {
                        hard_fail_extra_close(s.lex.peek());
                        return r;
                    }
                }
                if (s.lex.eof())
                    break;
            }
            if (e != NULL_NODE)
                exprs.push_back(e);
            if (s.lex.eof())
                break;
            next = s.lex.peek();
            if (next.kind == TokenKind::RParen) {
                hard_fail_extra_close(next);
                return r;
            }
        } while (next.kind != TokenKind::EndOfFile);

        r.root = s.flat.add_begin(exprs);
        r.success = !exprs.empty();
        flush_deferred_char_error();
        return r;
    } catch (const std::bad_alloc&) {
        r.success = false;
        r.error = "out of memory during parse";
        return r;
    } catch (const std::exception&) {
        r.success = false;
        r.error = "parse error";
        return r;
    }
}

// Issue #4760: quasiquote readers (defined after parse_list's prologue).
static NodeId read_quasiquote_4760(ParserState& s);
static NodeId read_unquote_operand_4760(ParserState& s);

static constexpr std::size_t kMaxParseDepth5496 = 500;

// Issue #5496: one guard shared by every recursive reader, not only
// parse_expr. match/case patterns reach parse_val -> parse_list without
// passing through parse_expr.
static bool enter_parse_depth(ParserState& s) {
    if (++s.depth > kMaxParseDepth5496) {
        --s.depth;
        s.depth_exceeded = true;
        return false;
    }
    return true;
}

struct ParseDepthScope5496 : ::aura::core::NoCopy {
    std::size_t& d;
    explicit ParseDepthScope5496(std::size_t& depth)
        : d(depth) {}
    ~ParseDepthScope5496() { --d; }
};

NodeId parse_expr(ParserState& s) {
    if (!enter_parse_depth(s))
        return NULL_NODE;
    // RAII depth decrement on any exit path
    struct DepthGuard : ::aura::core::NoCopy {
        std::size_t& d;
        ~DepthGuard() { --d; }
    } _dg{{}, s.depth};
    auto tok = s.lex.peek();
    switch (tok.kind) {
        case TokenKind::Integer:
            return parse_number(s, s.lex.consume());
        case TokenKind::Bool: {
            auto tok = s.lex.consume();
            const auto v = parse_i64_token(tok.text);
            if (!v)
                return NULL_NODE;
            auto id = s.flat.add_literal(*v);
            s.flat.set_marker(id, aura::ast::SyntaxMarker::BoolLiteral);
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        // Issue #4129: character literals evaluate to their code point —
        // the same integer value the char primitives already use (char?,
        // char->integer, char=? are int-based; string-ref yields int code
        // points). No second character value model is introduced.
        case TokenKind::Character: {
            auto tok = s.lex.consume();
            auto id = s.flat.add_literal(std::stoll(std::string(tok.text)));
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::Float:
            return parse_float(s, s.lex.consume());
        case TokenKind::String: {
            auto tok = s.lex.consume();
            // Issue #4348: Lexer::read_string already unescapes the escape
            // sequences into the token text. A second unescape pass here
            // handled only double-backslash and backslash-quote, which
            // double-unescaped sequences: "a\\\\b" (4) came out a\\b (3),
            // "x\\\\\"y" (4) came out x\"y (3). Use the lexer value
            // directly — one unescape per nesting level.
            auto id = s.flat.add_literalstring(s.pool.intern(tok.text));
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::Ellipsis: {
            s.lex.consume();
            return s.flat.add_variable(s.pool.intern("..."));
        }
        case TokenKind::Identifier: {
            auto tok = s.lex.consume();
            const std::string_view text = tok.text;
            // M4 &mut-x reader macro: &mut-x → (mut-borrow x). Issue #4807: must be
            // tested before the shorter &x prefix, which used to read it as
            // (borrow mut-x).
            // Issue #4806: |&x| / |&mut-x| are plain symbols (tok.quoted).
            if (!tok.quoted && text.size() > 5 && text.substr(0, 5) == "&mut-") {
                auto var_name = text.substr(5);
                auto inner = s.flat.add_variable(s.pool.intern(var_name));
                auto id = s.flat.add_mut_borrow(inner);
                s.flat.set_loc(id, tok.line, tok.column);
                return id;
            }
            // M4 &x reader macro: &x → (borrow x). Issue #4805: a name made
            // only of '&' (`&&`, `&&&`) is an ordinary symbol, not (borrow &).
            if (!tok.quoted && text.size() > 1 && text[0] == '&' &&
                text.find_first_not_of('&') != std::string_view::npos) {
                auto var_name = text.substr(1);
                auto inner = s.flat.add_variable(s.pool.intern(var_name));
                auto id = s.flat.add_borrow(inner);
                s.flat.set_loc(id, tok.line, tok.column);
                return id;
            }
            auto id = s.flat.add_variable(s.pool.intern(text));
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::Quote: {
            s.lex.consume(); // consume '
            ++s.quote_depth;
            auto quoted = parse_expr(s);
            --s.quote_depth;
            if (quoted == NULL_NODE)
                return NULL_NODE;
            auto id = s.flat.add_quote(quoted);
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::HashLParen: {
            // #(1 2 3) → (vector 1 2 3)
            s.lex.consume(); // consume #(
            auto vec_fun =
                s.flat.add_variable(s.pool.intern(s.quote_depth > 0 ? "#vector" : "vector"));
            std::vector<aura::ast::NodeId> args;
            while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
                auto arg = parse_expr(s);
                if (arg == NULL_NODE)
                    break;
                args.push_back(arg);
            }
            if (s.lex.peek().kind == TokenKind::RParen)
                s.lex.consume(); // consume )
            auto id = s.flat.add_call(vec_fun, args);
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::QuasiQuote: {
            s.lex.consume();                   // consume `
            auto id = read_quasiquote_4760(s); // Issue #4760
            if (id == NULL_NODE)
                return NULL_NODE;
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::Unquote: {
            s.lex.consume();                           // consume ,
            auto inner = read_unquote_operand_4760(s); // Issue #4760
            if (inner == NULL_NODE)
                return NULL_NODE;
            // Represent (unquote inner) as a Call to variable 'unquote'
            auto unquote_var = s.flat.add_variable(s.pool.intern("unquote"));
            auto id = s.flat.add_call(unquote_var, std::vector<aura::ast::NodeId>{inner});
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::UnquoteSplicing: {
            s.lex.consume();                           // consume ,@
            auto inner = read_unquote_operand_4760(s); // Issue #4760
            if (inner == NULL_NODE)
                return NULL_NODE;
            // Represent (unquote-splicing inner) as a Call to variable 'unquote-splicing'
            auto unsplice_var = s.flat.add_variable(s.pool.intern("unquote-splicing"));
            auto id = s.flat.add_call(unsplice_var, std::vector<aura::ast::NodeId>{inner});
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::LParen:
            s.lex.consume();
            return parse_list(s);
        case TokenKind::Error:
            // Issue #4129: malformed character literal (read_character
            // emits an Error whose text starts with "#\\"). Record the
            // deferred parse error instead of returning a silent
            // NULL_NODE that parse_list would consume as a closing ')'.
            // Issue #4736 (reopened): this site keeps its #4129 spelling —
            // scripts/check_character_literal_4129.py pins the exact guard and
            // the malformed-literal face does not need a position.
            // Issue #4875: a bare # or an unclosed block comment must not be
            // skipped silently by the tree-walker reader.
            if (tok.text == "#|" && s.deferred_error.empty()) {
                s.deferred_error = "unterminated block comment '#|'";
                s.deferred_line = tok.line;
                s.deferred_column = tok.column;
            }
            if (tok.text == "#" && s.deferred_error.empty()) {
                s.deferred_error = "invalid character '#'";
                s.deferred_line = tok.line;
                s.deferred_column = tok.column;
            }
            // Issue #4875: a stray |# (no open #|) and an unterminated
            // |symbol| used to drop the rest of the file silently.
            if (tok.text == "|#" && s.deferred_error.empty()) {
                s.deferred_error = "unexpected '|#' outside a block comment";
                s.deferred_line = tok.line;
                s.deferred_column = tok.column;
            } else if (tok.text.starts_with("|") && s.deferred_error.empty()) {
                s.deferred_error = "unterminated |symbol|: missing closing '|'";
                s.deferred_line = tok.line;
                s.deferred_column = tok.column;
            }
            if (tok.text.starts_with("#\\") && s.deferred_error.empty())
                s.deferred_error = concat3("malformed character literal '", tok.text, "'");
            // Issue #4498: 1/2 — exact rationals are not supported.
            if (tok.text.find('/') != std::string_view::npos && !tok.text.empty() &&
                (std::isdigit(static_cast<unsigned char>(tok.text[0])) || tok.text[0] == '-') &&
                s.deferred_error.empty()) {
                s.deferred_error = concat3("rational literal '", tok.text,
                                           "' is not supported; write a float (0.5) or (/ 1.0 2)");
                // Issue #4799: stamp the literal's own position (the token is
                // already consumed, so s.defer() would point past it).
                s.deferred_line = tok.line;
                s.deferred_column = tok.column;
            }
            // #5239: a lexer error token must never be dropped silently. Its
            // text is already the user-facing reason (e.g. an unterminated
            // string) and the token carries the start position.
            if (s.deferred_error.empty() && !tok.text.empty()) {
                s.deferred_error = std::string(tok.text);
                s.deferred_line = tok.line;
                s.deferred_column = tok.column;
            }
            return NULL_NODE;
        default:
            return NULL_NODE;
    }
}

NodeId parse_number(ParserState& s, Token tok) {
    // Issue #5529: the token's line/col must land on the node. A one-integer
    // edit finds that literal by source position. Dropping the location made
    // every integer read as 0:0, so the edit could not tell them apart.
    if (const auto v = parse_i64_token(tok.text)) {
        auto id = s.flat.add_literal(*v);
        if (id != NULL_NODE)
            s.flat.set_loc(id, tok.line, tok.column);
        return id;
    }
    // Issue #4462: past int64 is still a number. Store a float so the
    // reader does not drop the token. Values inside int64 stay integers
    // here; eval promotes the ones outside the fixnum domain.
    if (const auto f = parse_f64_token(tok.text)) {
        auto id = s.flat.add_literal_float(*f);
        if (id != NULL_NODE)
            s.flat.set_loc(id, tok.line, tok.column);
        return id;
    }
    return NULL_NODE;
}

NodeId parse_float(ParserState& s, Token tok) {
    if (const auto v = parse_f64_token(tok.text))
        return s.flat.add_literal_float(*v);
    return NULL_NODE;
}

// Issue #4760: quasiquote nesting level of the template being read. 0 = not
// inside an active template (plain code, or a plain quote). 1 = directly
// inside the outermost backquote: an unquote / unquote-splicing operand here
// is CODE (read with quote_depth 0, level 0). >1 = a nested backquote: its
// unquotes are data one level down. The template itself is read with
// quote_depth > 0, so special-form keywords inside it (let, cond, define, ...)
// keep their surface shape — the same data boundary #4743 gave quote.
// Thread-local rather than a ParserState field so the exported parser module
// interface is unchanged; every bracket restores it.
namespace {
    thread_local int t_qq_level_4760 = 0;
    struct QqLevelScope4760 {
        int saved_level;
        int saved_qdepth;
        int& qdepth;
        QqLevelScope4760(int& qd, int level, int qdepth_now)
            : saved_level(t_qq_level_4760)
            , saved_qdepth(qd)
            , qdepth(qd) {
            t_qq_level_4760 = level;
            qd = qdepth_now;
        }
        QqLevelScope4760(const QqLevelScope4760&) = delete;
        QqLevelScope4760& operator=(const QqLevelScope4760&) = delete;
        QqLevelScope4760(QqLevelScope4760&&) = delete;
        QqLevelScope4760& operator=(QqLevelScope4760&&) = delete;
        ~QqLevelScope4760() {
            t_qq_level_4760 = saved_level;
            qdepth = saved_qdepth;
        }
    };
} // namespace
NodeId expand_qq(ParserState& s, NodeId expr, int depth);
// Read the template after ` / (quasiquote. Active (outermost) templates expand
// to list-building code; a nested one stays the datum (quasiquote X).
static NodeId read_quasiquote_4760(ParserState& s) {
    if (t_qq_level_4760 > 0 || s.quote_depth > 0) {
        NodeId inner;
        {
            QqLevelScope4760 sc(s.quote_depth, t_qq_level_4760 > 0 ? t_qq_level_4760 + 1 : 0,
                                s.quote_depth + 1);
            inner = parse_expr(s);
        }
        if (inner == NULL_NODE)
            return NULL_NODE;
        auto qv = s.flat.add_variable(s.pool.intern("quasiquote"));
        return s.flat.add_call(qv, std::vector<aura::ast::NodeId>{inner});
    }
    NodeId quoted;
    {
        QqLevelScope4760 sc(s.quote_depth, 1, s.quote_depth + 1);
        quoted = parse_expr(s);
    }
    if (quoted == NULL_NODE)
        return NULL_NODE;
    return expand_qq(s, quoted, 0);
}
// Read the operand after , / ,@ / (unquote / (unquote-splicing.
static NodeId read_unquote_operand_4760(ParserState& s) {
    if (t_qq_level_4760 == 1) {
        QqLevelScope4760 sc(s.quote_depth, 0, 0);
        return parse_expr(s);
    }
    if (t_qq_level_4760 > 1) {
        QqLevelScope4760 sc(s.quote_depth, t_qq_level_4760 - 1, s.quote_depth);
        return parse_expr(s);
    }
    return parse_expr(s);
}

NodeId parse_case(ParserState& s);
NodeId parse_do(ParserState& s);
NodeId parse_let_values(ParserState& s, bool sequential);
NodeId parse_parameterize(ParserState& s); // Issue #5005

NodeId parse_list(ParserState& s) {
    if (!enter_parse_depth(s))
        return NULL_NODE;
    ParseDepthScope5496 _depth{s.depth};
    auto tok = s.lex.peek(); // '(' or first token
    // () → null sentinel (0), marked so eval/lowering can still tell the
    // empty list from the number 0 (issue #4635 follow-up).
    if (s.lex.peek().kind == TokenKind::RParen) {
        s.lex.consume();
        auto id = s.flat.add_literal(0);
        s.flat.set_marker(id, aura::ast::SyntaxMarker::EmptyList);
        s.flat.set_loc(id, tok.line, tok.column);
        return id;
    }
    auto f = s.lex.peek();
    // Issue #4743: the operand of quote / ' is DATA, not code. Desugaring
    // (if / let / define / cond / case / do / ...) applies only to forms the
    // evaluator runs, so inside quote the list keeps its surface shape: the
    // head stays a symbol atom and the tail stays its own list. Before this
    // boundary (quote (cond (a 1))) was EVALUATED to 1, (quote (define (f x) x))
    // came back as the lambda form, and (quote (if a b c)) hung the desugar
    // pass. Nested (quote ...) lists below are data too — the datum carries a
    // quote symbol, not a Quote node.
    // Issue #4760: (quasiquote X) is the long form of `X — it was an unbound
    // call. (unquote X) / (unquote-splicing X) inside an active template read
    // their operand the same way , and ,@ do.
    if (f.kind == TokenKind::Identifier &&
        ((f.text == "quasiquote" && (s.quote_depth == 0 || t_qq_level_4760 > 0)) ||
         ((f.text == "unquote" || f.text == "unquote-splicing") && t_qq_level_4760 > 0))) {
        const std::string head(f.text);
        s.lex.consume(); // the keyword
        NodeId id = head == "quasiquote" ? read_quasiquote_4760(s) : NULL_NODE;
        if (head != "quasiquote") {
            auto inner = read_unquote_operand_4760(s);
            if (inner != NULL_NODE) {
                auto uv = s.flat.add_variable(s.pool.intern(head));
                id = s.flat.add_call(uv, std::vector<aura::ast::NodeId>{inner});
            }
        }
        if (id == NULL_NODE) {
            skip_rparen(s);
            return NULL_NODE;
        }
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();
        else {
            s.defer("(" + head + " ...) takes exactly one operand");
            return NULL_NODE;
        }
        s.flat.set_loc(id, f.line, f.column);
        return id;
    }
    if (f.kind == TokenKind::Identifier && s.quote_depth == 0) {
        auto kw = f.text;
        if (kw == "if")
            return parse_if(s);
        if (kw == "lambda")
            return parse_lambda(s);
        if (kw == "let")
            return parse_let(s, false);
        if (kw == "let*")
            return parse_let_star(s);
        if (kw == "letrec")
            return parse_let(s, true);
        if (kw == "define")
            return parse_define(s);
        if (kw == "begin")
            return parse_begin(s);
        if (kw == "set!")
            return parse_set(s);
        if (kw == "quote")
            return parse_quote(s);
        if (kw == "cond")
            return parse_cond(s);
        if (kw == "defmacro")
            return parse_defmacro(s);
        if (kw == "define-hygienic-macro")
            return parse_defmacro(s, /*hygienic=*/true);
        // Issue #230 #2: the `*` suffix variant. Behaves like
        // define-hygienic-macro (gensyms all macro-introduced locals)
        // BUT params prefixed with `.` are kept as their literal
        // names instead of being gensym'd. Use this for
        // symbol-generating macros like define-struct, where the
        // macro body needs the user's actual struct name to build
        // (make-struct field1 field2 ...) at expansion time.
        if (kw == "define-hygienic-macro*")
            return parse_defmacro(s, /*hygienic=*/true,
                                  /*preserve_dotted=*/true);
        if (kw == "match")
            return parse_match(s);
        // Issue #4496: R7RS case / do / let-values, desugared here.
        if (kw == "case")
            return parse_case(s);
        if (kw == "do")
            return parse_do(s);
        if (kw == "let-values")
            return parse_let_values(s, /*sequential=*/false);
        // Issue #5005: let*-values is the sequential R7RS spelling.
        if (kw == "let*-values")
            return parse_let_values(s, /*sequential=*/true);
        // Issue #5005: R7RS parameterize.  Desugared here (not a macro)
        // because a defmacro cannot reliably bind the parameter
        // references across nested expansions; the parser has fresh
        // symbols and real Variable nodes.
        if (kw == "parameterize")
            return parse_parameterize(s);
        if (kw == "cast")
            return parse_cast(s);
        if (kw == "check")
            return parse_check(s);
        if (kw == ":")
            return parse_type_annot(s);
        if (kw == "define-type")
            return parse_define_type(s);
        if (kw == "define-module")
            return parse_define_module(s);
        if (kw == "Linear")
            return parse_linear(s);
        if (kw == "move")
            return parse_move(s);
        // asan-verify emit:borrow: `(& e)` is the documented list spelling
        // of an immutable borrow (type checker / lowering both cite it).
        // Without it `&` parsed as an unbound callee, which #4478 now
        // (correctly) rejects as "cannot call: &".
        if (kw == "borrow" || kw == "&")
            return parse_borrow(s);
        if (kw == "mut-borrow")
            return parse_mut_borrow(s);
        if (kw == "datatype")
            return parse_datatype(s);
        // Issue #5947: 'drop' stays the list primitive; explicit Linear
        // release is 'linear-drop'. It lowers to NodeTag::Drop exactly like
        // move/borrow do.
        if (kw == "linear-drop")
            return parse_drop(s);
        if (kw == "export") {
            s.lex.consume(); // consume 'export'
            std::vector<aura::ast::NodeId> syms;
            while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
                auto sym = parse_expr(s);
                if (sym != aura::ast::NULL_NODE)
                    syms.push_back(sym);
                else
                    break;
            }
            if (s.lex.peek().kind == TokenKind::RParen)
                s.lex.consume();
            else if (s.lex.eof()) {
                // Issue #4342: unclosed export list at EOF must fail the
                // form (same silent-truncation face as parse_list).
                s.defer("unclosed export list: missing ')' before end of file");
                return aura::ast::NULL_NODE;
            }
            auto id = s.flat.add_export(syms);
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
    }

    auto func = parse_expr(s);
    if (func == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }

    std::vector<NodeId> args;
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        // Dotted pair: (a . b) or (a b ... . c)
        if (s.lex.peek().kind == TokenKind::Dot) {
            s.lex.consume(); // consume '.'
            auto cdr = parse_expr(s);
            if (cdr == NULL_NODE) {
                skip_rparen(s);
                return NULL_NODE;
            }
            if (s.lex.peek().kind != TokenKind::RParen) {
                // Issue #4342: unclosed dotted list at EOF fails the form
                // (same silent-truncation face as the parse_list tail).
                if (s.lex.eof())
                    s.defer("unclosed list: missing ')' before end of file");
                skip_rparen(s);
                return NULL_NODE;
            }
            s.lex.consume(); // ')'

            // Build cons chain: cons(func, cons(arg1, ..., cons(argN, cdr)))
            NodeId tail = cdr;
            for (auto it = args.rbegin(); it != args.rend(); ++it)
                tail = s.flat.add_pair(*it, tail);
            tail = s.flat.add_pair(func, tail);
            s.flat.set_loc(tail, tok.line, tok.column);
            return tail;
        }
        auto a = parse_expr(s);
        if (a != NULL_NODE)
            args.push_back(a);
        else
            break;
    }
    // Issue #4342: unclosed list — EOF before ')' must fail the form.
    // Returning a call node here silently truncated load / set-code
    // (later defines unbound; the parsed prefix re-ran). Same deferred-
    // error face as #4129 char literals: the top-level loop surfaces it
    // via flush → root cleared + success=false → load fails loudly.
    if (s.lex.eof()) {
        s.defer("unclosed list: missing ')' before end of file");
        return aura::ast::NULL_NODE;
    }
    s.lex.consume(); // ')'
    auto id = s.flat.add_call(func, args);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

// Issue #5752: AURA_COMPAT_IF_FOLD=1 reopens the old 4+-operand if fold
// (into the else branch) with a warning, as a migration window for #5676.
static bool if_fold_compat_5752() {
    const char* env = std::getenv("AURA_COMPAT_IF_FOLD");
    return env != nullptr && std::string_view(env) == "1";
}

// Issue #5051: parse_expr reports a malformed token (TokenKind::Error, e.g.
// `#a` or a malformed `#\name`) by returning NULL_NODE WITHOUT consuming it —
// the deferred error keeps the position (#4129). A caller that only checks
// the result would keep peeking at the same token, so its loop never
// terminates (100% CPU, no output, no exit). This helper consumes that
// token and reports whether it did: true = the caller must stop the loop,
// false = the form was skipped for another reason (a missing else branch, a
// depth-guard hit) and the historical behaviour applies.
bool consume_malformed_token(ParserState& s) {
    if (s.lex.peek().kind != TokenKind::Error)
        return false;
    s.lex.consume();
    return true;
}

NodeId parse_if(ParserState& s) {
    auto tok = s.lex.consume(); // 'if'
    auto c = parse_expr(s);
    // Issue #5235: (if) and (if cond) used to evaluate to 0. Require a
    // condition and a then branch; the else branch stays optional.
    if (c == aura::ast::NULL_NODE || s.lex.peek().kind == TokenKind::RParen) {
        s.defer("(if cond then [else]) requires a condition and a then branch");
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();
        return aura::ast::NULL_NODE;
    }
    auto t = parse_expr(s);
    // The else branch is optional, so a ')' here is the legal two-arm form.
    if (t == aura::ast::NULL_NODE) {
        s.defer("(if cond then [else]) requires a condition and a then branch");
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();
        return aura::ast::NULL_NODE;
    }
    auto e = parse_expr(s);
    // Issue #5051: a malformed operand leaves the reader on the malformed
    // token. Fail the form here instead of walking into the extra-argument
    // loop below, which would spin on it forever. A missing else branch
    // (the next token is ')') is legal and stays legal.
    if (consume_malformed_token(s))
        return aura::ast::NULL_NODE;
    // Issue #5676: (if cond then else extra...) used to fold the extra
    // forms into the else branch, silently changing the meaning when the
    // condition was true. The operand count is part of the contract; reject
    // with a located parse error instead. Wrap a multi-form else in begin.
    if (s.lex.peek().kind == TokenKind::RParen) {
        s.lex.consume(); // ')'
    } else if (e != aura::ast::NULL_NODE && if_fold_compat_5752()) {
        // Issue #5752: opt-in transition window for the #5676 break. With
        // AURA_COMPAT_IF_FOLD=1 the extra forms fold into the else branch,
        // exactly what the old reader did - (if C T E1 E2) runs as
        // (if C T (begin E1 E2)) - and every site warns on stderr. The
        // default stays the located parse error.
        const auto extra_line = s.lex.peek().line;
        const auto extra_column = s.lex.peek().column;
        std::vector<aura::ast::NodeId> else_forms{e};
        while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
            auto x = parse_expr(s);
            if (x == aura::ast::NULL_NODE)
                return aura::ast::NULL_NODE;
            else_forms.push_back(x);
        }
        if (s.lex.peek().kind != TokenKind::RParen)
            return aura::ast::NULL_NODE;
        s.lex.consume(); // ')'
        std::println(std::cerr,
                     "warning: {}:{}: (if cond then else ...) with {} operands: the extra "
                     "forms were folded into the else branch (AURA_COMPAT_IF_FOLD=1, "
                     "deprecated); run aura --migrate-if --write <file> to rewrite them "
                     "as (begin ...)",
                     extra_line, extra_column, else_forms.size() + 2);
        e = s.flat.add_begin(else_forms);
    } else {
        s.deferred_line = tok.line;
        s.deferred_column = tok.column;
        s.defer("(if cond then [else]) takes 2 or 3 operands; "
                "wrap extra forms in (begin ...) (aura --migrate-if --write <file> "
                "rewrites every site)");
        while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
            auto x = parse_expr(s);
            if (x == aura::ast::NULL_NODE) {
                // Issue #5051: same guard for the extra-argument loop.
                if (consume_malformed_token(s))
                    break;
            }
        }
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();
        return aura::ast::NULL_NODE;
    }
    auto id = s.flat.add_if(c, t, e);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

NodeId parse_lambda(ParserState& s) {
    auto tok = s.lex.consume(); // 'lambda'
    // (lambda xs body...) — rest-args shorthand. A failed consume of the
    // param list used to leave the ')' for the top-level reader; #4272
    // now hard-fails that leftover instead of skipping it.
    if (s.lex.peek().kind == TokenKind::Identifier) {
        auto rest = s.lex.consume();
        std::vector<SymId> params;
        std::vector<NodeId> annots;
        params.push_back(s.pool.intern(rest.text));
        annots.push_back(NULL_NODE);
        std::vector<NodeId> body_exprs;
        while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
            auto be = parse_expr(s);
            if (be == NULL_NODE) {
                // Issue #5051: a malformed body form leaves the reader on
                // the malformed token — consume it so the loop terminates.
                if (consume_malformed_token(s))
                    break;
                // Issue #5497: if the malformed token was not consumed the
                // loop would retry the same token forever. Fail the form.
                break;
            }
            body_exprs.push_back(be);
            if (s.lex.peek().kind == TokenKind::RParen)
                break;
        }
        // Issue #4736 (reopened): the shorthand path had the same tolerant
        // close as the params form — EOF where the body ')' belongs returned
        // a lambda, so "(lambda x (+ 1 2)" parsed as a complete form.
        if (s.lex.peek().kind != TokenKind::RParen) {
            s.defer("unclosed lambda: missing ')' before end of file");
            return NULL_NODE;
        }
        s.lex.consume(); // ')'
        if (body_exprs.empty())
            return NULL_NODE;
        auto body = body_exprs.size() == 1 ? body_exprs[0]
                                           : s.flat.add_begin(body_exprs.data(), body_exprs.size());
        auto lid = s.flat.add_lambda(params, annots, body, /*dotted=*/true);
        s.flat.set_loc(lid, tok.line, tok.column);
        return lid;
    }
    if (s.lex.consume().kind != TokenKind::LParen)
        return NULL_NODE;

    std::vector<SymId> params;
    std::vector<NodeId> annots; // parallel annotation node IDs (NULL_NODE = none)
    bool dotted = false;
    while (s.lex.peek().kind != TokenKind::RParen) {
        // Issue #4736 (reopened): EOF inside the parameter list is an
        // unclosed list, not an empty/degenerate parameter. The old loop let
        // the ')' 'else' branch consume the end-of-input token and return
        // NULL_NODE with no diagnostic at all.
        if (s.lex.eof()) {
            s.defer("unclosed lambda parameter list: missing ')' before end of file");
            return NULL_NODE;
        }
        // Check for dotted rest parameter: (lambda (x . rest) body)
        if (s.lex.peek().kind == TokenKind::Dot) {
            s.lex.consume(); // consume '.'
            if (s.lex.peek().kind == TokenKind::RParen) {
                dotted = true;
                break;
            } // (lambda rest .) = all args
            auto rest = s.lex.consume();
            if (rest.kind != TokenKind::Identifier)
                return NULL_NODE;
            params.push_back(s.pool.intern(rest.text));
            annots.push_back(NULL_NODE);
            dotted = true;
            break;
        }
        // Check for type-annotated parameter: (lambda ((: x Type)) body)
        if (s.lex.peek().kind == TokenKind::LParen) {
            // Type-annotated parameter: ((: x Int)) or ((: x Int val))
            // The outer '(' before ':' is consumed here, parse_type_annot handles the rest
            s.lex.consume();
            auto annot_node = parse_type_annot(s, /*in_param_list=*/true);
            if (annot_node == NULL_NODE)
                return NULL_NODE;
            // TypeAnnotation node: child[0] = Variable with the parameter name
            auto annot_tag = s.flat.get(annot_node);
            if (annot_tag.children.empty())
                return NULL_NODE;
            auto var_node = s.flat.get(annot_tag.child(0));
            params.push_back(var_node.sym_id);
            annots.push_back(annot_node);
        } else {
            auto t = s.lex.consume();
            if (t.kind != TokenKind::Identifier)
                return NULL_NODE;
            // Issue #102: shorthand form (x :?) or (x _) for
            // type-hole param. Consume the param name, then look
            // ahead: if the next token is `:?` or `_` (which the
            // lexer reads as a single Identifier token), build a
            // TypeAnnotation wrapping a Variable node for x, with
            // the type-hole name as the sym_id. Falls back to the
            // plain-param path if the next token is anything else
            // (regular `x` followed by `y` → two params).
            auto next = s.lex.peek();
            if (next.kind == TokenKind::Identifier && (next.text == ":?" || next.text == "_")) {
                const std::string_view hole_text = next.text;
                s.lex.consume(); // :? or _
                auto var_node = s.flat.add_variable(s.pool.intern(t.text));
                auto hole_sym = s.pool.intern(hole_text);
                auto annot_node = s.flat.add_type_annotation(hole_sym, var_node);
                s.flat.set_loc(annot_node, tok.line, tok.column);
                params.push_back(s.pool.intern(t.text));
                annots.push_back(annot_node);
            } else {
                params.push_back(s.pool.intern(t.text));
                annots.push_back(NULL_NODE);
            }
        }
    }
    // Issue #4736 (reopened): strict close for the parameter list (same
    // face parse_define already had after the first #4736 round).
    if (s.lex.peek().kind != TokenKind::RParen) {
        s.defer("unclosed lambda parameter list: missing ')' before end of file");
        return NULL_NODE;
    }
    s.lex.consume(); // ')'

    // Parse multiple body expressions and wrap in begin
    std::vector<NodeId> body_exprs;
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto be = parse_expr(s);
        if (be == NULL_NODE) {
            // Issue #5051: same guard as the shorthand path — a malformed
            // body form leaves the reader on the malformed token.
            if (consume_malformed_token(s))
                break;
            // Issue #5497: never re-enter parse_expr on an unconsumed token.
            break;
        }
        body_exprs.push_back(be);
        if (s.lex.peek().kind == TokenKind::RParen)
            break;
    }
    auto body = body_exprs.empty() ? NULL_NODE
                                   : (body_exprs.size() == 1
                                          ? body_exprs[0]
                                          : s.flat.add_begin(body_exprs.data(), body_exprs.size()));
    if (body == NULL_NODE)
        return NULL_NODE;
    // Issue #4736 (reopened): THE site this reopening re-found. The old code
    // consumed the end-of-input token here and returned a lambda, so
    // "(lambda (x) (+ x 1)" parsed as a complete form and eval answered
    // (value #t). EOF where the body ')' belongs is a located parse error.
    if (s.lex.peek().kind != TokenKind::RParen) {
        s.defer("unclosed lambda: missing ')' before end of file");
        return NULL_NODE;
    }
    s.lex.consume(); // ')'
    auto lid = s.flat.add_lambda(params, annots, body, dotted);
    s.flat.set_loc(lid, tok.line, tok.column);
    return lid;
}

NodeId parse_define(ParserState& s) {
    auto tok = s.lex.consume(); // 'define'
    auto n = s.lex.peek();
    if (n.kind == TokenKind::LParen) {
        // Shorthand: (define (fn params...) body...)
        s.lex.consume(); // '('
        auto fn = s.lex.consume();
        if (fn.kind != TokenKind::Identifier) {
            skip_rparen(s);
            return NULL_NODE;
        }
        std::vector<SymId> params;
        std::vector<NodeId> annots;
        bool dotted = false;
        while (s.lex.peek().kind != TokenKind::RParen) {
            // Issue #4736: EOF before the params ')'. The old loop consumed
            // the end-of-input token and parse_define then read the next
            // ')' as if the list were closed — one missing trailing paren
            // was silently auto-closed and the truncated define installed.
            if (s.lex.eof())
                break;
            // Check for dotted rest parameter: (define (f . rest) body)
            if (s.lex.peek().kind == TokenKind::Dot) {
                s.lex.consume(); // consume '.'
                if (s.lex.peek().kind == TokenKind::RParen) {
                    dotted = true;
                    break;
                }
                auto rest = s.lex.consume();
                if (rest.kind != TokenKind::Identifier) {
                    skip_rparen(s);
                    return NULL_NODE;
                }
                params.push_back(s.pool.intern(rest.text));
                annots.push_back(NULL_NODE);
                dotted = true;
                break;
            }
            // Check for type-annotated parameter: (define (f (x : Int)) ...)
            if (s.lex.peek().kind == TokenKind::LParen) {
                s.lex.consume();
                auto annot_node = parse_type_annot(s, /*in_param_list=*/true);
                if (annot_node == NULL_NODE)
                    return NULL_NODE;
                auto annot_tag = s.flat.get(annot_node);
                if (annot_tag.children.empty())
                    return NULL_NODE;
                auto var_node = s.flat.get(annot_tag.child(0));
                params.push_back(var_node.sym_id);
                annots.push_back(annot_node);
            } else {
                auto p = s.lex.consume();
                if (p.kind != TokenKind::Identifier) {
                    skip_rparen(s);
                    return NULL_NODE;
                }
                params.push_back(s.pool.intern(p.text));
                annots.push_back(NULL_NODE);
            }
        }
        if (s.lex.peek().kind != TokenKind::RParen) {
            s.defer("unclosed list: missing ')' before end of file");
            return NULL_NODE;
        }
        s.lex.consume(); // ')' after params
        // Parse multiple body expressions and wrap in begin
        std::vector<NodeId> body_exprs;
        while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
            auto be = parse_expr(s);
            if (be == NULL_NODE)
                break;
            body_exprs.push_back(be);
        }
        // Issue #4736: same strict close for the define form itself.
        if (s.lex.peek().kind != TokenKind::RParen) {
            s.defer("unclosed list: missing ')' before end of file");
            return NULL_NODE;
        }
        s.lex.consume(); // ')' closing define
        if (body_exprs.empty())
            return NULL_NODE;
        NodeId body = (body_exprs.size() == 1) ? body_exprs[0] : s.flat.add_begin(body_exprs);
        auto lambda = s.flat.add_lambda(params, annots, body, dotted);
        // Issue #4347: Define nodes must carry their parse location —
        // (define-lookup name) reports (id line col) for editor goto-def,
        // and a Define without set_loc reads 0:0. Same head-token position
        // convention as parse_list (1-based).
        auto did = s.flat.add_define(s.pool.intern(fn.text), lambda);
        s.flat.set_loc(did, tok.line, tok.column);
        // Issue #5249: the span of the definition name itself. line/col stay
        // the form head (the `define` token); the name token is what
        // goto-definition and rename must land on. Reader position, so a
        // (define ghost ...) in a comment or a string can never produce one.
        s.flat.set_name_loc(did, fn.line, fn.column);
        return did;
    }
    // Normal: (define name value)
    if (n.kind != TokenKind::Identifier) {
        // Issue #5235: (define) used to fall through to the reader's
        // location-less "expected expression" error.
        s.defer("(define name value) or (define (name params...) body...) requires a name");
        skip_rparen(s);
        return NULL_NODE;
    }
    s.lex.consume(); // consume name
    auto v = parse_expr(s);
    if (v == NULL_NODE)
        return NULL_NODE;
    // Issue #4736: (define name value  — EOF where ')' is required is a
    // parse error, not an auto-closed define.
    if (s.lex.peek().kind != TokenKind::RParen) {
        s.defer("unclosed list: missing ')' before end of file");
        return NULL_NODE;
    }
    s.lex.consume(); // ')'
    // Issue #4347: same parse-location face for (define name value).
    auto did = s.flat.add_define(s.pool.intern(n.text), v);
    s.flat.set_loc(did, tok.line, tok.column);
    // Issue #5249: value-form define — name token span (see the shorthand path).
    s.flat.set_name_loc(did, n.line, n.column);
    return did;
}

NodeId parse_define_type(ParserState& s) {
    auto tok = s.lex.consume(); // 'define-type'

    // Parse type name (possibly with params): Name or (Name params...)
    std::vector<SymId> params;
    SymId type_name;
    // Issue #5249: the reader token of the type name, for the name span.
    auto name_token = s.lex.peek();
    if (s.lex.peek().kind == TokenKind::LParen) {
        s.lex.consume(); // '('
        auto name_tok = s.lex.peek();
        name_token = name_tok;
        if (name_tok.kind != TokenKind::Identifier) {
            skip_rparen(s);
            skip_rparen(s);
            return NULL_NODE;
        }
        type_name = s.pool.intern(name_tok.text);
        s.lex.consume(); // type name
        // Parse type parameters
        while (s.lex.peek().kind == TokenKind::Identifier) {
            params.push_back(s.pool.intern(s.lex.peek().text));
            s.lex.consume();
        }
        if (s.lex.peek().kind != TokenKind::RParen) {
            skip_rparen(s);
            return NULL_NODE;
        }
        s.lex.consume(); // ')'
    } else {
        auto name_tok = s.lex.peek();
        name_token = name_tok;
        if (name_tok.kind != TokenKind::Identifier) {
            skip_rparen(s);
            return NULL_NODE;
        }
        type_name = s.pool.intern(name_tok.text);
        s.lex.consume(); // type name
    }

    // Parse constructor clauses: each is (CtorName field-types...)
    std::vector<NodeId> ctors;
    while (s.lex.peek().kind == TokenKind::LParen) {
        s.lex.consume(); // '('
        auto ctor_name_tok = s.lex.peek();
        if (ctor_name_tok.kind != TokenKind::Identifier) {
            skip_rparen(s);
            break;
        }
        auto ctor_sym = s.pool.intern(ctor_name_tok.text);
        s.lex.consume(); // ctor name

        // Parse field type expressions (identifiers or parenthesized types)
        std::vector<NodeId> field_nodes;
        while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
            auto ft = parse_expr(s);
            if (ft == NULL_NODE)
                break;
            field_nodes.push_back(ft);
        }
        s.lex.consume(); // ')'

        // Store constructor as (quote (ctor-name ft1 ft2 ...))
        // Build a list of field type expressions
        NodeId field_list = s.flat.add_literal(0); // '() sentinel
        for (auto it = field_nodes.rbegin(); it != field_nodes.rend(); ++it) {
            field_list = s.flat.add_pair(*it, field_list);
        }
        // Prepend constructor name
        auto ctor_name_var = s.flat.add_variable(ctor_sym);
        auto ctor_list = s.flat.add_pair(ctor_name_var, field_list);
        auto ctor_node = s.flat.add_quote(ctor_list);
        s.flat.set_loc(ctor_node, tok.line, tok.column);
        ctors.push_back(ctor_node);
    }

    if (s.lex.peek().kind != TokenKind::RParen) {
        skip_rparen(s);
        return NULL_NODE;
    }
    s.lex.consume(); // ')'

    // Issue #5249: DefineType is a define record — stamp the form head and
    // the type-name token span (#4347 gave Define a loc; DefineType had none).
    auto tid = s.flat.add_define_type(type_name, params, ctors);
    s.flat.set_loc(tid, tok.line, tok.column);
    s.flat.set_name_loc(tid, name_token.line, name_token.column);
    return tid;
}

NodeId parse_define_module(ParserState& s) {
    auto tok = s.lex.consume(); // 'define-module'

    // (define-module (Name :Param-1 :Param-2 ...) body...)
    // Parse the header: (Name :Param ...)
    if (s.lex.peek().kind != TokenKind::LParen)
        return NULL_NODE;
    s.lex.consume(); // '('

    auto tok_name = s.lex.peek();
    if (tok_name.kind != TokenKind::Identifier) {
        skip_rparen(s);
        return NULL_NODE;
    }
    s.lex.consume(); // Name
    auto name_sym = s.pool.intern(tok_name.text);

    // Parse parameters: plain identifiers (T, K, V) or (cap :Capability)
    std::vector<aura::ast::SymId> type_params;
    std::vector<aura::ast::SymId> cap_params;
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto param_tok = s.lex.peek();
        if (param_tok.kind == TokenKind::LParen) {
            // Capability parameter: (cap :Capability)
            s.lex.consume(); // '('
            auto inner_tok = s.lex.peek();
            if (inner_tok.kind == TokenKind::Identifier) {
                s.lex.consume(); // param name (e.g., cap)
                // Check for ':Capability' or ':' 'Capability' annotation
                auto next_tok = s.lex.peek();
                bool is_cap = false;
                if (next_tok.kind == TokenKind::Identifier && next_tok.text == ":Capability") {
                    s.lex.consume(); // ':Capability'
                    is_cap = true;
                } else if (next_tok.kind == TokenKind::Identifier && next_tok.text == ":") {
                    s.lex.consume(); // ':'
                    auto type_tok = s.lex.peek();
                    if (type_tok.kind == TokenKind::Identifier &&
                        (type_tok.text == "Capability" || type_tok.text == "capability")) {
                        s.lex.consume(); // Capability
                        is_cap = true;
                    }
                }
                type_params.push_back(s.pool.intern(inner_tok.text));
                if (is_cap)
                    cap_params.push_back(s.pool.intern(inner_tok.text));
            }
            skip_rparen(s); // skip ')'
        } else if (param_tok.kind == TokenKind::Identifier && !param_tok.text.empty() &&
                   param_tok.text[0] != '(') {
            s.lex.consume();
            type_params.push_back(s.pool.intern(param_tok.text));
        } else {
            break;
        }
    }
    s.lex.consume(); // ')' after params

    // Create the define-module AST node
    auto id = s.flat.add_define_module(name_sym, type_params, cap_params);

    // Parse body expressions
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto body_expr = parse_expr(s);
        // Issue #5497: parse_expr can return NULL_NODE without consuming
        // (lexer Error / depth cap). Break instead of retrying forever.
        if (body_expr == NULL_NODE)
            break;
        s.flat.insert_child(id, 1000000, body_expr);
    }
    s.lex.consume(); // ')' after body
    s.flat.set_loc(id, tok.line, tok.column);

    return id;
}

NodeId parse_let(ParserState& s, bool rec) {
    auto tok = s.lex.consume(); // 'let' or 'letrec'

    // Named let: (let name ((binding...) body)
    if (!rec && s.lex.peek().kind == TokenKind::Identifier) {
        return parse_named_let(s);
    }

    if (s.lex.consume().kind != TokenKind::LParen)
        return NULL_NODE; // ((

    struct Binding {
        SymId name;
        NodeId val;
    };
    std::vector<Binding> bs;

    while (s.lex.peek().kind != TokenKind::RParen) {
        if (s.lex.consume().kind != TokenKind::LParen)
            return NULL_NODE;
        auto n = s.lex.consume();
        if (n.kind != TokenKind::Identifier)
            return NULL_NODE;
        auto v = parse_expr(s);
        if (v == NULL_NODE)
            return NULL_NODE;
        bs.push_back({s.pool.intern(n.text), v});
        if (s.lex.consume().kind != TokenKind::RParen)
            return NULL_NODE;
    }
    s.lex.consume(); // ')'

    auto body = parse_expr(s);
    if (body == NULL_NODE)
        return NULL_NODE;
    // Collect additional body expressions until closing paren
    std::vector<NodeId> body_exprs = {body};
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto be = parse_expr(s);
        if (be == NULL_NODE)
            break;
        body_exprs.push_back(be);
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();
    if (body_exprs.size() > 1)
        body = s.flat.add_begin(body_exprs);

    // Multi-binding letrec: desugar to pre-allocated cells + set!
    // (letrec ((a v1) (b v2)) body) → (begin (define a 0) (define b 0) (set! a v1) (set! b v2)
    // body)
    if (rec && bs.size() > 1) {
        std::vector<NodeId> exprs;
        for (auto& b : bs)
            exprs.push_back(s.flat.add_define(b.name, s.flat.add_literal(0)));
        for (auto& b : bs)
            exprs.push_back(s.flat.add_set(b.name, b.val));
        exprs.push_back(body);
        body = s.flat.add_begin(exprs);
    } else {
        // Wrap bindings: innermost first (so outer wraps inner)
        for (auto it = bs.rbegin(); it != bs.rend(); ++it) {
            if (rec)
                body = s.flat.add_letrec(it->name, it->val, body);
            else
                body = s.flat.add_let(it->name, it->val, body);
        }
    }
    // Issue #4359: (let () body) is still a scope. Returning the body
    // made a define inside it a root form, so eval kept that name.
    // Issue #4373: the internal define has to stay inside the eval.
    if (!rec && bs.empty())
        return s.flat.add_let(INVALID_SYM, s.flat.add_literal(0), body);
    return body;
}

NodeId parse_named_let(ParserState& s) {
    auto name_tok = s.lex.peek(); // already peeked
    if (name_tok.kind != TokenKind::Identifier)
        return NULL_NODE;
    s.lex.consume(); // consume the name
    auto name = s.pool.intern(name_tok.text);

    // Expect '(' for binding list
    if (s.lex.consume().kind != TokenKind::LParen)
        return NULL_NODE;

    struct Binding {
        SymId name;
        NodeId val;
    };
    std::vector<Binding> bs;

    while (s.lex.peek().kind != TokenKind::RParen) {
        if (s.lex.consume().kind != TokenKind::LParen)
            return NULL_NODE;
        auto n = s.lex.consume();
        if (n.kind != TokenKind::Identifier)
            return NULL_NODE;
        auto v = parse_expr(s);
        if (v == NULL_NODE)
            return NULL_NODE;
        bs.push_back({s.pool.intern(n.text), v});
        if (s.lex.consume().kind != TokenKind::RParen)
            return NULL_NODE;
    }
    s.lex.consume(); // ')'

    // Read all body expressions and wrap in begin if >1
    std::vector<NodeId> body_exprs;
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto be = parse_expr(s);
        if (be == NULL_NODE)
            break;
        body_exprs.push_back(be);
    }
    s.lex.consume(); // ')'
    if (body_exprs.empty())
        return NULL_NODE;
    NodeId body = (body_exprs.size() == 1) ? body_exprs[0] : s.flat.add_begin(body_exprs);

    // Desugar: (let name ((a1 v1) (a2 v2)) body...)
    //       → (letrec ((name (lambda (a1 a2) body...))) (name v1 v2))

    // Collect param symbols and init values
    std::vector<SymId> params;
    std::vector<NodeId> init_vals;
    for (auto& b : bs) {
        params.push_back(b.name);
        init_vals.push_back(b.val);
    }

    // Create lambda: (lambda (a1 a2 ...) body)
    auto lambda_id = s.flat.add_lambda(params, body);

    // Create call: (name v1 v2 ...)
    auto var_id = s.flat.add_variable(name);
    auto call_id = s.flat.add_call(var_id, init_vals);

    // Create letrec: (letrec ((name lambda)) call)
    return s.flat.add_letrec(name, lambda_id, call_id);
}

NodeId parse_let_star(ParserState& s) {
    s.lex.consume(); // 'let*'
    if (s.lex.consume().kind != TokenKind::LParen)
        return NULL_NODE;

    struct Binding {
        SymId name;
        NodeId val;
    };
    std::vector<Binding> bs;

    while (s.lex.peek().kind != TokenKind::RParen) {
        if (s.lex.consume().kind != TokenKind::LParen)
            return NULL_NODE;
        auto n = s.lex.consume();
        if (n.kind != TokenKind::Identifier)
            return NULL_NODE;
        auto v = parse_expr(s);
        if (v == NULL_NODE)
            return NULL_NODE;
        bs.push_back({s.pool.intern(n.text), v});
        if (s.lex.consume().kind != TokenKind::RParen)
            return NULL_NODE;
    }
    s.lex.consume(); // ')'

    // Read all body expressions and wrap in begin if >1
    std::vector<NodeId> body_exprs;
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto be = parse_expr(s);
        if (be == NULL_NODE)
            break;
        body_exprs.push_back(be);
    }
    s.lex.consume(); // ')'
    if (body_exprs.empty())
        return NULL_NODE;
    NodeId body = (body_exprs.size() == 1) ? body_exprs[0] : s.flat.add_begin(body_exprs);

    // Desugar: (let* ((a1 v1) (a2 v2)) body...)
    //       → (let ((a1 v1)) (let ((a2 v2)) body...))
    // Build from right to left so outermost wraps innermost
    for (auto it = bs.rbegin(); it != bs.rend(); ++it) {
        body = s.flat.add_let(it->name, it->val, body);
    }
    return body;
}

NodeId parse_val(ParserState& s) {
    if (!enter_parse_depth(s))
        return NULL_NODE;
    ParseDepthScope5496 _depth{s.depth};
    auto tok = s.lex.peek();
    switch (tok.kind) {
        case TokenKind::Integer:
            return parse_number(s, s.lex.consume());
        case TokenKind::Bool: {
            auto tok = s.lex.consume();
            const auto v = parse_i64_token(tok.text);
            if (!v)
                return NULL_NODE;
            auto id = s.flat.add_literal(*v);
            s.flat.set_marker(id, aura::ast::SyntaxMarker::BoolLiteral);
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        case TokenKind::Float:
            return parse_float(s, s.lex.consume());
        case TokenKind::String: {
            auto tok2 = s.lex.consume();
            // Issue #4830: Lexer::read_string already unescapes the escape
            // sequences into the token text. A second unescape pass here
            // double-unescaped the data/quasiquote path, so the same
            // literal decoded differently from parse_expr (#4348). Use the
            // lexer value directly — one unescape per nesting level.
            return s.flat.add_literalstring(s.pool.intern(tok2.text));
        }
        case TokenKind::Identifier:
            return s.flat.add_variable(s.pool.intern(s.lex.consume().text));
        case TokenKind::LParen:
            s.lex.consume();
            return parse_list(s);
        case TokenKind::Quote: {
            s.lex.consume();
            auto quoted = parse_val(s);
            if (quoted == NULL_NODE)
                return NULL_NODE;
            return s.flat.add_quote(quoted);
        }
        default:
            return NULL_NODE;
    }
}

void skip_rparen(ParserState& s) {
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof())
        s.lex.consume();
    s.lex.consume();
}

NodeId parse_begin(ParserState& s) {
    auto tok = s.lex.consume(); // 'begin'
    std::vector<NodeId> exprs;
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto e = parse_expr(s);
        if (e != NULL_NODE)
            exprs.push_back(e);
        else
            break;
    }
    s.lex.consume(); // ')'
    auto bid = s.flat.add_begin(exprs);
    s.flat.set_loc(bid, tok.line, tok.column);
    return bid;
}

NodeId parse_set(ParserState& s) {
    auto tok = s.lex.consume(); // 'set!'
    auto n = s.lex.consume();
    if (n.kind != TokenKind::Identifier) {
        skip_rparen(s);
        return NULL_NODE;
    }
    auto v = parse_expr(s);
    if (v == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    s.lex.consume(); // ')'
    auto sid = s.flat.add_set(s.pool.intern(n.text), v);
    s.flat.set_loc(sid, tok.line, tok.column);
    return sid;
}

NodeId parse_quote(ParserState& s) {
    auto tok = s.lex.consume(); // 'quote'
    ++s.quote_depth;
    auto v = parse_expr(s);
    --s.quote_depth;
    if (v == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    s.lex.consume(); // ')'
    auto qid = s.flat.add_quote(v);
    s.flat.set_loc(qid, tok.line, tok.column);
    return qid;
}

NodeId parse_cond(ParserState& s) {
    s.lex.consume(); // 'cond'
    // Issue #5857: R7RS (test) returns the test's value. Bind it once. Using
    // the same node as both the if test and the then-value runs effects twice.
    struct Clause {
        NodeId test = NULL_NODE; // NULL_NODE = else
        NodeId val = NULL_NODE;
        SymId value_tmp = INVALID_SYM;
        std::uint32_t line = 0;
        std::uint32_t column = 0;
    };
    std::vector<Clause> clauses;
    int value_tmps = 0;
    auto defer_at = [&](std::string msg, const Token& at) {
        if (!s.deferred_error.empty())
            return;
        s.defer(std::move(msg));
        s.deferred_line = at.line;
        s.deferred_column = at.column;
    };
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        if (s.lex.peek().kind != TokenKind::LParen)
            break;
        auto clause_open = s.lex.consume(); // '('
        // Issue #4804: recognise `else` here instead of treating whatever
        // clause happens to be last as unconditional.
        NodeId cn = NULL_NODE;
        auto head = s.lex.peek();
        if (head.kind == TokenKind::Identifier && head.text == "else") {
            auto else_tok = s.lex.consume();
            // (else) is not the (test) form; else still needs a body.
            if (s.lex.peek().kind == TokenKind::RParen || s.lex.eof()) {
                defer_at("cond else clause has no body", else_tok);
                if (s.lex.peek().kind == TokenKind::RParen)
                    s.lex.consume();
                break;
            }
        } else {
            if (s.lex.peek().kind == TokenKind::RParen || s.lex.eof()) {
                defer_at("cond clause is empty", clause_open);
                if (s.lex.peek().kind == TokenKind::RParen)
                    s.lex.consume();
                break;
            }
            cn = parse_expr(s);
            if (cn == NULL_NODE) {
                skip_rparen(s);
                break;
            }
            // R7RS (test): no body expressions. The clause value is the test.
            if (s.lex.peek().kind == TokenKind::RParen) {
                s.lex.consume();
                auto tmp = s.pool.intern(std::format("__cond.{}", value_tmps++));
                Clause only{cn, NULL_NODE, tmp, clause_open.line, clause_open.column};
                clauses.push_back(only);
                continue;
            }
        }
        auto v = parse_expr(s);
        if (v == NULL_NODE) {
            skip_rparen(s);
            break;
        }
        // R5RS: (cond (test expr1 expr2 ...)) — read ALL exprs, wrap in begin
        std::vector<NodeId> exprs;
        exprs.push_back(v);
        while (s.lex.peek().kind != TokenKind::RParen) {
            auto more = parse_expr(s);
            if (more == NULL_NODE)
                break;
            exprs.push_back(more);
        }
        s.lex.consume(); // ')'
        auto body = exprs.size() == 1 ? v : s.flat.add_begin(exprs.data(), exprs.size());
        Clause taken{cn, body, INVALID_SYM, clause_open.line, clause_open.column};
        clauses.push_back(taken);
    }
    s.lex.consume(); // ')'
    if (clauses.empty()) {
        // A deferred clause diagnostic (empty clause, else with no body) must
        // stay the only error. Returning NULL makes the top-level reader add
        // "expected expression" and the caret lands on the wrong token.
        if (!s.deferred_error.empty()) {
            std::vector<NodeId> placeholder;
            return s.flat.add_begin(placeholder);
        }
        return NULL_NODE;
    }
    // Issue #4804: the last clause used to seed the fold unconditionally, so
    // `(cond (a x) (b y))` ran `y` even when `b` was false. Seed with void
    // (as parse_case does) and keep every non-else test as a branch.
    // Issue #5857: (let ((tmp test)) (if tmp tmp rest)) evaluates test once.
    std::vector<NodeId> none;
    NodeId result = s.flat.add_begin(none);
    for (auto it = clauses.rbegin(); it != clauses.rend(); ++it) {
        if (it->test == NULL_NODE) {
            result = it->val;
            continue;
        }
        if (it->value_tmp != INVALID_SYM) {
            auto var = s.flat.add_variable(it->value_tmp);
            auto val = s.flat.add_variable(it->value_tmp);
            auto branch = s.flat.add_if(var, val, result);
            result = s.flat.add_let(it->value_tmp, it->test, branch);
            if (it->line != 0)
                s.flat.set_loc(result, it->line, it->column);
            continue;
        }
        result = s.flat.add_if(it->test, it->val, result);
    }
    return result;
}

NodeId parse_defmacro(ParserState& s, bool hygienic, bool preserve_dotted) {
    auto tok = s.lex.consume(); // 'defmacro'
    if (s.lex.consume().kind != TokenKind::LParen) {
        skip_rparen(s);
        return NULL_NODE;
    }
    auto name = s.lex.consume();
    if (name.kind != TokenKind::Identifier) {
        skip_rparen(s);
        return NULL_NODE;
    }
    std::vector<SymId> params;
    bool preserved_macro = false;
    bool dotted = false;
    while (s.lex.peek().kind != TokenKind::RParen) {
        // Issue #230 #2: with preserve_dotted=true, a param prefixed
        // with '&' (e.g. '&name') is marked as "do not gensym" — its
        // literal name flows through to the expanded body. The '&'
        // is consumed and stripped from the interned name. This is
        // the er-macro-style escape hatch for symbol-generating macros
        // that need access to the user's actual identifier (struct
        // name, port name, etc.) rather than a gensym'd shadow.
        //
        // We use '&' rather than '.' to avoid conflict with the
        // dotted-rest-parameter syntax `(name . rest)` where '.' is
        // a separate token between params.
        if (preserve_dotted && s.lex.peek().kind == TokenKind::Identifier) {
            std::string_view ptext = s.lex.peek().text;
            // Issue #4806: a |&name| parameter is an ordinary (gensym'd) name.
            if (!s.lex.peek().quoted && ptext.size() > 1 && ptext[0] == '&') {
                s.lex.consume(); // consume '&name'
                preserved_macro = true;
                // Strip the leading '&' and intern the rest.
                params.push_back(s.pool.intern(ptext.substr(1)));
                continue;
            }
        }
        // Check for dotted rest parameter: (name . rest)
        if (s.lex.peek().kind == TokenKind::Dot) {
            s.lex.consume(); // consume '.'
            if (s.lex.peek().kind != TokenKind::Identifier)
                break;
            auto rest = s.lex.consume();
            params.push_back(s.pool.intern(rest.text));
            dotted = true;
            break;
        }
        auto p = s.lex.consume();
        if (p.kind != TokenKind::Identifier) {
            skip_rparen(s);
            return NULL_NODE;
        }
        params.push_back(s.pool.intern(p.text));
    }
    s.lex.consume(); // ')'
    // Issue #137: macro body may be a multi-form block (e.g. (define ...)
    // followed by a final expression). The previous parser only collected
    // the first expression via `parse_expr()` then consumed `)`, silently
    // dropping the rest of the body. The dropped expressions ended up at
    // the program top level, where they could reference template-introduced
    // names (e.g. (helper x) after a local (define (helper v) ...))
    // and produce a spurious "unbound variable: helper" error.
    //
    // Fix: parse_expr() once, then collect any additional body
    // expressions until the closing `)`. If more than one, wrap them
    // in a Begin node. This matches the behavior of parse_let /
    // parse_defun / parse_define.
    auto body = parse_expr(s);
    if (body == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    std::vector<NodeId> body_exprs = {body};
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto be = parse_expr(s);
        if (be == NULL_NODE)
            break;
        body_exprs.push_back(be);
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();
    if (body_exprs.size() > 1)
        body = s.flat.add_begin(body_exprs);
    auto mid = s.flat.add_macrodef(s.pool.intern(name.text), params, body, dotted, hygienic,
                                   preserved_macro);
    s.flat.set_loc(mid, tok.line, tok.column);
    // Issue #5249: define-hygienic-macro / define-hygienic-macro* are define
    // records too — stamp the macro-name token span.
    s.flat.set_name_loc(mid, name.line, name.column);
    return mid;
}

// ── Match / pattern matching ─────────────────────────────────
NodeId parse_match(ParserState& s) {
    if (!enter_parse_depth(s))
        return NULL_NODE;
    ParseDepthScope5496 _depth{s.depth};
    auto tok = s.lex.consume(); // 'match'

    // Parse subject expression
    auto subject = parse_expr(s);
    if (subject == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }

    // Temp variable to hold subject (evaluated once)
    auto tmp = s.pool.intern("__match_tmp");

    // Parse clauses: (pattern body ...)
    struct Clause {
        NodeId pattern;
        NodeId test;
        NodeId body;
    };
    std::vector<Clause> clauses;

    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        if (s.lex.peek().kind != TokenKind::LParen)
            break;
        s.lex.consume(); // '('

        // Parse pattern (as an s-expression value)
        auto pattern = parse_val(s);
        if (pattern == NULL_NODE)
            break;

        // Parse body
        auto body = parse_expr(s);
        if (body == NULL_NODE)
            break;

        if (s.lex.peek().kind != TokenKind::RParen)
            break;
        s.lex.consume(); // ')'

        // Compile pattern into test and bindings, then wrap body in let
        NodeId test;
        auto bindings = compile_pattern(s, pattern, tmp, &test);

        // Wrap body in let bindings
        for (auto& [name, val] : bindings)
            body = s.flat.add_let(name, val, body);

        clauses.push_back({pattern, test, body});
    }

    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume(); // ')'

    if (clauses.empty())
        return NULL_NODE;

    // ── Collect match clause metadata for exhaustiveness checking ──
    aura::ast::MatchClauseInfo minfo;
    for (auto& c : clauses) {
        auto pv = s.flat.get(c.pattern);
        if (pv.tag == NodeTag::Variable) {
            auto pname = s.pool.resolve(pv.sym_id);
            if (pname == "_" || pname == "else" || (pname.size() > 1 && pname[0] == '_')) {
                // Issue #5934: `else` is the documented ADT fallback, the
                // same role it has in `cond`. Without this flag the runtime
                // exhaustiveness face rejected an ADT subject even though
                // the else arm would have handled it.
                minfo.has_wildcard = true;
            } else {
                // Bare-identifier pattern: ambiguous — could be a constructor
                // (e.g. `Nil`, `Red`) or a variable binding (e.g. `x`).
                // Record as a candidate; the type checker resolves against
                // the actual subject type at exhaustiveness time.
                minfo.candidate_constructors.push_back(pv.sym_id);
            }
        } else if (pv.tag == NodeTag::Call && !pv.children.empty()) {
            // Constructor pattern: (Ctor args...) -> callee is constructor name
            auto callee_id = pv.child(0);
            auto callee_v = s.flat.get(callee_id);
            if (callee_v.tag == NodeTag::Variable)
                minfo.used_constructors.push_back(callee_v.sym_id);
        }
    }

    // Build nested if chain from right to left. Issue #5934: EVERY clause
    // tests its own pattern. The old chain made the final body the
    // unconditional tail, so `((list a b) …)` matched a 3-element list and
    // a non-exhaustive ADT match in IR executed the last arm. The tail is
    // now a catchable match-failure error.
    auto fail_sym = s.pool.intern("error");
    auto fail_msg_sym = s.pool.intern("match: no clause matched");
    auto fail_func = s.flat.add_variable(fail_sym);
    auto fail_msg = s.flat.add_literalstring(fail_msg_sym);
    NodeId result = s.flat.add_call(fail_func, std::vector<NodeId>{fail_msg});
    s.flat.set_loc(result, tok.line, tok.column);
    for (auto it = clauses.rbegin(); it != clauses.rend(); ++it)
        result = s.flat.add_if(it->test, it->body, result);

    // Wrap in (let ((__match_tmp subject)) result)
    result = s.flat.add_let(tmp, subject, result);
    s.flat.set_loc(result, tok.line, tok.column);

    // Store match metadata on the let node
    if (!minfo.used_constructors.empty() || !minfo.candidate_constructors.empty() ||
        minfo.has_wildcard)
        s.flat.set_match_info(result, std::move(minfo));

    return result;
}

NodeId parse_linear(ParserState& s) {
    auto tok = s.lex.consume(); // 'Linear'
    auto inner = parse_expr(s);
    if (inner == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();
    auto id = s.flat.add_linear(inner);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

NodeId parse_move(ParserState& s) {
    auto tok = s.lex.consume(); // 'move'
    auto inner = parse_expr(s);
    if (inner == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();
    auto id = s.flat.add_move(inner);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

NodeId parse_borrow(ParserState& s) {
    auto tok = s.lex.consume(); // 'borrow'
    auto inner = parse_expr(s);
    if (inner == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();
    auto id = s.flat.add_borrow(inner);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

NodeId parse_mut_borrow(ParserState& s) {
    auto tok = s.lex.consume(); // 'mut-borrow'
    auto inner = parse_expr(s);
    if (inner == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();
    auto id = s.flat.add_mut_borrow(inner);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

// (#108 part 4 Phase 1) parse_datatype
//
// Syntax: (datatype (Name : TypeParam) (Ctor1 f1 f2 ...) (Ctor2 g1 ...) ...)
//
// Emits a single call to the runtime primitive
// (adt:register-constructors (list "Ctor1" "Ctor2" ...)). The
// primitive populates the g_adt_constructors table; Env::lookup
// then falls back to this table, so constructors are visible
// across top-level forms (bypassing Begin's lexical scope).
//
// Why this design: a (datatype ...) form is one top-level
// expression, so the parser can only return one root node. If
// we emitted a Begin of Defines (the natural macro expansion),
// the inner Defines would be scoped to the Begin and invisible
// to subsequent top-level expressions. The global table +
// lookup fallback is the only way to make ctor names globally
// visible from a single parsed form.
//
// The : TypeParam declaration is parsed but ignored — Aura's
// gradual type system doesn't track ADT type parameters.
NodeId parse_datatype(ParserState& s) {
    auto tok = s.lex.consume(); // 'datatype'

    // Parse spec: (Name : TypeParam)
    if (s.lex.peek().kind != TokenKind::LParen) {
        skip_rparen(s);
        return NULL_NODE;
    }
    s.lex.consume(); // '('
    auto name_tok = s.lex.peek();
    if (name_tok.kind != TokenKind::Identifier) {
        skip_rparen(s);
        return NULL_NODE;
    }
    s.lex.consume();
    // Skip the ": TypeParam..." suffix (any number of identifiers
    // after the colon; Phase 1 ignores them). (Either : a b)
    // is parsed as spec = (Either) and the ": a b" suffix is
    // skipped entirely.
    if (s.lex.peek().kind == TokenKind::Identifier && s.lex.peek().text == ":") {
        s.lex.consume(); // ':'
        // Consume any number of type-param identifiers
        while (s.lex.peek().kind == TokenKind::Identifier) {
            s.lex.consume();
        }
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume(); // ')'

    // Collect ctor names + arities. Phase 2 wire format:
    // (adt:register-constructors (cons "Ctor1" 1 (cons "Ctor2" 2 ...)))
    // i.e. each entry is a (cons name arity) pair; the cdr is
    // the next entry.
    std::vector<std::pair<aura::ast::NodeId, std::size_t>> ctor_entries;
    while (s.lex.peek().kind == TokenKind::LParen && !s.lex.eof()) {
        s.lex.consume(); // '('
        auto ctor_tok = s.lex.peek();
        if (ctor_tok.kind != TokenKind::Identifier) {
            skip_rparen(s);
            return NULL_NODE;
        }
        s.lex.consume();
        // Build a LiteralString node holding the ctor name.
        auto ctor_str_sym = s.pool.intern(ctor_tok.text);
        auto ctor_name_node = s.flat.add_literalstring(ctor_str_sym);

        // Count field type names (arity = number of identifiers
        // until the closing RParen). Phase 2 doesn't validate
        // that these are real types, just counts them.
        std::size_t arity = 0;
        while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
            // Only count simple identifiers; nested parens (e.g.
            // parametric types like (List T)) count as one for
            // arity purposes. Phase 2 keeps it simple.
            if (s.lex.peek().kind == TokenKind::Identifier) {
                ++arity;
                s.lex.consume();
            } else {
                // Skip non-identifier tokens (LParen, RParen, etc.)
                s.lex.consume();
            }
        }
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();

        ctor_entries.push_back({ctor_name_node, arity});
    }

    // Consume final ')'
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();

    // Build the alist of (name . arity) entries as a list of
    // pairs. Each entry is a single cons cell:
    //   (cons "Name" arity_int)
    // and the list itself is a chain of cons cells:
    //   (cons entry1 (cons entry2 ... ()))
    //
    // We use Call nodes (not raw Pair nodes) because the AST
    // doesn't expose a "create a Pair" — pair cells are only
    // produced at eval time by calling `cons`. (add_call wants
    // a NodeId for the func, not a bare SymId.)
    auto cons_var = s.flat.add_variable(s.pool.intern("cons"));
    auto nil_lit = s.flat.add_literal(0); // () — empty list
    aura::ast::NodeId name_list = nil_lit;
    for (auto it = ctor_entries.rbegin(); it != ctor_entries.rend(); ++it) {
        // Each entry: (cons "Name" arity)  — a single cons cell
        auto arity_lit = s.flat.add_literal(static_cast<std::int64_t>(it->second));
        std::array<aura::ast::NodeId, 2> entry_args{it->first, arity_lit};
        auto entry = s.flat.add_call(cons_var, entry_args);
        // cons the entry onto the running list
        std::array<aura::ast::NodeId, 2> list_args{entry, name_list};
        name_list = s.flat.add_call(cons_var, list_args);
    }

    // Build (adt:register-constructors <name_list>)
    auto prim_sym = s.pool.intern("adt:register-constructors");
    auto prim_var = s.flat.add_variable(prim_sym);
    std::array<aura::ast::NodeId, 1> call_args{name_list};
    auto call_id = s.flat.add_call(prim_var, call_args);
    s.flat.set_loc(call_id, tok.line, tok.column);
    return call_id;
}

NodeId parse_drop(ParserState& s) {
    auto tok = s.lex.consume(); // 'drop'
    auto inner = parse_expr(s);
    if (inner == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();
    auto id = s.flat.add_drop(inner);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

bool parse_type_expr(ParserState& s, std::string& out);

NodeId parse_cast(ParserState& s) {
    // Syntax: (cast expr : TypeName) or (cast expr TypeName)
    // Creates Coercion node: child[0]=expr, int_val=type_tag
    auto tok = s.lex.consume(); // 'cast'
    auto expr = parse_expr(s);
    if (expr == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }

    // Parse optional : then type name
    if (s.lex.peek().kind == TokenKind::Identifier && s.lex.peek().text == ":") {
        s.lex.consume(); // :
    }

    // Issue #5941: resolve through the tag table; Float is a first-class
    // cast and an unknown name is tag 5 so --typecheck reports it instead
    // of silently treating the cast as Dynamic.
    std::string type_text;
    if (!parse_type_expr(s, type_text)) {
        skip_rparen(s);
        return NULL_NODE;
    }
    std::uint32_t type_tag = 5; // unknown type name
    if (type_text == "Int")
        type_tag = 0;
    else if (type_text == "String")
        type_tag = 1;
    else if (type_text == "Bool")
        type_tag = 2;
    else if (type_text == "Any")
        type_tag = 3;
    else if (type_text == "Float")
        type_tag = 4;

    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();

    auto id = s.flat.add_coercion(expr, type_tag, 0);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

NodeId parse_check(ParserState& s) {
    // Syntax: (check expr : TypeName)
    // Creates TypeAnnotation node: child[0]=expr, sym_id=TypeName
    // If not followed by ': TypeName', treat as regular function call
    auto tok = s.lex.consume(); // 'check'
    // #5301: `(check)` with no operands is a zero-argument call, so a user
    // procedure named check stays callable from `(if (check) …)`. The
    // annotation form is `(check expr : Type)`. parse_expr sees ')' and
    // returns NULL, which #5235 then reports as a missing if condition.
    if (s.lex.peek().kind == TokenKind::RParen) {
        s.lex.consume();
        auto check_sym = s.pool.intern("check");
        auto func = s.flat.add_variable(check_sym);
        const std::vector<NodeId> no_args;
        auto id = s.flat.add_call(func, no_args);
        s.flat.set_loc(id, tok.line, tok.column);
        return id;
    }
    auto expr = parse_expr(s);
    if (expr == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }

    // Verify this is truly (check ... : Type), not (check x) as function call.
    // Issue #102: also accept `:?` and `_` as the type hole sentinels
    // directly, without requiring the `:` separator. The lexer treats
    // `:?` and `_` as identifier tokens, so the type name is the
    // token text itself. This lets LLM-generated code use either
    // `(check x :?)` or `(check x _)` interchangeably.
    if (s.lex.peek().kind == TokenKind::Identifier &&
        (s.lex.peek().text == ":" || s.lex.peek().text == ":?" || s.lex.peek().text == "_")) {
        std::string_view type_text = s.lex.peek().text;
        if (type_text == ":") {
            s.lex.consume(); // ':'
            // Now read the actual type name token.
            auto type_tok = s.lex.peek();
            if (type_tok.kind == TokenKind::Identifier) {
                type_text = type_tok.text;
                s.lex.consume(); // TypeName
            }
        } else {
            s.lex.consume(); // the `:?` or `_` token itself
        }
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();
        auto type_sym = s.pool.intern(type_text);
        auto id = s.flat.add_type_annotation(type_sym, expr);
        s.flat.set_loc(id, tok.line, tok.column);
        return id;
    }
    // Token after `check` and the expr is something else — also
    // accept the type hole directly when the next token after the
    // expr is `:?` or `_`. The `:` separator was the historical
    // form; the hole-only form is the LLM-friendly form.
    if (s.lex.peek().kind == TokenKind::Identifier &&
        (s.lex.peek().text == ":?" || s.lex.peek().text == "_")) {
        const std::string_view type_text = s.lex.peek().text;
        s.lex.consume(); // the `:?` or `_` token
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();
        auto type_sym = s.pool.intern(type_text);
        auto id = s.flat.add_type_annotation(type_sym, expr);
        s.flat.set_loc(id, tok.line, tok.column);
        return id;
    }

    // Issue #5936: the historical `(check expr Type)` spelling (no `:`) is
    // the type-check form too. It used to parse as a call to a primitive
    // named `check` with `Type` as an unbound argument, so plain/JIT exited
    // 4 and --ir returned the truthiness primitive's 1.
    if (s.lex.peek().kind == TokenKind::Identifier) {
        const std::string_view type_text = s.lex.peek().text;
        const bool type_like = type_text == "Int" || type_text == "String" || type_text == "Bool" ||
                               type_text == "Float" || type_text == "Any" || type_text == "Void" ||
                               type_text == ":?" || type_text == "_";
        s.lex.consume(); // TypeName or first extra argument
        if (type_like && s.lex.peek().kind == TokenKind::RParen) {
            s.lex.consume();
            auto type_sym = s.pool.intern(type_text);
            auto id = s.flat.add_type_annotation(type_sym, expr);
            s.flat.set_loc(id, tok.line, tok.column);
            return id;
        }
        // Not the two-argument type form: `check` is a regular function
        // with the consumed identifier as its second argument.
        auto check_sym2 = s.pool.intern("check");
        auto func2 = s.flat.add_variable(check_sym2);
        std::vector<NodeId> args2;
        args2.push_back(expr);
        args2.push_back(s.flat.add_variable(s.pool.intern(type_text)));
        while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
            auto arg2 = parse_expr(s);
            if (arg2 == NULL_NODE)
                break;
            args2.push_back(arg2);
        }
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();
        auto call2 = s.flat.add_call(func2, args2);
        s.flat.set_loc(call2, tok.line, tok.column);
        return call2;
    }

    // Not a valid type annotation — treat (check ...) as regular function call
    // Build a Call node with 'check' as the operator
    auto check_sym = s.pool.intern("check");
    auto func = s.flat.add_variable(check_sym);
    std::vector<NodeId> args;
    args.push_back(expr);
    // Collect any remaining args until )
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto arg = parse_expr(s);
        if (arg == NULL_NODE)
            break;
        args.push_back(arg);
    }
    if (s.lex.peek().kind == TokenKind::RParen)
        s.lex.consume();
    auto id = s.flat.add_call(func, args);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

// Issue #5941: parse a type expression in annotation position and render
// it canonically: `Int`, `(List Int)`, `(-> Int Int)`, nested to any
// depth. The TypeAnnotation sym_id holds this canonical string; the type
// checker resolves it against the registry.
bool parse_type_expr(ParserState& s, std::string& out) {
    auto tok = s.lex.peek();
    if (tok.kind == TokenKind::Identifier) {
        out.assign(tok.text);
        s.lex.consume();
        return true;
    }
    if (tok.kind != TokenKind::LParen)
        return false;
    s.lex.consume(); // '('
    auto head = s.lex.peek();
    if (head.kind != TokenKind::Identifier)
        return false;
    out.assign("(");
    out.append(head.text);
    s.lex.consume();
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        std::string part;
        if (!parse_type_expr(s, part))
            return false;
        out += " ";
        out += part;
    }
    if (s.lex.peek().kind != TokenKind::RParen)
        return false;
    s.lex.consume(); // ')'
    out += ")";
    return true;
}

NodeId parse_type_annot(ParserState& s, bool in_param_list) {
    // Syntax:
    //   (: name TypeName)       — annotate variable with type (no-op at runtime)
    //   (: name Type val)        — bind, annotate, and return val
    auto tok = s.lex.consume(); // :

    auto name_tok = s.lex.peek();
    if (name_tok.kind != TokenKind::Identifier) {
        skip_rparen(s);
        return NULL_NODE;
    }
    auto var_sym = s.pool.intern(name_tok.text);
    s.lex.consume(); // name

    // Issue #5941: simple or compound type expression, including a
    // top-level (-> …) signature.
    std::string type_text;
    if (!parse_type_expr(s, type_text)) {
        skip_rparen(s);
        return NULL_NODE;
    }
    auto type_sym = s.pool.intern(type_text);

    // Check for 3-arg form: (: name Type value-expr)
    if (s.lex.peek().kind != TokenKind::RParen) {
        // Consume value and return it with type annotation wrapping
        auto val = parse_expr(s);
        if (s.lex.peek().kind == TokenKind::RParen)
            s.lex.consume();
        if (val == NULL_NODE)
            return NULL_NODE;
        // Store var_sym in int_val_ so eval_flat can bind the variable.
        // The type checker will see the TypeAnnotation as the root and report the
        // correct type (Int, String, etc.).
        auto id = s.flat.add_type_annotation(type_sym, val, var_sym);
        s.flat.set_loc(id, tok.line, tok.column);
        return id;
    }

    s.lex.consume(); // RParen

    auto var_node = s.flat.add_variable(var_sym);
    // Issue #5941: a top-level 2-arg function signature (: f (-> ...))
    // is a static declaration, not a value. A bare (: x Int) keeps the
    // legacy value-annotation semantics (it evaluates x, so an unbound x
    // is reported); parameter annotations are never evaluated as values.
    if (!in_param_list && type_text.starts_with("(->")) {
        auto id = s.flat.add_type_annotation(type_sym, var_node, var_sym,
                                             /*declaration=*/true);
        s.flat.set_loc(id, tok.line, tok.column);
        return id;
    }
    // Parameter annotations and bare value annotations keep the legacy
    // shape (int_value 0, inner Variable): unparse round-trips them as
    // (: name Type), and a dangling (: x Int) still evaluates x.
    auto id = s.flat.add_type_annotation(type_sym, var_node);
    s.flat.set_loc(id, tok.line, tok.column);
    return id;
}

std::vector<std::pair<SymId, NodeId>> compile_pattern(ParserState& s, NodeId pattern_node,
                                                      SymId tmp, NodeId* out_test) {
    auto v = s.flat.get(pattern_node);
    std::vector<std::pair<SymId, NodeId>> bindings;
    auto var_tmp = s.flat.add_variable(tmp);
    auto sym_null_q = s.pool.intern("null?");
    auto sym_pair_q = s.pool.intern("pair?");
    auto sym_car = s.pool.intern("car");
    auto sym_cdr = s.pool.intern("cdr");
    auto sym_equal_q = s.pool.intern("equal?");

    // Issue #4491: only #f is false. Pattern tests must yield real
    // booleans, not integer 0/1 (0 is now true and matched every clause).
    auto bool_lit = [&](std::int64_t b) -> NodeId {
        auto id = s.flat.add_literal(b);
        s.flat.set_marker(id, aura::ast::SyntaxMarker::BoolLiteral);
        return id;
    };

    // Helper: call with args as initializer_list
    auto make_call = [&](SymId func, std::initializer_list<NodeId> args) -> NodeId {
        return s.flat.add_call(s.flat.add_variable(func), std::vector<NodeId>(args));
    };

    // Variable/wildcard pattern
    if (v.tag == NodeTag::Variable) {
        auto name = s.pool.resolve(v.sym_id);
        if (name == "_" || name == "else" ||
            (name.size() > 1 && name[0] == '_' && name != "__match_tmp")) {
            // Wildcard: match anything, no bindings. Issue #5934: `else`
            // is a fallback, not a variable binding of the whole subject.
            *out_test = bool_lit(1);
            return bindings;
        }
        // Variable binding: match anything, bind to whole value
        *out_test = bool_lit(1);
        bindings.emplace_back(v.sym_id, var_tmp);
        return bindings;
    }

    // Empty list () → (null? tmp)
    if (v.tag == NodeTag::LiteralInt && v.int_value == 0) {
        *out_test = make_call(sym_null_q, {var_tmp});
        return bindings;
    }

    // Literal number: (= tmp literal) via equal?
    if (v.tag == NodeTag::LiteralInt || v.tag == NodeTag::LiteralFloat ||
        v.tag == NodeTag::LiteralString) {
        *out_test = make_call(sym_equal_q, {var_tmp, pattern_node});
        return bindings;
    }

    // Quote pattern: (quote data) → (equal? tmp '(data))
    if (v.tag == NodeTag::Quote) {
        *out_test = make_call(sym_equal_q, {var_tmp, pattern_node});
        return bindings;
    }

    // Call: (list ...), (cons ...), or other function-like pattern
    if (v.tag == NodeTag::Call) {
        if (v.children.empty()) {
            *out_test = bool_lit(0);
            return bindings;
        }

        auto callee_v = s.flat.get(v.child(0));
        if (callee_v.tag == NodeTag::Variable) {
            auto callee_name = s.pool.resolve(callee_v.sym_id);

            // (quote data) pattern — explicit quote in call position
            if (callee_name == "quote" && v.children.size() > 1) {
                auto quoted = v.child(1);
                // Re-wrap as proper quote expression
                auto quoted_expr = s.flat.add_quote(quoted);
                *out_test = make_call(sym_equal_q, {var_tmp, quoted_expr});
                return bindings;
            }

            // (list p1 p2 ...) pattern
            if (callee_name == "list") {
                // Build chain: (pair? tmp) && (pair? (cdr tmp)) && ... && (null? (cddr... tmp))
                NodeId accumulated_test = bool_lit(1); // start with #t
                NodeId current = var_tmp;

                for (std::size_t i = 1; i < v.children.size(); ++i) {
                    // (pair? current)
                    auto pair_test = make_call(sym_pair_q, {current});
                    accumulated_test = s.flat.add_if(accumulated_test, pair_test, bool_lit(0));

                    auto elem = v.child(i);
                    auto elem_v = s.flat.get(elem);

                    // (car current) — extract element value
                    auto car_expr = make_call(sym_car, {current});

                    if (elem_v.tag == NodeTag::Variable) {
                        auto elem_name = s.pool.resolve(elem_v.sym_id);
                        if (elem_name != "_" && !(elem_name.size() > 1 && elem_name[0] == '_')) {
                            // Variable binding: bind car value
                            bindings.emplace_back(elem_v.sym_id, car_expr);
                        } // else: wildcard, skip
                    } else if (elem_v.tag == NodeTag::LiteralInt && elem_v.int_value == 0) {
                        // () — exact match car against empty list
                        auto eq_test = make_call(sym_equal_q, {car_expr, elem});
                        accumulated_test = s.flat.add_if(accumulated_test, eq_test, bool_lit(0));
                    } else if (elem_v.tag == NodeTag::LiteralInt ||
                               elem_v.tag == NodeTag::LiteralFloat ||
                               elem_v.tag == NodeTag::LiteralString) {
                        // Literal element match
                        auto eq_test = make_call(sym_equal_q, {car_expr, elem});
                        accumulated_test = s.flat.add_if(accumulated_test, eq_test, bool_lit(0));
                    }
                    // For (list ...) sub-patterns or other complex elements,
                    // we fall through and they match anything (no equality check)

                    // Move to next: (cdr current)
                    current = make_call(sym_cdr, {current});
                }

                // Final: (null? current) — proper list length check
                auto null_test = make_call(sym_null_q, {current});
                accumulated_test = s.flat.add_if(accumulated_test, null_test, bool_lit(0));

                *out_test = accumulated_test;
                return bindings;
            }

            // (cons p q) pattern
            if (callee_name == "cons" && v.children.size() >= 3) {
                // Test: (pair? tmp)
                *out_test = make_call(sym_pair_q, {var_tmp});

                auto car_pat = v.child(1);
                auto cdr_pat = v.child(2);
                auto car_v = s.flat.get(car_pat);
                auto cdr_v = s.flat.get(cdr_pat);

                auto car_expr = make_call(sym_car, {var_tmp});
                auto cdr_expr = make_call(sym_cdr, {var_tmp});

                // Car binding
                if (car_v.tag == NodeTag::Variable) {
                    auto ename = s.pool.resolve(car_v.sym_id);
                    if (ename != "_" && !(ename.size() > 1 && ename[0] == '_'))
                        bindings.emplace_back(car_v.sym_id, car_expr);
                }

                // Cdr binding
                if (cdr_v.tag == NodeTag::Variable) {
                    auto ename = s.pool.resolve(cdr_v.sym_id);
                    if (ename != "_" && !(ename.size() > 1 && ename[0] == '_'))
                        bindings.emplace_back(cdr_v.sym_id, cdr_expr);
                }

                return bindings;
            }

            // Constructor pattern: (CtorName sub-patterns...)
            // Matches tagged lists: (cons 'tag (cons field1 (cons field2 ...)))
            // Tests: (pair? tmp) && (equal? (car tmp) 'CtorName)
            // Then sub-patterns match against (car (cdr tmp)), (car (cdr (cdr tmp))), ...
            {
                auto ctor_name = s.pool.resolve(callee_v.sym_id);
                // Ignore list/cons/pair/quote — handled above
                if (ctor_name != "list" && ctor_name != "cons" && ctor_name != "pair") {
                    // Zero-arg constructor: (CtorName) with no sub-patterns
                    // The value IS the constructor function (a closure), not a pair.
                    // Compare directly using equal?.
                    if (v.children.size() == 1) {
                        // Zero-arg constructor: compare subject against a built pair.
                        // Build (cons "CtorName" ()) which is how zero-arg constructors are stored.
                        auto ctor_str_node = s.flat.add_literalstring(s.pool.intern(ctor_name));
                        auto null_lit = s.flat.add_literal(0);
                        auto ctor_val = make_call(s.pool.intern("cons"), {ctor_str_node, null_lit});
                        *out_test = make_call(sym_equal_q, {var_tmp, ctor_val});
                        return bindings;
                    }
                    // Test 1: (pair? tmp) — value must be a pair
                    NodeId accumulated_test = make_call(sym_pair_q, {var_tmp});

                    // Test 2: (equal? (car tmp) "CtorName") — tag match as string
                    // The constructor stores the tag as a string in the pair heap
                    auto ctor_str = s.flat.add_literalstring(s.pool.intern(ctor_name));
                    auto tag_test = make_call(s.pool.intern("string=?"),
                                              {make_call(sym_car, {var_tmp}), ctor_str});
                    accumulated_test = s.flat.add_if(accumulated_test, tag_test, bool_lit(0));

                    // Walk sub-patterns starting from (cdr tmp)
                    auto current = make_call(sym_cdr, {var_tmp});
                    for (std::size_t i = 1; i < v.children.size(); ++i) {
                        auto elem = v.child(i);
                        auto elem_v = s.flat.get(elem);

                        // (pair? current) — ensure list structure
                        auto pair_check = make_call(sym_pair_q, {current});
                        accumulated_test = s.flat.add_if(accumulated_test, pair_check, bool_lit(0));

                        // Null-guarded field extraction for type checker safety
                        auto null_check = make_call(sym_null_q, {current});
                        auto zero_lit = s.flat.add_literal(0);
                        auto car_expr = make_call(sym_car, {current});
                        auto elem_car = s.flat.add_if(null_check, zero_lit, car_expr);

                        if (elem_v.tag == NodeTag::Variable) {
                            auto elem_name = s.pool.resolve(elem_v.sym_id);
                            if (elem_name != "_" &&
                                !(elem_name.size() > 1 && elem_name[0] == '_')) {
                                bindings.emplace_back(elem_v.sym_id, elem_car);
                            }
                        } else if (elem_v.tag == NodeTag::LiteralInt ||
                                   elem_v.tag == NodeTag::LiteralFloat ||
                                   elem_v.tag == NodeTag::LiteralString) {
                            auto eq_test = make_call(sym_equal_q, {elem_car, elem});
                            accumulated_test =
                                s.flat.add_if(accumulated_test, eq_test, bool_lit(0));
                        }

                        current = make_call(sym_cdr, {current});
                    }

                    // Final: (null? current) — proper length
                    auto null_test = make_call(sym_null_q, {current});
                    accumulated_test = s.flat.add_if(accumulated_test, null_test, bool_lit(0));

                    *out_test = accumulated_test;
                    return bindings;
                }
            }
        }
    }

    // Default fallback: exact equality match
    *out_test = make_call(sym_equal_q, {var_tmp, pattern_node});
    return bindings;
}

// ── Quasiquote expansion ───────────────────────────────────────

// Check if a node is (unquote ...)
static bool is_unquote(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                       NodeId id) {
    if (id == NULL_NODE)
        return false;
    auto v = flat.get(id);
    if (v.tag != NodeTag::Call || v.children.empty())
        return false;
    auto callee = flat.get(v.child(0));
    return callee.tag == NodeTag::Variable && pool.resolve(callee.sym_id) == "unquote";
}

// Check if a node is (unquote-splicing ...)
static bool is_unquote_splicing(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                NodeId id) {
    if (id == NULL_NODE)
        return false;
    auto v = flat.get(id);
    if (v.tag != NodeTag::Call || v.children.empty())
        return false;
    auto callee = flat.get(v.child(0));
    return callee.tag == NodeTag::Variable && pool.resolve(callee.sym_id) == "unquote-splicing";
}

// Check if a node is (quasiquote ...)
static bool is_quasiquote(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                          NodeId id) {
    if (id == NULL_NODE)
        return false;
    auto v = flat.get(id);
    if (v.tag != NodeTag::Call || v.children.empty())
        return false;
    auto callee = flat.get(v.child(0));
    return callee.tag == NodeTag::Variable && pool.resolve(callee.sym_id) == "quasiquote";
}

// Issue #4760: code for the two-element list (<head> <elem>).
static NodeId qq_list_4760(ParserState& s, std::string_view head, NodeId elem) {
    auto tail = s.flat.add_call(
        s.flat.add_variable(s.pool.intern("cons")),
        std::vector<aura::ast::NodeId>{elem, s.flat.add_quote(s.flat.add_literal(0))});
    auto hq = s.flat.add_quote(s.flat.add_variable(s.pool.intern(head)));
    return s.flat.add_call(s.flat.add_variable(s.pool.intern("cons")),
                           std::vector<aura::ast::NodeId>{hq, tail});
}

NodeId expand_qq(ParserState& s, NodeId expr, int depth) {
    // Prevent stack overflow from exceessive quasiquote nesting
    if (depth > 4)
        return NULL_NODE;
    if (expr == NULL_NODE) {
        // Empty quasiquote: (quote ())
        return s.flat.add_quote(s.flat.add_literal(0));
    }

    auto v = s.flat.get(expr);

    // Non-Call compound nodes: special forms parsed by keyword (IfExpr, Lambda, Let, etc.)
    // The keyword (if, lambda, etc.) is LOST by parse_list — we need to reconstruct it
    if (v.tag != NodeTag::Call) {
        // Variables and literals: (quote expr)
        // Issue #4760: 'X inside a template is (quote X) with X still a
        // template, so `(a ',x) substitutes x.
        if (v.tag == NodeTag::Quote && !v.children.empty())
            return qq_list_4760(s, "quote", expand_qq(s, v.child(0), depth));
        if (v.tag == NodeTag::Variable || v.tag == NodeTag::LiteralInt ||
            v.tag == NodeTag::LiteralFloat || v.tag == NodeTag::LiteralString ||
            v.tag == NodeTag::Quote) {
            return s.flat.add_quote(expr);
        }
        // Other compound nodes (IfExpr, Begin, Lambda, etc.) with children:
        // Build a list that starts with (quote <form-name>) followed by child expansions
        if (v.children.size() > 0) {
            // Determine the form name based on node tag
            std::string form_name;
            switch (v.tag) {
                case NodeTag::IfExpr:
                    form_name = "if";
                    break;
                case NodeTag::Lambda:
                    form_name = "lambda";
                    break;
                case NodeTag::Let:
                    form_name = "let";
                    break;
                case NodeTag::LetRec:
                    form_name = "letrec";
                    break;
                case NodeTag::Define:
                    form_name = "define";
                    break;
                case NodeTag::Begin:
                    form_name = "begin";
                    break;
                case NodeTag::Set:
                    form_name = "set!";
                    break;
                default:
                    return s.flat.add_quote(expr);
            }
            // Build: (cons (quote <form-name>) (cons arg0 (cons arg1 ... (quote ()))))
            // where args are: params (if Lambda) + children + extra elements
            std::vector<NodeId> args_to_expand;

            // For Lambda, add quoted parameter list as first arg
            if (v.tag == NodeTag::Lambda) {
                NodeId params_list = s.flat.add_quote(s.flat.add_literal(0)); // (quote ())
                for (int pi = static_cast<int>(v.params.size()) - 1; pi >= 0; --pi) {
                    auto param_var = s.flat.add_variable(reintern_resolved(s.pool, v.params[pi]));
                    auto param_quoted = s.flat.add_quote(param_var);
                    auto cv = s.flat.add_variable(s.pool.intern("cons"));
                    params_list = s.flat.add_call(
                        cv, std::vector<aura::ast::NodeId>{param_quoted, params_list});
                }
                args_to_expand.push_back(params_list);
            }

            bool has_fn_list = false; // for define shorthand
            // For Define shorthand (define+lambda child), replace with (fn params) list
            if (v.tag == NodeTag::Define && v.children.size() == 1 &&
                v.sym_id != ast::INVALID_SYM) {
                auto child_v = s.flat.get(v.child(0));
                if (child_v.tag == NodeTag::Lambda) {
                    // Build (fn params) list
                    auto fn_var = s.flat.add_variable(reintern_resolved(s.pool, v.sym_id));
                    auto fn_quoted = s.flat.add_quote(fn_var);
                    NodeId fn_params_list = s.flat.add_quote(s.flat.add_literal(0));
                    for (int pi = static_cast<int>(child_v.params.size()) - 1; pi >= 0; --pi) {
                        auto pvar =
                            s.flat.add_variable(reintern_resolved(s.pool, child_v.params[pi]));
                        auto pquoted = s.flat.add_quote(pvar);
                        auto cv = s.flat.add_variable(s.pool.intern("cons"));
                        fn_params_list = s.flat.add_call(
                            cv, std::vector<aura::ast::NodeId>{pquoted, fn_params_list});
                    }
                    auto cv = s.flat.add_variable(s.pool.intern("cons"));
                    args_to_expand.push_back(s.flat.add_call(
                        cv, std::vector<aura::ast::NodeId>{fn_quoted, fn_params_list}));
                    has_fn_list = true;
                    // Also add the lambda body as args
                    for (std::size_t bci = 0; bci < child_v.children.size(); ++bci) {
                        auto expanded = expand_qq(s, child_v.child(bci), depth);
                        args_to_expand.push_back(expanded);
                    }
                }
            }

            // Add children (skip for define shorthand — already handled above)
            if (!has_fn_list) {
                for (std::size_t ci = 0; ci < v.children.size(); ++ci) {
                    auto expanded = expand_qq(s, v.child(ci), depth);
                    args_to_expand.push_back(expanded);
                }
            }

            // Build result: (quote ()) then prepend each arg
            NodeId result = s.flat.add_quote(s.flat.add_literal(0));
            for (int i = static_cast<int>(args_to_expand.size()) - 1; i >= 0; --i) {
                auto cons_var = s.flat.add_variable(s.pool.intern("cons"));
                result = s.flat.add_call(cons_var,
                                         std::vector<aura::ast::NodeId>{args_to_expand[i], result});
            }

            // Prepend (quote <form-name>)
            auto form_var = s.flat.add_variable(s.pool.intern(form_name));
            auto form_quote = s.flat.add_quote(form_var);
            auto cons_var2 = s.flat.add_variable(s.pool.intern("cons"));
            result = s.flat.add_call(cons_var2, std::vector<aura::ast::NodeId>{form_quote, result});
            return result;
        }
        return s.flat.add_quote(expr);
    }

    // Empty list: (quote ())
    if (v.children.empty()) {
        return s.flat.add_quote(expr);
    }

    // Handle unquote at depth 0: just return the inner expression
    if (depth == 0 && is_unquote(s.flat, s.pool, expr)) {
        if (v.children.size() > 1)
            return v.child(1);
        return expr;
    }

    // Handle unquote at depth > 0: (quote (unquote ...))
    if (depth > 0 && is_unquote(s.flat, s.pool, expr)) {
        if (v.children.size() > 1) {
            // Issue #4760: build (unquote <inner>) — quoting the expanded
            // inner returned its list-building code as data.
            return qq_list_4760(s, "unquote", expand_qq(s, v.child(1), depth - 1));
        }
        return s.flat.add_quote(expr);
    }

    // Handle unquote-splicing at depth 0: return the inner expression
    if (depth == 0 && is_unquote_splicing(s.flat, s.pool, expr)) {
        if (v.children.size() > 1)
            return v.child(1);
        return expr;
    }

    // Handle unquote-splicing at depth > 0: (quote (unquote-splicing ...))
    if (depth > 0 && is_unquote_splicing(s.flat, s.pool, expr)) {
        if (v.children.size() > 1) {
            return qq_list_4760(s, "unquote-splicing", expand_qq(s, v.child(1), depth - 1));
        }
        return s.flat.add_quote(expr);
    }

    // Handle nested quasiquote
    if (is_quasiquote(s.flat, s.pool, expr)) {
        if (v.children.size() > 1) {
            // Issue #4760: the nested template is the datum (quasiquote ...),
            // not a call to an unbound `quasiquote`.
            return qq_list_4760(s, "quasiquote", expand_qq(s, v.child(1), depth + 1));
        }
    }

    // Pair/list: expand all children
    return expand_qq_pair(s, expr, depth);
}

NodeId expand_qq_pair(ParserState& s, NodeId expr, int depth) {
    auto v = s.flat.get(expr);

    // Build from right to left, starting with (quote ()), consing each element
    NodeId result = s.flat.add_quote(s.flat.add_literal(0)); // (quote ())

    for (int i = static_cast<int>(v.children.size()) - 1; i >= 0; --i) {
        auto child = v.child(i);

        // Handle unquote-splicing at depth 0: (append expr result)
        if (depth == 0 && is_unquote_splicing(s.flat, s.pool, child)) {
            auto child_v = s.flat.get(child);
            auto spliced = child_v.children.size() > 1 ? child_v.child(1) : child;
            auto append_var = s.flat.add_variable(s.pool.intern("append"));
            result = s.flat.add_call(append_var, std::vector<aura::ast::NodeId>{spliced, result});
        } else {
            auto expanded = expand_qq(s, child, depth);
            auto cons_var = s.flat.add_variable(s.pool.intern("cons"));
            result = s.flat.add_call(cons_var, std::vector<aura::ast::NodeId>{expanded, result});
        }
    }

    return result;
}

// ── Free function ──────────────────────────────────────────────
// ── Issue #4496: case / do / let-values ─────────────────────────────
namespace {
    SymId fresh_desugar_sym(ParserState& s, std::string_view base) {
        static std::atomic<std::uint64_t> counter{0};
        return s.pool.intern(std::format("__{}_{}", base, counter.fetch_add(1)));
    }

    NodeId parse_body_seq(ParserState& s) {
        std::vector<NodeId> body;
        while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
            auto e = parse_expr(s);
            if (e == NULL_NODE)
                break;
            body.push_back(e);
        }
        if (body.empty())
            return NULL_NODE;
        return body.size() == 1 ? body[0] : s.flat.add_begin(body);
    }

    NodeId void_node(ParserState& s) {
        std::vector<NodeId> none;
        return s.flat.add_begin(none);
    }
} // namespace

// (case key ((d1 d2 ...) e ...) ... (else e ...))
//   → (let ((tmp key)) (if (member tmp '(d1 d2 ...)) (begin e ...) ...))
// Datums compare with equal? (symbols are interned strings in Aura).
NodeId parse_case(ParserState& s) {
    if (!enter_parse_depth(s))
        return NULL_NODE;
    ParseDepthScope5496 _depth{s.depth};
    s.lex.consume(); // 'case'
    auto key = parse_expr(s);
    if (key == NULL_NODE) {
        skip_rparen(s);
        return NULL_NODE;
    }
    auto tmp = fresh_desugar_sym(s, "case");
    struct Clause {
        NodeId test; // NULL_NODE = else
        NodeId body;
    };
    std::vector<Clause> clauses;
    while (s.lex.peek().kind == TokenKind::LParen) {
        s.lex.consume(); // '('
        NodeId test = NULL_NODE;
        auto p = s.lex.peek();
        if (p.kind == TokenKind::Identifier && p.text == "else") {
            s.lex.consume();
        } else if (p.kind == TokenKind::LParen) {
            auto datums = parse_val(s);
            if (datums == NULL_NODE) {
                skip_rparen(s);
                return NULL_NODE;
            }
            test = s.flat.add_call(
                s.flat.add_variable(s.pool.intern("member")),
                std::vector<NodeId>{s.flat.add_variable(tmp), s.flat.add_quote(datums)});
        } else {
            skip_rparen(s);
            return NULL_NODE;
        }
        auto body = parse_body_seq(s);
        if (body == NULL_NODE || s.lex.peek().kind != TokenKind::RParen)
            return NULL_NODE;
        s.lex.consume(); // ')'
        clauses.push_back({test, body});
    }
    if (s.lex.peek().kind != TokenKind::RParen)
        return NULL_NODE;
    s.lex.consume(); // ')'
    NodeId result = void_node(s);
    for (auto it = clauses.rbegin(); it != clauses.rend(); ++it)
        result = it->test == NULL_NODE ? it->body : s.flat.add_if(it->test, it->body, result);
    return s.flat.add_let(tmp, key, result);
}

// (do ((var init step) ...) (test res ...) body ...)
//   → (let loop ((var init) ...) (if test (begin res ...) (begin body ... (loop step ...))))
NodeId parse_do(ParserState& s) {
    s.lex.consume(); // 'do'
    if (s.lex.peek().kind != TokenKind::LParen)
        return NULL_NODE;
    s.lex.consume();
    std::vector<SymId> vars;
    std::vector<NodeId> inits;
    std::vector<NodeId> steps;
    while (s.lex.peek().kind == TokenKind::LParen) {
        s.lex.consume();
        auto n = s.lex.consume();
        if (n.kind != TokenKind::Identifier)
            return NULL_NODE;
        auto var = s.pool.intern(n.text);
        auto init = parse_expr(s);
        if (init == NULL_NODE)
            return NULL_NODE;
        NodeId step = NULL_NODE;
        if (s.lex.peek().kind != TokenKind::RParen) {
            step = parse_expr(s);
            if (step == NULL_NODE)
                return NULL_NODE;
        }
        if (s.lex.consume().kind != TokenKind::RParen)
            return NULL_NODE;
        vars.push_back(var);
        inits.push_back(init);
        steps.push_back(step == NULL_NODE ? s.flat.add_variable(var) : step);
    }
    if (s.lex.consume().kind != TokenKind::RParen)
        return NULL_NODE;
    // (test res ...)
    if (s.lex.consume().kind != TokenKind::LParen)
        return NULL_NODE;
    auto test = parse_expr(s);
    if (test == NULL_NODE)
        return NULL_NODE;
    NodeId res = NULL_NODE;
    if (s.lex.peek().kind != TokenKind::RParen)
        res = parse_body_seq(s);
    if (s.lex.consume().kind != TokenKind::RParen)
        return NULL_NODE;
    if (res == NULL_NODE)
        res = void_node(s);
    std::vector<NodeId> body;
    while (s.lex.peek().kind != TokenKind::RParen && !s.lex.eof()) {
        auto e = parse_expr(s);
        if (e == NULL_NODE)
            break;
        body.push_back(e);
    }
    if (s.lex.consume().kind != TokenKind::RParen)
        return NULL_NODE;
    auto loop = fresh_desugar_sym(s, "do_loop");
    body.push_back(s.flat.add_call(s.flat.add_variable(loop), steps));
    auto iter = body.size() == 1 ? body[0] : s.flat.add_begin(body);
    auto lam = s.flat.add_lambda(vars, s.flat.add_if(test, res, iter));
    return s.flat.add_letrec(loop, lam, s.flat.add_call(s.flat.add_variable(loop), inits));
}

// (let-values (((a b ...) expr) ...) body ...)
//   → (let ((tmp expr)) …bindings… body)
// `values` (std/list) returns its one argument as is. Zero or several
// values are a vector whose slot 0 is the symbol `values` (#5096). A
// bare list is one value: receiving it as two formals is an arity error.
namespace {
    NodeId lv_lit(ParserState& s, std::int64_t n) {
        return s.flat.add_literal(n);
    }
    NodeId lv_var(ParserState& s, SymId name) {
        return s.flat.add_variable(name);
    }
    NodeId lv_call(ParserState& s, const char* name, std::vector<NodeId> args) {
        return s.flat.add_call(s.flat.add_variable(s.pool.intern(name)), std::move(args));
    }
    NodeId lv_bool(ParserState& s, bool t) {
        auto id = s.flat.add_literal(t ? 1 : 0);
        s.flat.set_marker(id, aura::ast::SyntaxMarker::BoolLiteral);
        return id;
    }
    NodeId lv_error(ParserState& s) {
        return lv_call(s, "error",
                       {s.flat.add_literalstring(s.pool.intern("let-values: arity mismatch"))});
    }
    // #t when tmp is a #(values …) object. Each branch is a fresh node so the
    // tree has one parent per child.
    NodeId lv_is_values(ParserState& s, SymId tmp) {
        auto tag = s.flat.add_quote(lv_var(s, s.pool.intern("values")));
        return s.flat.add_if(
            lv_call(s, "vector?", {lv_var(s, tmp)}),
            s.flat.add_if(
                lv_call(s, ">", {lv_call(s, "vector-length", {lv_var(s, tmp)}), lv_lit(s, 0)}),
                s.flat.add_if(
                    lv_call(s, "eq?",
                            {lv_call(s, "vector-ref", {lv_var(s, tmp), lv_lit(s, 0)}), tag}),
                    lv_bool(s, true), lv_bool(s, false)),
                lv_bool(s, false)),
            lv_bool(s, false));
    }
    NodeId lv_len_is(ParserState& s, SymId tmp, std::int64_t n) {
        return lv_call(s, "=", {lv_call(s, "vector-length", {lv_var(s, tmp)}), lv_lit(s, n)});
    }
} // namespace

NodeId parse_let_values(ParserState& s, bool sequential) {
    s.lex.consume(); // 'let-values' or 'let*-values'
    if (s.lex.consume().kind != TokenKind::LParen)
        return NULL_NODE;
    struct Group {
        std::vector<SymId> formals;
        NodeId expr;
    };
    std::vector<Group> groups;
    while (s.lex.peek().kind == TokenKind::LParen) {
        s.lex.consume();
        if (s.lex.consume().kind != TokenKind::LParen)
            return NULL_NODE;
        Group g;
        while (s.lex.peek().kind == TokenKind::Identifier)
            g.formals.push_back(s.pool.intern(s.lex.consume().text));
        if (s.lex.consume().kind != TokenKind::RParen)
            return NULL_NODE; // dotted rest formals are not supported
        g.expr = parse_expr(s);
        if (g.expr == NULL_NODE || s.lex.consume().kind != TokenKind::RParen)
            return NULL_NODE;
        groups.push_back(std::move(g));
    }
    if (s.lex.consume().kind != TokenKind::RParen)
        return NULL_NODE;
    auto body = parse_body_seq(s);
    if (body == NULL_NODE || s.lex.consume().kind != TokenKind::RParen)
        return NULL_NODE;
    // let-values evaluates every expr before binding any formal;
    // let*-values nests each group's tmp let inside the previous one, so
    // group N sees group N-1's bindings.
    std::vector<SymId> tmps;
    for (std::size_t gi = 0; gi < groups.size(); ++gi)
        tmps.push_back(fresh_desugar_sym(s, "lv"));
    NodeId inner = body;
    for (std::size_t gi = groups.size(); gi-- > 0;) {
        const auto& g = groups[gi];
        const auto n = g.formals.size();
        const auto tmp = tmps[gi];
        if (n == 1) {
            // One formal accepts a bare value. A values-object must carry
            // exactly one payload; the wrong count raises instead of binding
            // the vector. The continuation is a single let, so the body node
            // has one parent.
            auto payload = s.flat.add_if(
                lv_is_values(s, tmp),
                s.flat.add_if(lv_len_is(s, tmp, 2),
                              lv_call(s, "vector-ref", {lv_var(s, tmp), lv_lit(s, 1)}),
                              lv_error(s)),
                lv_var(s, tmp));
            inner = s.flat.add_let(g.formals[0], payload, inner);
        } else if (n == 0) {
            inner =
                s.flat.add_if(lv_is_values(s, tmp),
                              s.flat.add_if(lv_len_is(s, tmp, 1), inner, lv_error(s)), lv_error(s));
        } else {
            NodeId unpacked = inner;
            for (std::size_t k = n; k-- > 0;) {
                auto ref = lv_call(s, "vector-ref",
                                   {lv_var(s, tmp), lv_lit(s, static_cast<std::int64_t>(k + 1))});
                unpacked = s.flat.add_let(g.formals[k], ref, unpacked);
            }
            inner = s.flat.add_if(lv_is_values(s, tmp),
                                  s.flat.add_if(lv_len_is(s, tmp, static_cast<std::int64_t>(n + 1)),
                                                unpacked, lv_error(s)),
                                  lv_error(s));
        }
        if (sequential)
            inner = s.flat.add_let(tmps[gi], g.expr, inner);
    }
    if (!sequential) {
        for (std::size_t gi = groups.size(); gi-- > 0;)
            inner = s.flat.add_let(tmps[gi], groups[gi].expr, inner);
    }
    return inner;
}


// (parameterize ((p v) ...) body ...)   [Issue #5005 / #5096]
//   -> nested lets with parser-fresh symbols. The parameter expression
//      is evaluated once into `pbind`; save, set and restore all call
//      that binding. Reusing the expression node re-ran it (a call such
//      as (fresh) built three different parameters).
//      (let ((pbind <param>))
//        (let ((old (pbind)))
//          (pbind v)
//          (let ((res (try body
//                          (catch (ex) (begin (pbind 'parameter-raw-set old)
//                                             (raise ex))))))
//            (pbind 'parameter-raw-set old)
//            res)))
// A parameter procedure accepts (p 'parameter-raw-set v): set without
// running the converter (restore semantics).  Nested / sequential forms
// get distinct fresh names, so Aura's single-frame let cannot shadow an
// outer save.
NodeId parse_parameterize(ParserState& s) {
    s.lex.consume(); // 'parameterize'
    if (s.lex.peek().kind != TokenKind::LParen)
        return NULL_NODE;
    s.lex.consume();
    std::vector<std::pair<NodeId, NodeId>> binds;
    while (s.lex.peek().kind == TokenKind::LParen) {
        s.lex.consume();
        auto p = parse_expr(s);
        auto v = parse_expr(s);
        if (p == NULL_NODE || v == NULL_NODE || s.lex.consume().kind != TokenKind::RParen)
            return NULL_NODE;
        binds.emplace_back(p, v);
    }
    if (s.lex.consume().kind != TokenKind::RParen) // end of binding list
        return NULL_NODE;
    auto body = parse_body_seq(s);
    if (body == NULL_NODE)
        return NULL_NODE;
    if (s.lex.peek().kind != TokenKind::RParen)
        return NULL_NODE;
    s.lex.consume(); // end of parameterize

    auto sym = [&](std::string_view name) { return s.flat.add_variable(s.pool.intern(name)); };
    auto raw_set_key = [&]() {
        return s.flat.add_quote(s.flat.add_variable(s.pool.intern("parameter-raw-set")));
    };
    auto restore_call = [&](NodeId param, NodeId old) {
        return s.flat.add_call(param, std::vector<NodeId>{raw_set_key(), s.flat.add_variable(old)});
    };

    NodeId inner = body;
    for (std::size_t i = binds.size(); i-- > 0;) {
        auto param_expr = binds[i].first;
        auto value = binds[i].second;
        auto pbind = fresh_desugar_sym(s, "pbind");
        auto pvar = [&]() { return s.flat.add_variable(pbind); };
        auto old = fresh_desugar_sym(s, "pold");
        auto res = fresh_desugar_sym(s, "pres");
        auto ex = fresh_desugar_sym(s, "pe");
        auto old_init = s.flat.add_call(pvar(), std::vector<NodeId>{});
        auto set_call = s.flat.add_call(pvar(), std::vector<NodeId>{value});
        auto raise_call =
            s.flat.add_call(sym("raise"), std::vector<NodeId>{s.flat.add_variable(ex)});
        auto handler = s.flat.add_begin(std::vector<NodeId>{restore_call(pvar(), old), raise_call});
        auto catch_call = s.flat.add_call(
            sym("catch"),
            std::vector<NodeId>{s.flat.add_call(s.flat.add_variable(ex), {}), handler});
        auto try_form = s.flat.add_call(sym("try"), std::vector<NodeId>{inner, catch_call});
        auto res_body = s.flat.add_begin(
            std::vector<NodeId>{restore_call(pvar(), old), s.flat.add_variable(res)});
        auto res_let = s.flat.add_let(res, try_form, res_body);
        inner = s.flat.add_let(
            pbind, param_expr,
            s.flat.add_let(old, old_init,
                           s.flat.add_begin(std::vector<NodeId>{set_call, res_let})));
    }
    return inner;
}

} // namespace aura::parser::detail

namespace aura::parser {

using namespace aura::ast;

// Public API: pure function. Constructs a ParserState (stack
// allocation, no hidden state visible to caller), walks the
// source, returns the result. The ParserState is destroyed on
// return — no state escapes this function.
FlatParseResult parse_to_flat(std::string_view source, FlatAST& flat, StringPool& pool,
                              std::span<const SourceLineOrigin> origins) {
    detail::ParserState s{flat, pool, Lexer(source, origins), 0};
    auto result = detail::parse(s, source, origins);
    // Issue #273: define-module (and similar) append body exprs via
    // insert_child, which bumps generation_ per op. Refresh all live
    // node_gen_ entries so eval_flat / typecheck see valid NodeIds.
    if (result.success && result.root != aura::ast::NULL_NODE)
        flat.restamp_all_node_generations();
    return result;
}

} // namespace aura::parser
