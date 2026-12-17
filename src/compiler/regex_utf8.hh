// Issue #5892: regex-find / regex-match? / regex-replace / regex-split
// count Unicode code points, the same unit string-length, string-ref,
// string-index, and substring use. A well-formed scalar is one unit. An
// ill-formed byte is one unit, so a match never splits a later sequence
// and the returned slice is the original bytes.
//
// ASCII text stays on std::regex in the primitive. This path runs only
// when the pattern or the subject holds a non-ASCII byte. wchar_t is the
// engine's code unit (32-bit on the hosts Aura builds). The classic locale
// keeps \d \s \w on the ASCII classes; `.`, `{n,m}`, and bracket ranges
// count code points. Subject text is copied back out of the original
// UTF-8 by those code-point offsets, not re-encoded, so the slice lines
// up with string-index.
#pragma once

#include "regex_cache.hh"
#include "utf8_scalar.hh"

#include <iterator>
#include <locale>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace aura::compiler {

// Pattern then subject, matching the primitive argument order.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)

[[nodiscard]] inline bool regex_text_is_ascii(std::string_view text) noexcept {
    for (const char byte : text) {
        if (static_cast<unsigned char>(byte) >= 0x80u)
            return false;
    }
    return true;
}

[[nodiscard]] inline std::wstring regex_utf8_codepoints(std::string_view text) {
    static_assert(sizeof(wchar_t) >= 4, "code-point regex needs a 32-bit wchar_t");
    std::wstring out;
    out.reserve(text.size());
    std::size_t index = 0;
    Utf8Unit unit;
    while (utf8_unit_at(text, index, unit)) {
        out.push_back(static_cast<wchar_t>(unit.cp));
        index += unit.nbytes;
    }
    return out;
}

inline void regex_append_cp_slice(std::string& out, std::string_view utf8, std::size_t begin_cp,
                                  std::size_t end_cp) {
    if (end_cp <= begin_cp)
        return;
    const auto begin_byte = utf8_byte_offset(utf8, begin_cp);
    const auto end_byte = utf8_byte_offset(utf8, end_cp);
    if (end_byte <= begin_byte)
        return;
    out.append(utf8.substr(begin_byte, end_byte - begin_byte));
}

[[nodiscard]] inline std::size_t regex_cp_distance(std::wstring::const_iterator begin,
                                                   std::wstring::const_iterator pos) {
    return static_cast<std::size_t>(std::distance(begin, pos));
}

[[nodiscard]] inline std::wregex regex_compile_codepoints(const std::wstring& pattern) {
    // Classic locale: \d \s \w stay the ASCII sets. Bracket ranges compare
    // code points because the collate flag is off.
    std::wregex compiled;
    compiled.imbue(std::locale::classic());
    compiled.assign(pattern, std::regex_constants::ECMAScript);
    return compiled;
}

[[nodiscard]] inline std::shared_ptr<const std::wregex>
regex_compile_codepoints_cached(std::string_view pattern) {
    return regex_wide_cache().get(std::string(pattern), [pattern]() {
        const auto wide = regex_utf8_codepoints(pattern);
        std::wregex compiled;
        compiled.imbue(std::locale::classic());
        compiled.assign(wide, std::regex_constants::ECMAScript);
        return compiled;
    });
}

inline void regex_append_group(std::string& out, std::string_view utf8, const std::wsmatch& match,
                               std::size_t index) {
    if (index >= match.size() || !match[index].matched)
        return;
    const auto begin = static_cast<std::size_t>(match.position(index));
    const auto length = static_cast<std::size_t>(match.length(index));
    regex_append_cp_slice(out, utf8, begin, begin + length);
}

// ECMAScript replacement, the same rules std::regex_replace uses: $$ $&
// $` $' and up to two digits. $` / $' follow this match's prefix and
// suffix, which for a global replace is the gap since the previous match.
inline void regex_append_expansion(std::string& out, std::string_view utf8, const std::wstring& cps,
                                   std::string_view replacement, const std::wsmatch& match) {
    const auto begin = cps.cbegin();
    std::size_t index = 0;
    while (index < replacement.size()) {
        const auto dollar = replacement.find('$', index);
        if (dollar == std::string_view::npos) {
            out.append(replacement.substr(index));
            return;
        }
        out.append(replacement.substr(index, dollar - index));
        if (dollar + 1 >= replacement.size()) {
            out.push_back('$');
            return;
        }
        const char next = replacement[dollar + 1];
        if (next == '$') {
            out.push_back('$');
            index = dollar + 2;
        } else if (next == '&') {
            regex_append_group(out, utf8, match, 0);
            index = dollar + 2;
        } else if (next == '`') {
            if (match.prefix().matched) {
                regex_append_cp_slice(out, utf8, regex_cp_distance(begin, match.prefix().first),
                                      regex_cp_distance(begin, match.prefix().second));
            }
            index = dollar + 2;
        } else if (next == '\'') {
            if (match.suffix().matched) {
                regex_append_cp_slice(out, utf8, regex_cp_distance(begin, match.suffix().first),
                                      regex_cp_distance(begin, match.suffix().second));
            }
            index = dollar + 2;
        } else if (next >= '0' && next <= '9') {
            int num = static_cast<int>(next - '0');
            index = dollar + 2;
            if (index < replacement.size()) {
                const char second = replacement[index];
                if (second >= '0' && second <= '9') {
                    num = num * 10 + static_cast<int>(second - '0');
                    ++index;
                }
            }
            regex_append_group(out, utf8, match, static_cast<std::size_t>(num));
        } else {
            out.push_back('$');
            index = dollar + 1;
        }
    }
}

[[nodiscard]] inline bool regex_search_codepoints(std::string_view pattern,
                                                  std::string_view subject) {
    const auto compiled = regex_compile_codepoints_cached(pattern);
    return std::regex_search(regex_utf8_codepoints(subject), *compiled);
}

struct RegexFindOut {
    bool found = false;
    std::string match;
};

[[nodiscard]] inline RegexFindOut regex_find_codepoints(std::string_view pattern,
                                                        std::string_view subject) {
    const auto cps = regex_utf8_codepoints(subject);
    const auto compiled = regex_compile_codepoints_cached(pattern);
    std::wsmatch match;
    RegexFindOut out;
    if (!std::regex_search(cps, match, *compiled))
        return out;
    out.found = true;
    const auto begin = static_cast<std::size_t>(match.position());
    const auto length = static_cast<std::size_t>(match.length());
    regex_append_cp_slice(out.match, subject, begin, begin + length);
    return out;
}

[[nodiscard]] inline std::string regex_replace_codepoints(std::string_view pattern,
                                                          std::string_view subject,
                                                          std::string_view replacement) {
    const auto cps = regex_utf8_codepoints(subject);
    const auto compiled = regex_compile_codepoints_cached(pattern);
    using Iter = std::wstring::const_iterator;
    std::regex_iterator<Iter> cursor(cps.cbegin(), cps.cend(), *compiled);
    const auto end = std::regex_iterator<Iter>{};
    if (cursor == end)
        return std::string(subject);
    std::string out;
    out.reserve(subject.size() + replacement.size());
    std::size_t tail = 0;
    for (; cursor != end; ++cursor) {
        regex_append_cp_slice(out, subject, regex_cp_distance(cps.cbegin(), cursor->prefix().first),
                              regex_cp_distance(cps.cbegin(), cursor->prefix().second));
        regex_append_expansion(out, subject, cps, replacement, *cursor);
        tail = regex_cp_distance(cps.cbegin(), cursor->suffix().first);
    }
    regex_append_cp_slice(out, subject, tail, cps.size());
    return out;
}

[[nodiscard]] inline std::vector<std::string> regex_split_codepoints(std::string_view pattern,
                                                                     std::string_view subject) {
    const auto cps = regex_utf8_codepoints(subject);
    const auto compiled = regex_compile_codepoints_cached(pattern);
    using Iter = std::wstring::const_iterator;
    std::regex_token_iterator<Iter> cursor(cps.cbegin(), cps.cend(), *compiled, -1);
    const auto end = std::regex_token_iterator<Iter>{};
    std::vector<std::string> parts;
    for (; cursor != end; ++cursor) {
        std::string piece;
        regex_append_cp_slice(piece, subject, regex_cp_distance(cps.cbegin(), cursor->first),
                              regex_cp_distance(cps.cbegin(), cursor->second));
        parts.push_back(std::move(piece));
    }
    return parts;
}

// NOLINTEND(bugprone-easily-swappable-parameters)

} // namespace aura::compiler
