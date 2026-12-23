module;
#include "core/scale_constants.hh"

module aura.parser.lexer;
import std;

namespace aura::parser {

Lexer::Lexer(std::string_view source, std::span<const SourceLineOrigin> origins)
    : source_(source)
    , origins_(origins) {
    adopt_line_origin();
}

void Lexer::adopt_line_origin() {
    if (origins_.empty())
        return;
    if (!origin_armed_) {
        if (pos_ < origins_.front().offset)
            return;
        file_line_ = origins_.front().line;
        origin_armed_ = true;
        origin_i_ = 0;
    }
    while (origin_i_ + 1 < origins_.size() && pos_ >= origins_[origin_i_ + 1].offset) {
        ++origin_i_;
        file_line_ = origins_[origin_i_].line;
    }
}

void Lexer::bump_line() {
    ++line_;
    ++file_line_;
    col_ = 1;
    adopt_line_origin();
}

Token Lexer::advance() {
    skip_ws();
    if (unterminated_block_comment_) {
        unterminated_block_comment_ = false; // emit the error once, then EOF
        // Issue #4875: report the comment's own start, not EOF. make_tok
        // would stamp the post-skip line/column here.
        return Token{TokenKind::Error, "#|", unterminated_block_comment_line_,
                     unterminated_block_comment_column_};
    }
    if (pos_ >= source_.size())
        return make_tok(TokenKind::EndOfFile, "");
    char c = source_[pos_];
    switch (c) {
        case '(': {
            auto tok = make_tok(TokenKind::LParen, source_.substr(pos_, 1));
            ++pos_;
            // Issue #5199: "(;" opens a real list; ';' then comments out the
            // rest of the line. Record that before skip_ws eats the comment.
            const bool semi = pos_ < source_.size() && source_[pos_] == ';';
            open_parens_.push_back(OpenParenLoc{tok.line, tok.column, semi, file_line_});
            return tok;
        }
        case ')':
            if (!open_parens_.empty())
                open_parens_.pop_back();
            return make_tok(TokenKind::RParen, source_.substr(pos_++, 1));
        case '\'':
            return make_tok(TokenKind::Quote, source_.substr(pos_++, 1));
        case '`':
            return make_tok(TokenKind::QuasiQuote, source_.substr(pos_++, 1));
        case ',': {
            if (pos_ + 1 < source_.size() && source_[pos_ + 1] == '@') {
                pos_ += 2;
                return make_tok(TokenKind::UnquoteSplicing, ",@");
            }
            return make_tok(TokenKind::Unquote, source_.substr(pos_++, 1));
        }
        case '.': {
            // Issue #4498: .5 is a float literal (R7RS).
            if (pos_ + 1 < source_.size() &&
                std::isdigit(static_cast<unsigned char>(source_[pos_ + 1])))
                return read_number();
            if (pos_ + 2 < source_.size() && source_[pos_ + 1] == '.' && source_[pos_ + 2] == '.') {
                auto tok = make_tok(TokenKind::Ellipsis, "...");
                pos_ += 3;
                return tok;
            }
            return make_tok(TokenKind::Dot, source_.substr(pos_++, 1));
        }
        default:
            if (std::isdigit(static_cast<unsigned char>(c)) ||
                (c == '-' && pos_ + 1 < source_.size() &&
                 std::isdigit(static_cast<unsigned char>(source_[pos_ + 1]))))
                return read_number();
            // Issue #4498: -.5
            if (c == '-' && pos_ + 2 < source_.size() && source_[pos_ + 1] == '.' &&
                std::isdigit(static_cast<unsigned char>(source_[pos_ + 2])))
                return read_number();
            if (std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == '+' || c == '*' ||
                c == '-' || c == '/' || c == '=' || c == '<' || c == '>' || c == '!' || c == '?' ||
                c == ':' || c == '&' || c == '%')
                return read_identifier();
            // Issue #4805: R7RS |...| symbol quoting (`||` is the empty symbol).
            if (c == '|') {
                // Issue #4875: a `|#` with no open block comment. Read as a
                // |symbol| it swallowed everything up to the next `|` (or the
                // whole rest of the file) without a word. A |#name| symbol on
                // one line still reads as a symbol.
                if (pos_ + 1 < source_.size() && source_[pos_ + 1] == '#') {
                    std::size_t k = pos_ + 2;
                    while (k < source_.size() && source_[k] != '|' && source_[k] != '\n')
                        ++k;
                    if (k >= source_.size() || source_[k] != '|') {
                        auto tok = make_tok(TokenKind::Error, "|#");
                        pos_ += 2;
                        return tok;
                    }
                }
                return read_pipe_symbol();
            }
            if (c == '"')
                return read_string();
            // Ghuloum Step 9: #f, #t boolean literals and # identifiers (eq?)
            if (c == '#' && pos_ + 1 < source_.size()) {
                auto next = source_[pos_ + 1];
                if (next == 'f' || next == 't') {
                    // #5235: column unit is raw source bytes, not the token
                    // text ("1" is the decoded value of the two-byte "#t").
                    pos_ += 2;
                    Token btok{TokenKind::Bool, (next == 't') ? "1" : "0", line_, col_};
                    col_ += 2;
                    return btok;
                }
                if (next == '(') {
                    pos_ += 2;
                    auto tok = make_tok(TokenKind::HashLParen, "#(");
                    const bool semi = pos_ < source_.size() && source_[pos_] == ';';
                    open_parens_.push_back(OpenParenLoc{tok.line, tok.column, semi, file_line_});
                    return tok;
                }
                // Issue #4129: #\ character literals — named forms (#\space,
                // #\newline, #\tab, ...), single-character forms (#\a, #\0,
                // #\-), and optional hex #\xHH. A malformed literal (a bare
                // hash + backslash at EOF, or an unknown long name) returns
                // a TokenKind::Error whose text starts with "#\\" so the
                // parser records a parse error instead of silently
                // swallowing the token as a closing ')'.
                if (next == '\\')
                    return read_character();
            }
            return make_tok(TokenKind::Error, source_.substr(pos_++, 1));
    }
}
Token Lexer::read_string() {
    // #5235: the token text is the DECODED value; the column advance must be
    // the raw source span (quotes + escapes), or every later token on the
    // line is short by at least the two quotes.
    const std::size_t start = pos_;
    pos_++; // skip opening "
    string_buf_.clear();
    while (pos_ < source_.size() && source_[pos_] != '"') {
        if (source_[pos_] == '\\' && pos_ + 1 < source_.size()) {
            char next = source_[pos_ + 1];
            // Issue #1502: \xHH / \xH — C-style byte escape (1-2 hex digits)
            if (next == 'x' && pos_ + 2 < source_.size()) {
                auto hex_val = [](char c) -> int {
                    if (c >= '0' && c <= '9')
                        return c - '0';
                    if (c >= 'a' && c <= 'f')
                        return 10 + (c - 'a');
                    if (c >= 'A' && c <= 'F')
                        return 10 + (c - 'A');
                    return -1;
                };
                int v1 = hex_val(source_[pos_ + 2]);
                if (v1 >= 0) {
                    int byte_val = v1;
                    pos_ += 3; // past \xH
                    if (pos_ < source_.size()) {
                        int v2 = hex_val(source_[pos_]);
                        if (v2 >= 0) {
                            byte_val = (v1 << 4) | v2;
                            ++pos_;
                        }
                    }
                    string_buf_ += static_cast<char>(byte_val & 0xff);
                    continue;
                }
                // Fall through: \x not followed by hex → legacy (keep 'x')
            }
            switch (next) {
                case 'n':
                    string_buf_ += '\n';
                    break;
                case 't':
                    string_buf_ += '\t';
                    break;
                case 'r':
                    string_buf_ += '\r';
                    break;
                case '"':
                    string_buf_ += '"';
                    break;
                case '\\':
                    string_buf_ += '\\';
                    break;
                // Issue #964: \0 → NUL (not literal '0')
                case '0':
                    string_buf_ += '\0';
                    break;
                default:
                    // Unknown escape: keep the escaped char (legacy)
                    string_buf_ += next;
                    break;
            }
            pos_ += 2;
        } else {
            string_buf_ += source_[pos_];
            pos_++;
        }
    }
    if (pos_ >= source_.size()) {
        // #5239: EOF inside a string is an unterminated string, not an
        // unclosed list that happens to start at this position.
        return Token{TokenKind::Error, "unterminated string literal", line_, col_};
    }
    pos_++; // skip closing "
    Token r{TokenKind::String, string_buf_, line_, col_};
    col_ += static_cast<std::uint32_t>(pos_ - start);
    return r;
}

Token Lexer::read_number() {
    std::size_t s = pos_;
    if (source_[pos_] == '-')
        pos_++;
    while (pos_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[pos_])))
        pos_++;
    bool is_float = false;
    // Decimal point followed by digit: 3.14
    if (pos_ < source_.size() && source_[pos_] == '.' && pos_ + 1 < source_.size() &&
        std::isdigit(static_cast<unsigned char>(source_[pos_ + 1]))) {
        pos_++; // consume '.'
        while (pos_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[pos_])))
            pos_++;
        is_float = true;
    } else if (pos_ < source_.size() && source_[pos_] == '.' && pos_ > s &&
               std::isdigit(static_cast<unsigned char>(source_[pos_ - 1]))) {
        // Issue #4498: 1. is a float literal when the dot ends the number
        // (followed by a delimiter), not the dotted-pair dot of (1 . 2).
        const std::size_t after = pos_ + 1;
        const bool delim = after >= source_.size() ||
                           std::isspace(static_cast<unsigned char>(source_[after])) ||
                           source_[after] == '(' || source_[after] == ')' ||
                           source_[after] == ';' || source_[after] == '"';
        if (delim) {
            pos_++;
            is_float = true;
        }
    }
    // Issue #4498: 1/2 is an exact rational in R7RS; Aura has none. Do not
    // split it into 1 and the symbol /2 — return one Error token.
    if (!is_float && pos_ + 1 < source_.size() && source_[pos_] == '/' &&
        std::isdigit(static_cast<unsigned char>(source_[pos_ + 1]))) {
        pos_++;
        while (pos_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[pos_])))
            pos_++;
        return make_tok(TokenKind::Error, source_.substr(s, pos_ - s));
    }
    // Issue #2941: scientific notation — [eE][+-]?digits
    // e.g. 1e-9, 1.0e-3, 2.5E+2, -1e2. If 'e' is not followed by a valid
    // exponent, leave 'e' for the next token (identifier).
    if (pos_ < source_.size() && (source_[pos_] == 'e' || source_[pos_] == 'E')) {
        const std::size_t exp_mark = pos_;
        pos_++; // consume e/E
        if (pos_ < source_.size() && (source_[pos_] == '+' || source_[pos_] == '-'))
            pos_++;
        if (pos_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[pos_]))) {
            while (pos_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[pos_])))
                pos_++;
            is_float = true;
        } else {
            pos_ = exp_mark; // not a valid exponent — leave e/E for identifier
        }
    }
    return make_tok(is_float ? TokenKind::Float : TokenKind::Integer, source_.substr(s, pos_ - s));
}

// Issue #4129: Scheme-style character literals.
//   named:   #\space #\newline #\tab #\nul #\null #\alarm #\backspace
//            #\linefeed #\vtab #\page #\return #\escape #\altmode
//            #\delete #\rubout (case-insensitive; R7RS set + aliases)
//   single:  #\a #\0 #\- #\( #\  — one non-alphabetic or lone character
//   hex:     #\x41 / #\X41 (optionally; 'x' + >=1 hex digit)
// The token text carries the DECIMAL CODE POINT: characters ride the same
// "chars are integers" model the char primitives already use (char?,
// char->integer, char=? are int-based; string-ref yields int code points).
// No second character value model is introduced. Malformed literals return
// a TokenKind::Error whose text starts with "#\\" — the parser records a
// deferred parse error from that shape so the literal is never silently
// consumed as a closing ')'.
Token Lexer::read_character() {
    const std::size_t start = pos_;
    pos_ += 2; // consume the '#' and the backslash
    if (pos_ >= source_.size())
        return make_tok(TokenKind::Error, "#\\"); // bare #\ at EOF — malformed
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F')
            return 10 + (c - 'A');
        return -1;
    };
    char c = source_[pos_];
    // Hex form: #\xHH... — 'x'/'X' followed by at least one hex digit.
    if ((c == 'x' || c == 'X') && pos_ + 1 < source_.size() && hex_val(source_[pos_ + 1]) >= 0) {
        ++pos_;
        int v = 0;
        std::size_t digits = 0;
        while (pos_ < source_.size() && digits < 6) {
            int h = hex_val(source_[pos_]);
            if (h < 0)
                break;
            v = (v << 4) | h;
            ++pos_;
            ++digits;
        }
        string_buf_ = std::to_string(v);
        Token ctok{TokenKind::Character, string_buf_, line_, col_};
        col_ += static_cast<std::uint32_t>(pos_ - start);
        return ctok;
    }
    // Single-character form for non-alphabetic characters: #\0 #\- #\( #\ ...
    if (!std::isalpha(static_cast<unsigned char>(c))) {
        ++pos_;
        string_buf_ = std::to_string(static_cast<unsigned char>(c));
        Token ctok{TokenKind::Character, string_buf_, line_, col_};
        col_ += static_cast<std::uint32_t>(pos_ - start);
        return ctok;
    }
    // Alphabetic start: read the full name run, then named-form lookup.
    const std::size_t ns = pos_;
    while (pos_ < source_.size() &&
           (std::isalnum(static_cast<unsigned char>(source_[pos_])) || source_[pos_] == '-'))
        ++pos_;
    std::string_view name = source_.substr(ns, pos_ - ns);
    if (name.size() == 1) {
        // Lone letter: #\a #\b ...
        string_buf_ = std::to_string(static_cast<unsigned char>(name[0]));
        Token ctok{TokenKind::Character, string_buf_, line_, col_};
        col_ += static_cast<std::uint32_t>(pos_ - start);
        return ctok;
    }
    // Named form lookup (case-insensitive).
    std::string lower(name);
    for (auto& ch : lower)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    int cp = -1;
    if (lower == "nul" || lower == "null")
        cp = 0;
    else if (lower == "alarm")
        cp = 7;
    else if (lower == "backspace")
        cp = 8;
    else if (lower == "tab")
        cp = 9;
    else if (lower == "linefeed" || lower == "newline")
        cp = 10;
    else if (lower == "vtab")
        cp = 11;
    else if (lower == "page")
        cp = 12;
    else if (lower == "return")
        cp = 13;
    else if (lower == "escape" || lower == "altmode")
        cp = ::aura::scale::kTwentySeven;
    else if (lower == "space")
        cp = ::aura::scale::kBits32;
    else if (lower == "delete" || lower == "rubout")
        cp = ::aura::scale::kOneTwentySeven;
    if (cp < 0)
        return make_tok(TokenKind::Error, source_.substr(start, pos_ - start)); // unknown name
    string_buf_ = std::to_string(cp);
    Token ctok{TokenKind::Character, string_buf_, line_, col_};
    col_ += static_cast<std::uint32_t>(pos_ - start);
    return ctok;
}
// Issue #4805: `|text|` reads as the symbol whose name is `text` (R7RS 2.1).
// \| and \\ escape, \n \t \r as in strings, and `||` is the empty symbol.
// An unterminated `|` is a lexer error instead of silently eating the file.
Token Lexer::read_pipe_symbol() {
    std::size_t start = pos_;
    pos_++; // opening |
    string_buf_.clear();
    while (pos_ < source_.size() && source_[pos_] != '|') {
        char ch = source_[pos_];
        if (ch == '\\' && pos_ + 1 < source_.size()) {
            char next = source_[pos_ + 1];
            string_buf_ += next == 'n' ? '\n' : next == 't' ? '\t' : next == 'r' ? '\r' : next;
            pos_ += 2;
        } else {
            string_buf_ += ch;
            pos_++;
        }
    }
    if (pos_ >= source_.size())
        return make_tok(TokenKind::Error, source_.substr(start, pos_ - start));
    pos_++; // closing |
    // #5235: advance by the raw |...| span (bars + escapes), not the decoded.
    Token tok{TokenKind::Identifier, string_buf_, line_, col_};
    col_ += static_cast<std::uint32_t>(pos_ - start);
    tok.quoted = true; // Issue #4806
    return tok;
}
Token Lexer::read_identifier() {
    std::size_t s = pos_;
    while (pos_ < source_.size()) {
        char c = source_[pos_];
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '+' || c == '*' ||
            c == '-' || c == '/' || c == '=' || c == '<' || c == '>' || c == '!' || c == '?' ||
            c == ':' || c == '&' || c == '%')
            pos_++;
        else
            break;
    }
    return make_tok(TokenKind::Identifier, source_.substr(s, pos_ - s));
}
void Lexer::skip_ws() {
    while (pos_ < source_.size()) {
        char c = source_[pos_];
        if (c == ' ' || c == '\t') {
            pos_++;
            col_++;
        } else if (c == '\n') {
            pos_++;
            bump_line();
        } else if (c == ';') {
            while (pos_ < source_.size() && source_[pos_] != '\n')
                pos_++;
        } else if (c == '#' && pos_ + 1 < source_.size() && source_[pos_ + 1] == '|') {
            // Issue #4875: R7RS block comment. Skip to the closing |#; a file
            // that ends first becomes a parse error instead of swallowing
            // the rest of the program silently.
            const std::uint32_t comment_line = line_;
            const std::uint32_t comment_col = col_;
            pos_ += 2;
            col_ += 2;
            // R7RS 2.2: block comments nest; #| x #| y |# z |# is one comment.
            int nest = 1;
            bool closed = false;
            while (pos_ < source_.size()) {
                if (source_[pos_] == '#' && pos_ + 1 < source_.size() && source_[pos_ + 1] == '|') {
                    pos_ += 2;
                    col_ += 2;
                    ++nest;
                    continue;
                }
                if (source_[pos_] == '|' && pos_ + 1 < source_.size() && source_[pos_ + 1] == '#') {
                    pos_ += 2;
                    col_ += 2;
                    if (--nest == 0) {
                        closed = true;
                        break;
                    }
                    continue;
                }
                if (source_[pos_] == '\n') {
                    pos_++;
                    bump_line();
                } else {
                    pos_++;
                    col_++;
                }
            }
            if (!closed) {
                unterminated_block_comment_ = true;
                unterminated_block_comment_line_ = comment_line;
                unterminated_block_comment_column_ = comment_col;
            }
        } else
            break;
    }
}
Token Lexer::peek() {
    if (!peeked_) {
        peeked_ = true;
        peek_token_ = advance();
    }
    return peek_token_;
}
Token Lexer::consume() {
    if (peeked_) {
        peeked_ = false;
        auto t = peek_token_;
        peek_token_ = {};
        return t;
    }
    return advance();
}
std::optional<OpenParenLoc> Lexer::innermost_open_paren() const {
    if (open_parens_.empty())
        return std::nullopt;
    return open_parens_.back();
}
Token Lexer::make_tok(TokenKind k, std::string_view t) {
    Token r{k, t, line_, col_};
    col_ += static_cast<std::uint32_t>(t.size());
    return r;
}

} // namespace aura::parser
