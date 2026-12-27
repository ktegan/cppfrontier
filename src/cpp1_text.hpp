#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digits.hpp"

namespace cppfrontier::detail {

inline constexpr auto identifier_characters =
    std::string_view{"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_"};

inline auto is_identifier_continue(char value) -> bool {
    return std::isalnum(static_cast<unsigned char>(value)) || value == '_';
}

// The last part of a qualified name, `none` of `Opt<int>::none`.
inline auto simple_name(std::string_view qualified) -> std::string_view {
    const auto at = qualified.rfind("::");
    return at == std::string_view::npos ? qualified : qualified.substr(at + 2);
}

// The first part of a qualified name, `std` of `::std::string`.
inline auto first_name(std::string_view qualified) -> std::string_view {
    if (qualified.starts_with("::")) qualified.remove_prefix(2);
    return qualified.substr(0, qualified.find("::"));
}

// What qualifies a qualified name, `a::b` of `a::b::c`; empty for a name alone.
inline auto qualifier_name(std::string_view qualified) -> std::string_view {
    const auto at = qualified.rfind("::");
    return at == std::string_view::npos ? std::string_view{} : qualified.substr(0, at);
}

// Whether a `not` followed by `rest` is the operator `!`: whitespace, a
// comment or `(` follows it.
inline auto is_not_operator(std::string_view rest) -> bool {
    return !rest.empty() && (std::isspace(static_cast<unsigned char>(rest[0])) != 0 || rest[0] == '(' ||
                             rest.starts_with("//") || rest.starts_with("/*"));
}

// The optimal string alignment distance of `left` and `right`: the edits
// that turn one into the other, where a swap of neighbors is one.
inline auto edit_distance(std::string_view left, std::string_view right) -> std::size_t {
    auto rows = std::vector<std::vector<std::size_t>>(
        left.size() + 1, std::vector<std::size_t>(right.size() + 1));
    for (auto i = std::size_t{0}; i <= left.size(); ++i) rows[i][0] = i;
    for (auto j = std::size_t{0}; j <= right.size(); ++j) rows[0][j] = j;
    for (auto i = std::size_t{1}; i <= left.size(); ++i) {
        for (auto j = std::size_t{1}; j <= right.size(); ++j) {
            const auto cost = left[i - 1] == right[j - 1] ? 0u : 1u;
            rows[i][j] = std::min({rows[i - 1][j] + 1, rows[i][j - 1] + 1,
                                   rows[i - 1][j - 1] + cost});
            if (i > 1 && j > 1 && left[i - 1] == right[j - 2] && left[i - 2] == right[j - 1]) {
                rows[i][j] = std::min(rows[i][j], rows[i - 2][j - 2] + 1);
            }
        }
    }
    return rows[left.size()][right.size()];
}

// Whether `text` contains `word` as a whole identifier.
inline auto names_word(std::string_view text, std::string_view word) -> bool {
    for (auto found = text.find(word); found != std::string_view::npos;
         found = text.find(word, found + 1)) {
        const auto end = found + word.size();
        if ((found == 0 || !is_identifier_continue(text[found - 1])) &&
            (end == text.size() || !is_identifier_continue(text[end]))) {
            return true;
        }
    }
    return false;
}

// Calls `function` with each identifier in `text`; a word that begins with a
// digit is part of a number.
template <class Function>
auto for_each_word(std::string_view text, const Function& function) -> void {
    for (auto position = std::size_t{0}; position < text.size();) {
        auto end = position;
        while (end < text.size() && is_identifier_continue(text[end])) ++end;
        if (end == position) ++end;
        else if (!std::isdigit(static_cast<unsigned char>(text[position]))) {
            function(text.substr(position, end - position));
        }
        position = end;
    }
}

// The symbols of the operator functions, each before those that begin it.
inline constexpr auto operator_symbols = std::array<std::string_view, 39>{
    "<=>", "<<=", ">>=", "->*", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=",
    "&&", "||", "+=", "-=", "*=", "/=", "%=", "^=", "&=", "|=", "+", "-", "*", "/",
    "%", "^", "&", "|", "~", "!", "<", ">", ",", "=", "(", "["};

// Calls `function` with each operator function name in `text` that a free
// function may declare, such as `operator+` for `operator +` and
// `operator""_km` for `operator "" _km`.
template <class Function>
auto for_each_operator_name(std::string_view text, const Function& function) -> void {
    const auto& symbols = operator_symbols;
    constexpr auto word = std::string_view{"operator"};
    for (auto found = text.find(word); found != std::string_view::npos;
         found = text.find(word, found + 1)) {
        if (found != 0 && is_identifier_continue(text[found - 1])) continue;
        const auto rest = text.substr(std::min(text.find_first_not_of(" \t", found + word.size()),
                                               text.size()));
        if (rest.starts_with("\"\"")) {
            const auto suffix =
                rest.substr(std::min(rest.find_first_not_of(" \t", 2), rest.size()));
            auto end = std::size_t{0};
            while (end < suffix.size() && is_identifier_continue(suffix[end])) ++end;
            if (end != 0) function(std::string{word} + "\"\"" + std::string{suffix.substr(0, end)});
            continue;
        }
        const auto symbol = std::ranges::find_if(symbols, [&](std::string_view value) {
            return rest.starts_with(value);
        });
        // Only a member declares `operator=`, `operator->`, `operator()` or `operator[]`.
        if (symbol != symbols.end() && *symbol != "=" && *symbol != "->" && *symbol != "(" &&
            *symbol != "[") {
            function(std::string{word} + std::string{*symbol});
        }
    }
}

// Calls `function` with the name of each free operator function that an
// operator token of `text`, a code line with blanked comments and literals,
// may call: `operator+` for `+`, also `operator==` for `!=` and
// `operator<=>` for a relation.
template <class Function>
auto for_each_operator_use(std::string_view text, const Function& function) -> void {
    for (auto position = std::size_t{0}; position < text.size();) {
        const auto symbol = std::ranges::find_if(operator_symbols, [&](std::string_view value) {
            return text.substr(position).starts_with(value);
        });
        if (symbol == operator_symbols.end()) {
            ++position;
            continue;
        }
        position += symbol->size();
        if (*symbol == "=" || *symbol == "->" || *symbol == "(" || *symbol == "[") continue;
        function(std::string{"operator"} + std::string{*symbol});
        if (*symbol == "!=") function(std::string{"operator=="});
        if (*symbol == "<" || *symbol == ">" || *symbol == "<=" || *symbol == ">=") {
            function(std::string{"operator<=>"});
        }
    }
}

// Whether the text at `position`, after a number's `.`, is a fraction and an
// exponent with digits: `e5` and `e-5` in a decimal literal, `p3` and `ap3` in
// a hexadecimal one.
inline auto is_fraction_and_exponent(std::string_view text, std::size_t position,
                                     bool hexadecimal) -> bool {
    if (hexadecimal) {
        while (position < text.size() &&
               (std::isxdigit(static_cast<unsigned char>(text[position])) != 0 ||
                text[position] == '\'')) {
            ++position;
        }
    }
    if (position >= text.size() ||
        std::string_view{hexadecimal ? "pP" : "eE"}.find(text[position]) == std::string_view::npos) {
        return false;
    }
    ++position;
    if (position < text.size() && (text[position] == '+' || text[position] == '-')) ++position;
    return position < text.size() && std::isdigit(static_cast<unsigned char>(text[position])) != 0;
}

// End of the pp-number starting at `position`. `..` is excluded because it
// begins a Cpp2 range operator, and `.` before an identifier or `::` because
// `0.f()` and `0.::f()` are UFCS calls, unless a fraction and exponent follow,
// as in `1.e5` and `0x1.ap3`. A sign follows only an exponent, which is `e` in
// a decimal literal and `p` in a hexadecimal one, so `0x1e+2` is `0x1e + 2`.
inline auto pp_number_end(std::string_view text, std::size_t position) -> std::size_t {
    const auto hexadecimal = text.substr(position, 2) == "0x" || text.substr(position, 2) == "0X";
    const auto start = position;
    ++position;
    while (position < text.size()) {
        const auto value = text[position];
        const auto next = position + 1 < text.size() ? text[position + 1] : '\0';
        if ((hexadecimal ? value == 'p' || value == 'P' : value == 'e' || value == 'E') &&
            (next == '+' || next == '-')) {
            position += 2;
        }
        else if (is_identifier_continue(value)) {
            ++position;
        }
        else if (value == '\'' && is_identifier_continue(next)) {
            position += 2;
        }
        // `0x.8p0` and `0x.ap0`: a `.` right after `0x` begins a hexadecimal
        // fraction, since `0x` alone is no number.
        else if (value == '.' && ((hexadecimal && position == start + 2) ||
                                  is_fraction_and_exponent(text, position + 1, hexadecimal) ||
                                  (next != '.' && next != '_' &&
                                   !std::isalpha(static_cast<unsigned char>(next)) &&
                                   text.substr(position + 1, 2) != "::"))) {
            ++position;
        }
        else {
            break;
        }
    }
    return position;
}

// The Cpp1 spelling of the Cpp2 number `text`: `010` for the octal `0o10`.
inline auto cpp1_number(std::string_view text) -> std::string {
    if (text.starts_with("0o") || text.starts_with("0O")) return "0" + std::string{text.substr(2)};
    return std::string{text};
}

// The suffix of the integer literal `text`, in any base: empty, or `u` with an
// optional `l`, `ll` or `z`, in either order. Nullopt for any other number,
// such as a floating or a user-defined literal.
inline auto integer_literal_suffix(std::string_view text) -> std::optional<std::string_view> {
    if (text.empty() || !std::isdigit(static_cast<unsigned char>(text.front()))) return std::nullopt;
    auto digits = std::string_view{"0123456789'"};
    auto start = std::size_t{0};
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        digits = "0123456789abcdefABCDEF'";
        start = 2;
    }
    else if (text.size() > 2 && text[0] == '0' && (text[1] == 'b' || text[1] == 'B')) {
        digits = "01'";
        start = 2;
    }
    const auto suffix = text.substr(std::min(text.find_first_not_of(digits, start), text.size()));
    auto rest = suffix;
    const auto take_unsigned = [&] {
        if (!rest.empty() && (rest.front() == 'u' || rest.front() == 'U')) rest.remove_prefix(1);
    };
    take_unsigned();
    const auto unsigned_first = rest.size() != suffix.size();
    if (rest.starts_with("ll") || rest.starts_with("LL")) rest.remove_prefix(2);
    else if (!rest.empty() && std::string_view{"lLzZ"}.find(rest.front()) != std::string_view::npos) {
        rest.remove_prefix(1);
    }
    if (!unsigned_first) take_unsigned();
    if (!rest.empty()) return std::nullopt;
    return suffix;
}

// The value of the integer literal `text`; nullopt for another number or a
// value wider than 64 bits.
inline auto integer_literal_value(std::string_view text) -> std::optional<std::uint64_t> {
    const auto suffix = integer_literal_suffix(text);
    if (!suffix) return std::nullopt;
    const auto prefixed = text.size() > 1 && text[0] == '0' &&
        std::string_view{"xXbB"}.find(text[1]) != std::string_view::npos;
    const auto base = static_cast<unsigned>(text[0] != '0' ? decimal_base : !prefixed ? octal_base
        : text[1] == 'x' || text[1] == 'X' ? hexadecimal_base : binary_base);
    auto value = std::uint64_t{0};
    const auto digits = text.substr(0, text.size() - suffix->size()).substr(prefixed ? 2 : 0);
    for (const auto digit : digits) {
        if (digit == '\'') continue;
        const auto next = static_cast<unsigned>(hex_digit_value(digit));
        if (value > (UINT64_MAX - next) / base) return std::nullopt;
        value = value * base + next;
    }
    return value;
}

// Whether a literal is a floating-point one, such as `2.0`, `1e2` or `0x1p3`.
inline auto is_floating_literal(std::string_view text) -> bool {
    if (text.empty() || (std::isdigit(static_cast<unsigned char>(text[0])) == 0 && text[0] != '.')) {
        return false;
    }
    const auto hex = text.starts_with("0x") || text.starts_with("0X");
    const auto exponent = std::string_view{hex ? "pP" : "eE"};
    for (const auto c : text.substr(hex ? 2 : 0)) {
        if (c == '.' || exponent.find(c) != std::string_view::npos) return true;
        // A suffix.
        if (std::isxdigit(static_cast<unsigned char>(c)) == 0 && c != '\'') return false;
    }
    return false;
}

// The number of significant bits of the integer literal `text`'s value;
// nullopt for another number or a value wider than 64 bits.
inline auto integer_literal_bits(std::string_view text) -> std::optional<int> {
    const auto value = integer_literal_value(text);
    if (!value) return std::nullopt;
    return static_cast<int>(std::bit_width(*value));
}

inline constexpr auto int_bits = 32;
inline constexpr auto long_long_bits = 64;
inline constexpr auto int_value_bits = int_bits - 1;
inline constexpr auto long_long_value_bits = long_long_bits - 1;

// Whether the integer literal `text` has a signed type, for a 32-bit `int`
// and a 64-bit `long long`: one with a `u` suffix is unsigned, and a decimal
// one without is signed; a hexadecimal, octal or binary one has the first type
// of int, unsigned int, long, unsigned long, long long and unsigned long long
// that its suffix allows and that holds its value. Nullopt for another number,
// or when the type depends on the size of `long` or `std::size_t`.
inline auto integer_literal_signedness(std::string_view text) -> std::optional<bool> {
    const auto suffix = integer_literal_suffix(text);
    const auto bits = integer_literal_bits(text);
    if (!suffix || !bits) return std::nullopt;
    if (suffix->find_first_of("uU") != std::string_view::npos) return false;
    if (text.front() != '0' || *bits <= int_value_bits) return true;
    const auto& kind = *suffix;
    if (kind == "z" || kind == "Z" || (*bits <= int_bits && (kind == "l" || kind == "L"))) {
        return std::nullopt;
    }
    if (*bits <= int_bits) return !kind.empty();
    return *bits <= long_long_value_bits;
}

// The Cpp1 type of the integer literal `text` when it is `int` or `unsigned
// int`, as `0`, `0x7FFF'FFFF`, `0xFFFF'FFFF` and `5u`; empty otherwise.
inline auto integer_literal_type(std::string_view text) -> std::string_view {
    const auto suffix = integer_literal_suffix(text);
    const auto bits = integer_literal_bits(text);
    if (!suffix || !bits || *bits > int_bits || (!suffix->empty() && *suffix != "u" && *suffix != "U")) {
        return {};
    }
    if (suffix->empty() && *bits <= int_value_bits) return "int";
    return !suffix->empty() || text.front() == '0' ? "unsigned int" : "";
}

// Whether the number literal `text` has a user-defined suffix, as `10_km`
// or `1.5ms`, rather than an integer or floating one.
inline auto has_user_defined_suffix(std::string_view text) -> bool {
    if (integer_literal_suffix(text)) return false;
    const auto hex = text.starts_with("0x") || text.starts_with("0X");
    auto at = std::size_t{hex ? 2u : 0u};
    const auto digit = [&](char value) {
        const auto c = static_cast<unsigned char>(value);
        return value == '\'' || value == '.' || (hex ? std::isxdigit(c) : std::isdigit(c));
    };
    while (at < text.size() && digit(text[at])) ++at;
    if (at < text.size() &&
        std::string_view{hex ? "pP" : "eE"}.find(text[at]) != std::string_view::npos) {
        ++at;
        if (at < text.size() && (text[at] == '+' || text[at] == '-')) ++at;
        while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at]))) ++at;
    }
    constexpr auto floating = std::array<std::string_view, 15>{
        "", "f", "F", "l", "L", "f16", "f32", "f64", "f128", "F16", "F32", "F64", "F128",
        "bf16", "BF16"};
    return std::ranges::find(floating, text.substr(at)) == floating.end();
}

// Length of a string or character encoding prefix (`u8`, `u`, `U`, `L`) at
// `position`, or 0 when no literal follows.
inline auto encoding_prefix_size(std::string_view text, std::size_t position) -> std::size_t {
    if (position >= text.size() || (position > 0 && is_identifier_continue(text[position - 1]))) {
        return 0;
    }
    auto size = std::size_t{0};
    if (text.substr(position, 2) == "u8") size = 2;
    else if (text[position] == 'u' || text[position] == 'U' || text[position] == 'L') size = 1;
    else return 0;
    const auto rest = text.substr(position + size);
    return rest.starts_with('"') || rest.starts_with('\'') || rest.starts_with("R\"") ? size : 0;
}

// The `)d"` that ends the raw string whose `R` is at `position`, or empty when
// no `(` follows its delimiter on the line.
inline auto raw_string_terminator(std::string_view text, std::size_t position) -> std::string {
    const auto open = text.find_first_of("(\n", position + 2);
    if (open == std::string_view::npos || text[open] != '(') return {};
    auto result = std::string{")"};
    result += text.substr(position + 2, open - position - 2);
    result += '"';
    return result;
}

enum class lexeme_kind : std::uint8_t {
    none, line_comment, block_comment, string, raw_string, character, number,
};

struct lexeme final {
    lexeme_kind kind = lexeme_kind::none;
    // One past the lexeme; an unterminated literal or comment ends at the end
    // of `text`, or for a string or character literal, of its line.
    std::size_t end = 0;
    bool terminated = true;
};

// The comment, literal or pp-number ([lex.ppnumber]) that begins at `position`
// of `text`. A literal may have an encoding prefix, a raw string also `$` for
// interpolation. A pp-number begins with a digit that does not continue an
// identifier.
inline auto lexeme_at(std::string_view text, std::size_t position) -> lexeme {
    const auto rest = text.substr(position);
    if (rest.starts_with("//")) {
        return {lexeme_kind::line_comment, std::min(text.find('\n', position), text.size())};
    }
    if (rest.starts_with("/*")) {
        const auto end = text.find("*/", position + 2);
        if (end == std::string_view::npos) return {lexeme_kind::block_comment, text.size(), false};
        return {lexeme_kind::block_comment, end + 2};
    }
    const auto follows_word = position > 0 && is_identifier_continue(text[position - 1]);
    if (rest.empty()) return {};
    if (std::isdigit(static_cast<unsigned char>(rest.front()))) {
        return follows_word ? lexeme{} : lexeme{lexeme_kind::number, pp_number_end(text, position)};
    }
    const auto dollar = rest.starts_with('$');
    const auto literal = position + dollar + encoding_prefix_size(text, position + dollar);
    if (text.substr(literal, 2) == "R\"" && (literal != position || !follows_word)) {
        const auto terminator = raw_string_terminator(text, literal);
        const auto end = terminator.empty() ? std::string_view::npos : text.find(terminator, literal);
        if (end == std::string_view::npos) return {lexeme_kind::raw_string, text.size(), false};
        return {lexeme_kind::raw_string, end + terminator.size()};
    }
    if (dollar || literal >= text.size()) return {};
    const auto quote = text[literal];
    if (quote != '"' && quote != '\'') return {};
    const auto kind = quote == '"' ? lexeme_kind::string : lexeme_kind::character;
    // A literal ends with its line: Cpp2 has no line splices.
    for (auto at = literal + 1; at < text.size() && text[at] != '\n'; ++at) {
        if (text[at] == '\\' && at + 1 < text.size() && text[at + 1] != '\n') ++at;
        else if (text[at] == quote) return {kind, at + 1};
    }
    return {kind, std::min(text.find('\n', literal), text.size()), false};
}

// Scans source lines for code outside comments, carrying a block comment or
// raw string from one line to the next.
struct line_scanner final {
    bool in_block_comment = false;
    // The `)d"` that ends the raw string the scan is in, or empty.
    std::string raw_terminator;

    // Calls `code(begin, end, kind)` for each literal and pp-number of `line`,
    // and for each other character that is not whitespace, with kind none.
    template<class Code>
    auto scan(std::string_view line, Code code) -> void {
        auto position = std::size_t{0};
        const auto awaited = in_block_comment ? std::string{"*/"} : raw_terminator;
        if (!awaited.empty()) {
            const auto end = line.find(awaited);
            if (end == std::string_view::npos) return;
            position = end + awaited.size();
            in_block_comment = false;
            raw_terminator.clear();
        }
        while (position < line.size()) {
            if (std::isspace(static_cast<unsigned char>(line[position]))) {
                ++position;
                continue;
            }
            const auto found = lexeme_at(line, position);
            if (found.kind == lexeme_kind::line_comment) return;
            if (found.kind == lexeme_kind::block_comment) {
                in_block_comment = !found.terminated;
                position = found.end;
                continue;
            }
            if (found.kind == lexeme_kind::raw_string && !found.terminated) {
                raw_terminator = raw_string_terminator(line, line.find("R\"", position));
            }
            const auto end = found.kind == lexeme_kind::none ? position + 1 : found.end;
            code(position, end, found.kind);
            position = end;
        }
    }
};

// The interpolations `(expr)$` of the string literal token `literal`: an
// ordinary string or an interpolating raw string `$R"d(...)d"`.
struct string_interpolations final {
    // Offsets of the `(` and `)` of each interpolation, in order.
    std::vector<std::pair<std::size_t, std::size_t>> parts;
    // Offset of the first `)$` that closes no interpolation, or npos.
    std::size_t unmatched = std::string_view::npos;
};

// Calls `visit(character, offset, in_code)` for each character of the
// expression that the interpolation text [begin, end) of the string literal
// `text` spells, where `offset` is where its spelling begins and `in_code` is
// whether it is outside string and character literals, until `visit` returns
// true; returns that offset, or npos. In an ordinary string a backslash
// escapes the next character, except in a character literal, which is spelled
// as in Cpp1, as in `'\n'`; a raw string spells the expression as it is.
template<class Visit>
auto read_interpolation(std::string_view text, std::size_t begin, std::size_t end, bool raw,
                        Visit visit) -> std::size_t {
    enum class context : std::uint8_t { code, string, character, raw_string };
    auto in = context::code;
    // The previous character in a literal is a backslash that escapes this one.
    auto escaped = false;
    // The `)d"` that ends the raw string literal the expression is in, and
    // the characters of it read so far.
    auto terminator = std::string{};
    auto read = std::string{};
    // Whether the `"` spelled at `quote` begins a raw string literal, as `R`,
    // with an encoding prefix or `$`, before it does.
    const auto begins_raw = [&](std::size_t quote) {
        if (quote == begin || text[quote - 1] != 'R') return false;
        auto word = quote - 1;
        while (word > begin && is_identifier_continue(text[word - 1])) --word;
        const auto prefix = text.substr(word, quote - 1 - word);
        return prefix.empty() || prefix == "u8" || prefix == "u" || prefix == "U" || prefix == "L";
    };
    // Whether the `'` spelled at `quote` begins a character literal that closes
    // before `end`, rather than being a digit separator, as in `1'000`.
    const auto begins_character = [&](std::size_t quote, std::size_t after) {
        auto word = quote;
        while (word > begin && is_identifier_continue(text[word - 1])) --word;
        if (word != quote && encoding_prefix_size(text, word) != quote - word) return false;
        for (auto position = after; position < end; ++position) {
            if (text[position] == '\\') ++position;
            else if (text[position] == '\'') return true;
        }
        return false;
    };
    for (auto position = begin; position < end;) {
        const auto spelling = position;
        auto value = text[position++];
        const auto in_code = in == context::code;
        if (in != context::character && !raw && value == '\\' && position < end) {
            value = text[position++];
        }
        if (in == context::raw_string) {
            read += value;
            if (read.size() > terminator.size()) read.erase(0, 1);
            if (read == terminator) in = context::code;
        }
        else if (in == context::code) {
            const auto open = value == '"' ? text.find('(', position) : std::string_view::npos;
            if (open < end && begins_raw(spelling)) {
                in = context::raw_string;
                terminator = ")" + std::string{text.substr(position, open - position)} + "\"";
                read.clear();
            }
            else if (value == '"') in = context::string;
            else if (value == '\'' && begins_character(spelling, position)) in = context::character;
        }
        else if (escaped) {
            escaped = false;
        }
        else if (value == '\\') {
            escaped = true;
        }
        else if (value == (in == context::string ? '"' : '\'')) {
            in = context::code;
        }
        if (visit(value, spelling, in_code)) return spelling;
    }
    return std::string_view::npos;
}

// A `)` matching the `(` at `open` in [open, end) of `text`, outside
// literals, or npos.
inline auto interpolation_close(std::string_view text, std::size_t open, std::size_t end, bool raw)
    -> std::size_t {
    auto depth = std::size_t{0};
    return read_interpolation(text, open, end, raw, [&](char value, std::size_t, bool in_code) {
        if (!in_code) return false;
        if (value == '(') ++depth;
        return value == ')' && --depth == 0;
    });
}

struct delimiter_depths final {
    std::size_t angle = 0;
    std::size_t parenthesis = 0;
    std::size_t bracket = 0;
    std::size_t brace = 0;

    [[nodiscard]] auto at_top_level() const noexcept -> bool {
        return angle == 0 && parenthesis == 0 && bracket == 0 && brace == 0;
    }
};

inline auto update_forward_depths(char value, delimiter_depths& depths) -> void {
    switch (value) {
    case '<': ++depths.angle; break;
    case '>': if (depths.angle != 0) --depths.angle; break;
    case '(': ++depths.parenthesis; break;
    case ')': if (depths.parenthesis != 0) --depths.parenthesis; break;
    case '[': ++depths.bracket; break;
    case ']': if (depths.bracket != 0) --depths.bracket; break;
    case '{': ++depths.brace; break;
    case '}': if (depths.brace != 0) --depths.brace; break;
    default: break;
    }
}

// The colon of `expression:format`, or npos: the first top-level single colon
// outside literals, before an unmatched `)`, that does not begin an operand: a
// typed value or function expression, as the `:` of `v == :T = (1, 2)` follows
// a character that no operand ends with. The `:` of a function expression `1 * :() = 2;()` or
// `1 * :<T> (v: T) = v;(2)` may also follow a postfix `*`, `&`, `~`, `$` or `?`
// (`&&` is not one);
// a format that begins with `<`, as `(p*:<3)$`, has no template parameter.
// Only a function expression's template parameter list `:<T: type>` holds a
// `:` inside `<...>`, so another `<`, as in `(a < b:>5)$`, is an operator. A
// `>` ends an operand, as in `(v<T>:x)$`, only when it closes a `<`, so the `:`
// of `(a > :int = 3)$` begins one.
inline auto format_colon(std::string_view expression) -> std::size_t {
    // The `<` that a later `>` may close, and whether the last `>` closed one.
    auto open_angles = std::size_t{0};
    auto closed_angle = false;
    const auto template_parameter_list = [&](std::size_t open) {
        auto at = expression.find_first_not_of(" \t", open + 1);
        if (at == std::string_view::npos || std::isdigit(static_cast<unsigned char>(expression[at])) ||
            !is_identifier_continue(expression[at])) {
            return false;
        }
        while (at < expression.size() && is_identifier_continue(expression[at])) ++at;
        at = expression.find_first_not_of(" \t", at);
        return at != std::string_view::npos &&
            std::string_view{">:,.="}.find(expression[at]) != std::string_view::npos;
    };
    const auto begins_operand = [&](std::size_t colon) {
        const auto next = expression.find_first_not_of(" \t", colon + 1);
        const auto previous = expression.find_last_not_of(" \t", colon - 1);
        if (next == std::string_view::npos || previous == std::string_view::npos) {
            return false;
        }
        const auto before = expression[previous];
        if (is_identifier_continue(before) || before == ')' || before == ']' ||
            before == '\'' || before == '"') {
            return false;
        }
        const auto doubled = previous > 0 && expression[previous - 1] == before;
        const auto postfix = (std::string_view{"*&~$?}."}.find(before) != std::string_view::npos &&
                              !(before == '&' && doubled)) ||
            (before == '>' && closed_angle) ||
            ((before == '+' || before == '-') && doubled);
        return !postfix ||
            expression[next] == '(' || (expression[next] == '<' && template_parameter_list(next));
    };
    auto depths = delimiter_depths{};
    for (auto position = std::size_t{0}; position < expression.size(); ++position) {
        if (const auto found = lexeme_at(expression, position);
            found.kind != lexeme_kind::none && found.end > position) {
            position = found.end - 1;
            continue;
        }
        const auto value = expression[position];
        if (value == ':' && position + 1 < expression.size() && expression[position + 1] == ':') {
            ++position;
            continue;
        }
        if (value == ':' && depths.at_top_level() && position != 0 &&
            !begins_operand(position)) {
            return position;
        }
        if (depths.at_top_level() && (value == ')' || value == ']' || value == '}')) break;
        if ((value == '<' || value == '>') && depths.angle == 0) {
            const auto previous = position == 0 ? std::string_view::npos
                                                : expression.find_last_not_of(" \t", position - 1);
            if (value == '>' || previous == std::string_view::npos || expression[previous] != ':') {
                closed_angle = value == '>' && open_angles != 0;
                if (value == '<') ++open_angles;
                else if (closed_angle) --open_angles;
                continue;
            }
        }
        update_forward_depths(value, depths);
    }
    return std::string_view::npos;
}

// Maps an offset in `spelled` to one in `written`, which `spelled` renames
// parts of between a common prefix and suffix: nullopt for one between them.
class written_offsets final {
public:
    written_offsets(std::string_view written, std::string_view spelled)
        : difference_{static_cast<std::ptrdiff_t>(written.size()) -
                      static_cast<std::ptrdiff_t>(spelled.size())} {
        const auto shorter = std::min(written.size(), spelled.size());
        while (prefix_ < shorter && written[prefix_] == spelled[prefix_]) ++prefix_;
        auto suffix = std::size_t{0};
        while (suffix < shorter - prefix_ &&
               written[written.size() - 1 - suffix] == spelled[spelled.size() - 1 - suffix]) {
            ++suffix;
        }
        suffix_begin_ = spelled.size() - suffix;
        same_ = written == spelled;
    }
    [[nodiscard]] auto operator()(std::size_t offset) const -> std::optional<std::size_t> {
        if (same_ || offset < prefix_) return offset;
        if (offset >= suffix_begin_) {
            return static_cast<std::size_t>(static_cast<std::ptrdiff_t>(offset) + difference_);
        }
        return std::nullopt;
    }

private:
    std::ptrdiff_t difference_;
    std::size_t prefix_ = 0;
    std::size_t suffix_begin_ = 0;
    bool same_ = false;
};

inline auto written_offset(std::string_view written, std::string_view spelled,
                           std::size_t offset) -> std::optional<std::size_t> {
    return written_offsets{written, spelled}(offset);
}

// Splits `expression:format` at its format colon.
inline auto split_interpolation(std::string_view expression)
    -> std::pair<std::string_view, std::optional<std::string_view>> {
    const auto colon = format_colon(expression);
    if (colon == std::string_view::npos) return {expression, std::nullopt};
    return {expression.substr(0, colon), expression.substr(colon + 1)};
}

// What begins an interpolated raw string literal.
inline constexpr auto raw_interpolated_prefix = std::string_view{"$R\""};

inline auto scan_interpolations(std::string_view literal) -> string_interpolations {
    auto result = string_interpolations{};
    const auto raw = literal.starts_with(raw_interpolated_prefix);
    auto begin = std::size_t{0};
    auto end = std::size_t{0};
    if (raw) {
        const auto open = literal.find('(');
        if (open == std::string_view::npos || literal.size() < 2 * open) return result;
        begin = open + 1;
        end = literal.size() - (open - raw_interpolated_prefix.size()) - 2;
    }
    else {
        const auto quote = literal.find('"');
        if (quote == std::string_view::npos || (quote > 0 && literal[quote - 1] == 'R') ||
            literal.size() < quote + 2) {
            return result;
        }
        begin = quote + 1;
        end = literal.size() - 1;
    }
    for (auto position = begin; position < end;) {
        const auto value = literal[position];
        if (!raw && value == '\\') {
            position += 2;
            continue;
        }
        if (value == '(') {
            auto close = interpolation_close(literal, position, end, raw);
            // A format specification is not code: it ends at the first `)`, and
            // holds no `(`, which begins an interpolation in it, as in
            // `(Name: (x)$)`.
            auto expression = std::string{};
            auto spelling = std::vector<std::size_t>{};
            read_interpolation(literal, position + 1, std::min(close, end), raw,
                [&](char character, std::size_t at, bool) {
                    expression += character;
                    spelling.push_back(at);
                    return false;
                });
            if (const auto colon = format_colon(expression); colon != std::string_view::npos) {
                close = std::string_view::npos;
                for (auto at = spelling[colon] + 1; at < end && literal[at] != '('; ++at) {
                    if (!raw && literal[at] == '\\') ++at;
                    else if (literal[at] == ')') {
                        close = at;
                        break;
                    }
                }
            }
            if (close != std::string_view::npos && close + 1 < end && literal[close + 1] == '$') {
                result.parts.emplace_back(position, close);
                position = close + 2;
                continue;
            }
        }
        else if (value == ')' && position + 1 < end && literal[position + 1] == '$' &&
                 result.unmatched == std::string_view::npos) {
            result.unmatched = position;
        }
        ++position;
    }
    return result;
}

// The text of a message `literal`, an ordinary string literal without an
// encoding prefix or interpolations; its escapes other than `\"` and `\\`
// stay as written. None for another token.
inline auto message_text(std::string_view literal) -> std::optional<std::string> {
    if (literal.size() < 3 || literal.front() != '"' || literal.back() != '"' ||
        !scan_interpolations(literal).parts.empty()) {
        return std::nullopt;
    }
    auto result = std::string{};
    for (std::size_t index = 1; index + 1 < literal.size(); ++index) {
        if (literal[index] == '\\' && (literal[index + 1] == '"' || literal[index + 1] == '\\')) ++index;
        result += literal[index];
    }
    return result;
}


}
