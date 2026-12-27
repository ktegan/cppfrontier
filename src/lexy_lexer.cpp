#include <cppfrontier/pipeline.hpp>

#include "cpp1_text.hpp"
#include "diagnostic_codes.hpp"
#include "digits.hpp"
#include "name_spelling.hpp"
#include "unicode.hpp"

#include <lexy/action/scan.hpp>
#include <lexy/dsl.hpp>
#include <lexy/input/string_input.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace cppfrontier {
namespace {

namespace dsl = lexy::dsl;

using lexy_input = lexy::string_input<>;
using lexy_lexeme = lexy::lexeme_for<lexy_input>;

constexpr auto identifier_token = dsl::token(
    dsl::identifier(dsl::ascii::alpha_underscore, dsl::ascii::alpha_digit_underscore));
constexpr auto single_punctuation_token = dsl::token(
    LEXY_LIT("-") | LEXY_LIT("?") | LEXY_LIT("+") | LEXY_LIT("*") | LEXY_LIT("/") |
    LEXY_LIT("%") | LEXY_LIT("!") | LEXY_LIT("&") | LEXY_LIT("|") | LEXY_LIT("^") |
    LEXY_LIT("~") | LEXY_LIT(".") | LEXY_LIT(",") | LEXY_LIT("$"));
constexpr auto punctuation_token = dsl::token(
    LEXY_LIT("<<=") | LEXY_LIT(">>=") | LEXY_LIT("<=>") | LEXY_LIT("...") | LEXY_LIT(":=") | LEXY_LIT("->") | LEXY_LIT("++") |
    LEXY_LIT("--") | LEXY_LIT("<<") | LEXY_LIT(">>") | LEXY_LIT("<=") | LEXY_LIT(">=") |
    LEXY_LIT("==") | LEXY_LIT("!=") | LEXY_LIT("&&") | LEXY_LIT("||") | LEXY_LIT("+=") |
    LEXY_LIT("-=") | LEXY_LIT("*=") | LEXY_LIT("/=") | LEXY_LIT("%=") | LEXY_LIT("&=") |
    LEXY_LIT("|=") | LEXY_LIT("^=") | LEXY_LIT("::") | LEXY_LIT(":") | LEXY_LIT("@") |
    LEXY_LIT("(") | LEXY_LIT(")") | LEXY_LIT("[") | LEXY_LIT("]") | LEXY_LIT("=") |
    LEXY_LIT(";") | LEXY_LIT("{") | LEXY_LIT("}") | LEXY_LIT("<") | LEXY_LIT(">"));
constexpr auto identifier_suffix_token = dsl::token(
    LEXY_LIT("++") | LEXY_LIT("--") | LEXY_LIT("*=") | LEXY_LIT("*"));
constexpr auto pointer_dereference_token = dsl::token(
    dsl::identifier(dsl::ascii::alpha_underscore, dsl::ascii::alpha_digit_underscore) >>
    LEXY_LIT("*"));
constexpr std::array cpp2_keyword_text{
    "type", "using", "namespace", "public", "protected", "private", "move", "forward", "if", "else", "return",
    "while", "for", "in", "do", "next", "this", "that", "true", "false", "nullptr", "requires",
    "break", "continue", "try", "catch", "throw", "static", "concept",
};

auto classify(std::string_view text) -> token_kind {
    if (text.empty()) {
        return token_kind::end_of_file;
    }
    if (std::find(cpp2_keyword_text.begin(), cpp2_keyword_text.end(), text) != cpp2_keyword_text.end()) {
        return token_kind::keyword;
    }
    auto unprefixed = text;
    if (unprefixed.starts_with('$')) unprefixed.remove_prefix(1);
    if (unprefixed.starts_with("u8")) unprefixed.remove_prefix(2);
    else if (unprefixed.starts_with('u') || unprefixed.starts_with('U') ||
             unprefixed.starts_with('L')) unprefixed.remove_prefix(1);
    if (unprefixed.starts_with('"') || unprefixed.starts_with("R\"")) {
        return token_kind::string_literal;
    }
    if (unprefixed.starts_with('\'')) {
        return token_kind::character_literal;
    }
    if (text.front() >= '0' && text.front() <= '9') {
        return token_kind::integer_literal;
    }
    if (text.size() >= 2 && text.back() == '*' && text.front() != '*' &&
        std::isalpha(static_cast<unsigned char>(text.front()))) {
        return token_kind::pointer_dereference;
    }
    if (text.front() == '*') {
        return token_kind::pointer_suffix;
    }
    switch (text.front()) {
    case ':': case '@': case '(': case ')': case '[': case ']': case '=': case ';': case '{': case '}':
    case '-': case '?': case '+': case '*': case '/': case '%': case '<': case '>':
    case '!': case '&': case '|': case '^': case '~': case '.': case ',': case '$':
        return token_kind::punctuation;
    default:
        return token_kind::identifier;
    }
}

constexpr std::array escaped_cpp1_names{
    "and", "and_eq", "bitand", "bitor", "compl", "not", "not_eq", "or", "or_eq",
    "xor", "xor_eq", "new", "class", "struct", "enum", "union", "default",
};

constexpr std::array cpp2_contextual_names{
    "type", "namespace", "using", "public", "protected", "private", "move", "forward",
    "copy", "in", "inout", "out", "in_ref", "forward_ref", "if", "else", "return",
    "while", "for", "do", "next", "requires", "true", "false", "nullptr", "this",
    "that", "break", "continue", "static",
};

constexpr std::array cpp1_reserved_names{
    "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool",
    "break", "case", "catch", "char", "char8_t", "char16_t", "char32_t", "class",
    "compl", "concept", "const", "consteval", "constexpr", "constinit", "const_cast",
    "continue", "co_await", "co_return", "co_yield", "decltype", "default", "delete",
    "do", "double", "dynamic_cast", "else", "enum", "explicit", "export", "extern",
    "false", "float", "for", "friend", "goto", "if", "inline", "int", "long",
    "mutable", "namespace", "new", "noexcept", "not", "not_eq", "nullptr", "operator",
    "or", "or_eq", "private", "protected", "public", "register", "reinterpret_cast",
    "requires", "return", "short", "signed", "sizeof", "static", "static_assert",
    "static_cast", "struct", "switch", "template", "this", "thread_local", "throw",
    "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using",
    "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
};

auto position_after(const std::vector<std::size_t>& line_starts, std::size_t offset)
    -> source_position {
    const auto next = std::upper_bound(line_starts.begin(), line_starts.end(), offset);
    const auto line = static_cast<std::uint32_t>(next - line_starts.begin());
    return {line, static_cast<std::uint32_t>(offset - *(next - 1) + 1)};
}

auto make_token(std::string_view text, std::size_t offset,
                const std::vector<std::size_t>& line_starts) -> token {
    token result;
    result.kind = classify(text);
    result.text = result.kind == token_kind::integer_literal ? detail::cpp1_number(text) : std::string{text};
    if (text.starts_with(identifier_escape) && text.size() > identifier_escape.size()) {
        result.text.erase(0, identifier_escape.size());
        result.escaped_identifier = true;
    }
    result.span.begin = position_after(line_starts, offset);
    result.span.end = position_after(line_starts, offset + text.size());
    return result;
}

auto is_adjacent(const token& left, const token& right) noexcept -> bool {
    return left.span.end.line == right.span.begin.line &&
        left.span.end.column == right.span.begin.column;
}

// The source text between the last string literal of `tokens` and the
// ordinary string literal before it on its line, when that one holds a `(`
// it does not close, as `"(f("` in `"(f("a b"))$"`, where a `"` in an
// interpolation ended it; else nothing.
auto quoted_literal_text(const token_list& tokens, const source_text& source)
    -> std::optional<std::string> {
    const auto& last = tokens.back();
    for (auto index = tokens.size() - 1; index-- > 0;) {
        const auto& before = tokens[index];
        if (before.span.end.line != last.span.begin.line || before.text == ";" ||
            before.text == "{" || before.text == "}") {
            return std::nullopt;
        }
        if (before.kind != token_kind::string_literal) continue;
        if (!before.text.starts_with('"')) return std::nullopt;
        auto depth = 0;
        for (auto at = std::size_t{1}; at + 1 < before.text.size(); ++at) {
            if (before.text[at] == '\\') ++at;
            else if (before.text[at] == '(') ++depth;
            else if (before.text[at] == ')' && depth > 0) --depth;
        }
        if (depth == 0) return std::nullopt;
        return source.text_between(before.span.end, last.span.begin);
    }
    return std::nullopt;
}

// Appends the operator after `operator` to `name`: a symbol (`operator<=>`),
// `()`, `[]`, or a literal suffix (`operator""sv`). Returns the tokens consumed.
auto merge_operator_name(const token_list& tokens, std::size_t index, token& name)
    -> std::size_t {
    static constexpr auto symbols = std::array<std::string_view, 37>{
        "=", "==", "!=", "<", ">", "<=", ">=", "<=>", "+", "-", "*", "/", "%", "^", "&",
        "|", "~", "!", "<<", ">>", "&&", "||", "++", "--", "+=", "-=", "*=", "/=", "%=",
        "^=", "&=", "|=", "<<=", ">>=", "->", "->*", ","};
    const auto at = [&](std::size_t offset) -> const token* {
        return index + offset < tokens.size() ? &tokens[index + offset] : nullptr;
    };
    const auto* first = at(1);
    if (first == nullptr) return 0;
    auto consumed = std::size_t{0};
    const auto* second = at(2);
    if ((first->text == "(" || first->text == "[") && second != nullptr &&
        second->text == (first->text == "(" ? ")" : "]")) {
        consumed = 2;
    }
    else if (first->text == "->" && second != nullptr && second->text == "*" &&
             is_adjacent(*first, *second)) {
        consumed = 2;
    }
    else if (first->text == "\"\"" && second != nullptr &&
             second->kind == token_kind::identifier && is_adjacent(*first, *second)) {
        consumed = 2;
    }
    else if (std::find(symbols.begin(), symbols.end(), first->text) != symbols.end()) {
        consumed = 1;
    }
    for (auto offset = std::size_t{1}; offset <= consumed; ++offset) {
        name.text += at(offset)->text;
        name.span.end = at(offset)->span.end;
    }
    return consumed;
}

auto merge_symbol_tokens(token_list& tokens) {
    auto output = token_list{};
    output.reserve(tokens.size());
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        auto merged = tokens[index];
        // `is` and `as` are operators, as Cpp2 keywords, so `is ::N::C` is not one name.
        const auto is_operator_word = merged.text == "is" || merged.text == "as";
        // `N::p*` is a qualified name's dereference, as `p*` is a name's.
        while (index + 2 < tokens.size() && merged.kind == token_kind::identifier &&
               !is_operator_word &&
               tokens[index + 1].text == "::" &&
               (tokens[index + 2].kind == token_kind::identifier ||
                tokens[index + 2].kind == token_kind::pointer_dereference)) {
            merged.text += "::" + tokens[index + 2].text;
            merged.kind = tokens[index + 2].kind;
            merged.span.end = tokens[index + 2].span.end;
            index += 2;
        }
        if (merged.text == "operator" || merged.text.ends_with("::operator")) {
            index += merge_operator_name(tokens, index, merged);
        }
        output.push_back(std::move(merged));
    }
    tokens = std::move(output);
}

// The position of the token closing the outermost template list of the type
// that begins after the `:` or `->` at `introducer`, when the type has one:
// past `*`, `const` and words such as `type` or `forward`, a name and `<`,
// and in it every `<` opens a list. A `::name<` after a close continues the type.
auto type_list_close(const token_list& tokens, std::size_t introducer)
    -> std::optional<std::size_t> {
    auto at = introducer + 1;
    while (at < tokens.size() && (tokens[at].text == "*" || tokens[at].text == "const" ||
                                  tokens[at].text == "::" ||
                                  tokens[at].kind == token_kind::identifier ||
                                  tokens[at].text == "type" || tokens[at].text == "forward" ||
                                  tokens[at].text == "move")) {
        ++at;
    }
    if (at == introducer + 1 || at >= tokens.size() || tokens[at].text != "<") return std::nullopt;
    auto angles = std::size_t{0};
    auto groups = std::size_t{0};
    for (; at < tokens.size(); ++at) {
        const std::string_view text = tokens[at].text;
        if (text == ";" || text == "{" || text == "}") return std::nullopt;
        if (text == "(" || text == "[") ++groups;
        else if (text == ")" || text == "]") {
            if (groups-- == 0) return std::nullopt;
        }
        else if (groups != 0) continue;
        else if (text == "<") ++angles;
        else if (text.starts_with('>') && text.find_first_not_of('>') >= text.size() - 1) {
            const auto closes = text.find_first_not_of('>') == std::string_view::npos
                ? text.size() : text.size() - 1;
            if (closes < angles) {
                angles -= closes;
                continue;
            }
            if (closes > angles) return std::nullopt;
            if (at + 3 < tokens.size() && closes == text.size() && tokens[at + 1].text == "::" &&
                tokens[at + 2].kind == token_kind::identifier && tokens[at + 3].text == "<") {
                angles = 0;
                at += 2;
                continue;
            }
            return at;
        }
    }
    return std::nullopt;
}

// A type begins after `:` or `->`, and in it every `<` opens a template list,
// so a `>=`, `>>=` or `>==` closing the type's outermost list is that close
// followed by `=` or `==`.
auto split_type_closes(token_list& tokens) -> void {
    auto split = std::vector<bool>(tokens.size());
    auto any = false;
    for (auto at = std::size_t{0}; at < tokens.size(); ++at) {
        if (tokens[at].text != ":" && tokens[at].text != "->") continue;
        if (const auto close = type_list_close(tokens, at); close && tokens[*close].text.ends_with('=')) {
            split[*close] = true;
            any = true;
        }
    }
    if (!any) return;
    auto output = token_list{};
    output.reserve(tokens.size() + std::ranges::count(split, true));
    for (auto at = std::size_t{0}; at < tokens.size(); ++at) {
        if (!split[at]) {
            output.push_back(std::move(tokens[at]));
            continue;
        }
        auto assign = tokens[at];
        assign.text = "=";
        assign.span.begin = {assign.span.end.line, assign.span.end.column - 1};
        tokens[at].text.pop_back();
        tokens[at].span.end = assign.span.begin;
        output.push_back(std::move(tokens[at]));
        // `>==` lexes as `>=` `=`.
        if (at + 1 < tokens.size() && tokens[at + 1].text == "=" &&
            is_adjacent(assign, tokens[at + 1])) {
            assign.text = "==";
            assign.span.end = tokens[at + 1].span.end;
            ++at;
        }
        output.push_back(std::move(assign));
    }
    tokens = std::move(output);
}

// What is wrong with the number `text`, or empty: a `0x`, `0b` or `0o` prefix
// must be followed by a digit of its base, or for `0x` by `.` and one,
// `0x.8p0`; `0o` begins an integer; and no other integer but 0 begins with 0,
// as octal does in Cpp1.
auto number_problem(std::string_view text) -> std::string {
    if (text.size() < 2 || text[0] != '0') return {};
    const auto base = static_cast<char>(std::tolower(static_cast<unsigned char>(text[1])));
    const auto quoted = [](std::string_view value) { return "'" + std::string{value} + "'"; };
    if (base == 'o') {
        const auto end = std::min(text.find_first_not_of("01234567'", 2), text.size());
        const auto next = end < text.size() ? text[end] : '\0';
        if (end > 2 && text[2] != '\'' && std::isdigit(static_cast<unsigned char>(next)) == 0 &&
            next != '.' && next != 'e' && next != 'E') {
            return {};
        }
        return "octal literal " + quoted(text) + " has " +
            (end == text.size() || std::isdigit(static_cast<unsigned char>(next)) == 0
                 ? "no value - " + quoted(text.substr(0, 2)) + " must be followed by octal digits, 0 to 7, and an integer suffix at most"
                 : "the digit " + quoted({&next, 1}) + " - an octal digit is 0 to 7");
    }
    if ((std::isdigit(static_cast<unsigned char>(base)) != 0 || base == '\'') && !detail::is_floating_literal(text)) {
        const auto start = text.find_first_not_of("0'");
        const auto decimal = start == std::string_view::npos ? std::string_view{"0"}
            : std::isdigit(static_cast<unsigned char>(text[start])) != 0 ? text.substr(start) : text.substr(start - 1);
        const auto digits = text.substr(1, text.find_first_not_of("0123456789'", 1) - 1);
        const auto octal = decimal.front() != '0' && digits.find_first_of("89") == std::string_view::npos
            ? ", or " + quoted("0o" + std::string{decimal}) + " for octal" : std::string{};
        return quoted(text) + " begins with a 0, which makes a number octal in Cpp1 - write " + quoted(decimal) + octal;
    }
    if (base != 'x' && base != 'b') return {};
    const auto first = base == 'x' && text.size() > 2 && text[2] == '.' ? std::size_t{3} : 2;
    const auto digit = text.size() > first ? text[first] : '\0';
    if (base == 'x' ? std::isxdigit(static_cast<unsigned char>(digit)) != 0
                    : digit == '0' || digit == '1') {
        return {};
    }
    return std::string{base == 'x' ? "hexadecimal" : "binary"} + " literal '" + std::string{text} +
        "' has no digits - '" + std::string{text.substr(0, 2)} + "' must be followed by " +
        (base == 'x' ? "a hexadecimal digit" : "a binary digit, 0 or 1");
}

// Whether the character literal `literal` holds one character or escape sequence.
auto holds_one_character(std::string_view literal) -> bool {
    literal.remove_prefix(detail::encoding_prefix_size(literal, 0) + 1);
    literal.remove_suffix(1);
    if (literal.empty()) return false;
    const auto is_hex = [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
    auto length = std::size_t{1};
    if (literal.front() != '\\') {
        return unicode::character_end(literal, 0) == literal.size();
    }
    if (literal.size() < 2) return false;
    const auto kind = literal[1];
    length = 2;
    if (literal.size() > 2 && literal[2] == '{' &&
        (kind == 'x' || kind == 'o' || kind == 'u' || kind == 'N')) {
        return literal.back() == '}' && literal.find('}') == literal.size() - 1;
    }
    if (detail::is_octal_digit(kind)) {
        const auto end = std::min(literal.size(), 1 + detail::max_octal_escape_digits);
        while (length < end && detail::is_octal_digit(literal[length])) ++length;
    }
    else if (kind == 'x') {
        while (length < literal.size() && is_hex(literal[length])) ++length;
    }
    else if (kind == 'u' || kind == 'U') {
        length += detail::universal_name_digits(kind);
    }
    return length == literal.size();
}

// The bits of a code unit of a literal with the encoding prefix `prefix`, at
// most 32 for `L`, or 0 for a raw literal.
auto code_unit_bits(std::string_view prefix) -> int {
    return prefix.empty() || prefix == "u8" ? std::numeric_limits<unsigned char>::digits
        : prefix == "u" ? std::numeric_limits<char16_t>::digits
        : prefix == "U" || prefix == "L" ? std::numeric_limits<char32_t>::digits : 0;
}

// Whether the escape at `at` of `text` is numeric, `\xX...`, `\ooo`, `\x{X...}`
// or `\o{o...}`, and names a value that does not fit in `bits` bits.
auto numeric_escape_too_large(std::string_view text, std::size_t at, int bits) -> bool {
    if (at + 2 >= text.size() || text[at] != '\\') return false;
    const auto kind = text[at + 1];
    if (kind != 'x' && kind != 'o' && (kind < '0' || kind > '7')) return false;
    const auto begin = at + (kind <= '7' ? 1 : text[at + 2] == '{' ? 3 : 2);
    const auto end = kind <= '7' ? std::min(begin + detail::max_octal_escape_digits, text.size()) : text.size();
    auto value = std::uint64_t{0};
    const auto parsed = std::from_chars(text.data() + begin, text.data() + end, value,
                                        kind == 'x' ? detail::hexadecimal_base : detail::octal_base);
    return parsed.ec == std::errc::result_out_of_range || (value >> bits) != 0;
}

// The code point that the universal character name `\uXXXX`, `\UXXXXXXXX` or
// `\u{X...}` at `at` of `text` names, or nullopt for another text. A value
// too large for 32 bits is their greatest.
auto universal_code_point(std::string_view text, std::size_t at) -> std::optional<std::uint32_t> {
    if (at + 2 >= text.size() || text[at] != '\\' || (text[at + 1] != 'u' && text[at + 1] != 'U')) {
        return std::nullopt;
    }
    const auto braced = text[at + 2] == '{';
    const auto begin = at + (braced ? 3 : 2);
    const auto end = braced ? text.size() : std::min(begin + detail::universal_name_digits(text[at + 1]), text.size());
    auto value = std::uint32_t{0};
    const auto parsed = std::from_chars(text.data() + begin, text.data() + end, value, detail::hexadecimal_base);
    if (parsed.ec == std::errc::result_out_of_range) return std::numeric_limits<std::uint32_t>::max();
    return value;
}

// What is wrong with the universal character name at `at` of `text`, or empty:
// it names a code point, at most 10FFFF and not a surrogate D800-DFFF.
auto universal_name_problem(std::string_view text, std::size_t at) -> std::string {
    const auto value = universal_code_point(text, at);
    if (!value || unicode::is_code_point(*value)) return {};
    const auto end = text[at + 2] == '{' ? text.find('}', at) + 1
        : at + 2 + detail::universal_name_digits(text[at + 1]);
    return "the universal character name '" + std::string{text.substr(at, end - at)} +
        "' names no character - a code point is at most 10FFFF and is not a surrogate, "
        "D800 to DFFF";
}

// What is wrong with the escape sequence at `at` of `text`, a string literal's
// when `string`, or empty: it is a Cpp1 escape sequence, `\x` has digits and
// `\N` a braced name.
auto escape_sequence_problem(std::string_view text, std::size_t at, bool string) -> std::string {
    if (at + 1 >= text.size() || text[at] != '\\') return {};
    const auto kind = text[at + 1];
    if (kind == 'x') {
        const auto first = at + 2 + (at + 2 < text.size() && text[at + 2] == '{');
        const auto digit = first < text.size() ? text[first] : '\0';
        return std::isxdigit(static_cast<unsigned char>(digit)) != 0
            ? std::string{} : std::string{"\\x needs hexadecimal digits"};
    }
    if (kind == 'N' && (text.substr(at + 2, 1) != "{" || text.substr(at + 3, 1) == "}")) {
        return "\\N needs a character name in braces, as \\N{LATIN SMALL LETTER A}";
    }
    if (std::string_view{"'\"?\\abfnrtvouUN"}.find(kind) != std::string_view::npos ||
        detail::is_octal_digit(kind)) {
        return {};
    }
    if (kind == 'e') {
        return "'\\e' is not an escape sequence - write '\\x1b' for the escape character";
    }
    const auto end = unicode::character_end(text, at + 1);
    const auto escape = std::string{text.substr(at, end - at)};
    const auto character = escape.substr(1);
    return "'" + escape + "' is not an escape sequence - write '\\\\" +
        (string ? character + "' for a backslash and '" + character +
                      "', or use a raw string literal R\"(...)\""
                : std::string{"' for a backslash"});
}

// Whether `name`, of a named character `\N{name}`, names an ASCII character:
// its Unicode name or a control name alias, as Cpp1 accepts.
auto names_ascii_character(std::string_view name) -> bool {
    static constexpr auto names = std::to_array<std::string_view>({
        "NULL", "START OF HEADING", "START OF TEXT", "END OF TEXT", "END OF TRANSMISSION",
        "ENQUIRY", "ACKNOWLEDGE", "ALERT", "BACKSPACE", "CHARACTER TABULATION",
        "HORIZONTAL TABULATION", "LINE FEED", "NEW LINE", "END OF LINE", "LINE TABULATION",
        "VERTICAL TABULATION", "FORM FEED", "CARRIAGE RETURN", "SHIFT OUT",
        "LOCKING-SHIFT ONE", "SHIFT IN", "LOCKING-SHIFT ZERO", "DATA LINK ESCAPE",
        "DEVICE CONTROL ONE", "DEVICE CONTROL TWO", "DEVICE CONTROL THREE",
        "DEVICE CONTROL FOUR", "NEGATIVE ACKNOWLEDGE", "SYNCHRONOUS IDLE",
        "END OF TRANSMISSION BLOCK", "CANCEL", "END OF MEDIUM", "SUBSTITUTE", "ESCAPE",
        "INFORMATION SEPARATOR FOUR", "FILE SEPARATOR", "INFORMATION SEPARATOR THREE",
        "GROUP SEPARATOR", "INFORMATION SEPARATOR TWO", "RECORD SEPARATOR",
        "INFORMATION SEPARATOR ONE", "UNIT SEPARATOR", "SPACE", "EXCLAMATION MARK",
        "QUOTATION MARK", "NUMBER SIGN", "DOLLAR SIGN", "PERCENT SIGN", "AMPERSAND",
        "APOSTROPHE", "LEFT PARENTHESIS", "RIGHT PARENTHESIS", "ASTERISK", "PLUS SIGN", "COMMA",
        "HYPHEN-MINUS", "FULL STOP", "SOLIDUS", "COLON", "SEMICOLON", "LESS-THAN SIGN",
        "EQUALS SIGN", "GREATER-THAN SIGN", "QUESTION MARK", "COMMERCIAL AT",
        "LEFT SQUARE BRACKET", "REVERSE SOLIDUS", "RIGHT SQUARE BRACKET", "CIRCUMFLEX ACCENT",
        "LOW LINE", "GRAVE ACCENT", "LEFT CURLY BRACKET", "VERTICAL LINE",
        "RIGHT CURLY BRACKET", "TILDE", "DELETE"});
    static constexpr auto digits = std::to_array<std::string_view>(
        {"ZERO", "ONE", "TWO", "THREE", "FOUR", "FIVE", "SIX", "SEVEN", "EIGHT", "NINE"});
    for (const std::string_view prefix : {"LATIN CAPITAL LETTER ", "LATIN SMALL LETTER "}) {
        if (name.starts_with(prefix)) {
            const auto letter = name.substr(prefix.size());
            return letter.size() == 1 && letter[0] >= 'A' && letter[0] <= 'Z';
        }
    }
    if (drop_prefix(name, "DIGIT ")) return std::ranges::find(digits, name) != digits.end();
    return std::ranges::find(names, name) != names.end();
}

// What is wrong with the character literal `literal`, or empty. An unprefixed
// or `u8` literal holds one UTF-8 code unit, and a `u` literal one UTF-16
// code unit.
auto character_literal_problem(std::string_view literal) -> std::string {
    if (!holds_one_character(literal)) {
        return "character literal " + std::string{literal} + " must hold exactly one "
            "character or escape sequence - use a string literal for text";
    }
    const auto prefix = detail::encoding_prefix_size(literal, 0);
    if (auto problem = escape_sequence_problem(literal, prefix + 1, false); !problem.empty()) {
        return problem;
    }
    if (auto problem = universal_name_problem(literal, prefix + 1); !problem.empty()) {
        return problem;
    }
    const auto named = universal_code_point(literal, prefix + 1).value_or(0);
    constexpr auto named_escape = std::string_view{"\\N{"};
    // A named character other than an ASCII one may need more than one UTF-8
    // code unit.
    if (const auto escape = literal.substr(prefix + 1);
        (prefix == 0 || literal.starts_with("u8")) && escape.starts_with(named_escape) &&
        !names_ascii_character(escape.substr(named_escape.size(), escape.find('}') - named_escape.size()))) {
        return "character literal " + std::string{literal} + " names no ASCII character, so "
            "it may need more than one UTF-8 code unit - write U" +
            std::string{literal.substr(prefix)} + " for one code point, or a string literal "
            "for text";
    }
    if (const auto bits = code_unit_bits(literal.substr(0, prefix));
        bits != 0 && numeric_escape_too_large(literal, prefix + 1, bits)) {
        return "the escape sequence in character literal " + std::string{literal} +
            " names a value that does not fit in its " + std::to_string(bits) + "-bit code unit";
    }
    if ((prefix == 0 || literal.starts_with("u8")) &&
        (!unicode::is_ascii(literal[prefix + 1]) || named >= unicode::first_non_ascii)) {
        return "character literal " + std::string{literal} + " holds more than one UTF-8 "
            "code unit - write U" + std::string{literal.substr(prefix)} + " for one code "
            "point, or a string literal for text";
    }
    // Only a code point beyond the 16-bit range has four bytes in UTF-8.
    if (literal.starts_with("u'") &&
        (static_cast<unsigned char>(literal[2]) >= unicode::four_byte_lead || named >= unicode::first_supplementary)) {
        return "character literal " + std::string{literal} + " holds more than one UTF-16 "
            "code unit - write U" + std::string{literal.substr(1)} + " for one code point, "
            "or a string literal for text";
    }
    return {};
}

auto unlexable_message(std::string_view text) -> std::string {
    auto literal = text;
    if (literal.starts_with('$')) literal.remove_prefix(1);
    if (!literal.empty()) literal.remove_prefix(detail::encoding_prefix_size(literal, 0));
    if (text.starts_with("/*")) return "block comment is missing its closing */";
    if (literal.starts_with("R\"")) {
        const auto terminator = detail::raw_string_terminator(literal, 0);
        return terminator.empty()
            ? "raw string literal is missing the '(' that ends its delimiter on its line"
            : "raw string literal is missing its closing " + terminator;
    }
    // Cpp2 has no line splices.
    const auto last = literal.find_last_not_of('\r');
    const auto spliced = last != std::string_view::npos && literal[last] == '\\'
        ? std::string{" - a literal cannot continue on the next line"} : std::string{};
    if (literal.starts_with('"')) return "string literal is missing its closing \"" + spliced;
    if (literal.starts_with('\'')) return "character literal is missing its closing '" + spliced;
    const auto byte = static_cast<unsigned char>(text.front());
    const auto hex = "0x" + detail::hex_byte(byte, detail::lower_hex_digits);
    if (unicode::is_control(byte)) return "unexpected control character " + hex;
    if (!unicode::is_ascii(text.front())) {
        // The lead byte tells how many bytes the text has.
        if (byte < unicode::first_valid_lead || unicode::sequence_length(byte) != text.size()) {
            return "invalid UTF-8 byte " + hex;
        }
        return "unexpected character '" + std::string{text} + "' - outside literals and "
            "comments, Cpp2 code is ASCII";
    }
    return "unexpected text '" + std::string{text} + "'";
}

}

auto is_cpp2_keyword(std::string_view value) noexcept -> bool {
    return classify(value) == token_kind::keyword;
}

auto cpp2_keywords() -> std::vector<std::string_view> {
    return {cpp2_keyword_text.begin(), cpp2_keyword_text.end()};
}

auto is_contextual_name(const token& value) noexcept -> bool {
    if (value.kind == token_kind::identifier) return true;
    if (value.kind != token_kind::keyword) return false;
    return std::find(cpp2_contextual_names.begin(), cpp2_contextual_names.end(), value.text) !=
        cpp2_contextual_names.end();
}

auto is_cpp2_name(const token& value) noexcept -> bool {
    return value.kind == token_kind::identifier || value.escaped_identifier;
}

auto is_declaration_name(const token& value) noexcept -> bool {
    if (!value.escaped_identifier && is_operator_name(value.text)) {
        return true;
    }
    if (!is_contextual_name(value) && !value.escaped_identifier) return false;
    // `this` and `that` name the receiver and the source object, even escaped.
    if (value.text == "this" || value.text == "that" ||
        (!value.escaped_identifier && is_fundamental_type_keyword(value.text))) {
        return false;
    }
    return !is_cpp1_reserved_name(value.text) || is_escapable_cpp1_name(value.text);
}

auto is_type_name(const token& value) noexcept -> bool {
    return is_cpp2_name(value) || is_declaration_name(value);
}

auto is_cpp1_reserved_name(std::string_view value) noexcept -> bool {
    return std::find(cpp1_reserved_names.begin(), cpp1_reserved_names.end(), value) !=
        cpp1_reserved_names.end();
}

auto unescaped_names(std::string text) -> std::string {
    for (auto at = std::size_t{0}; (at = text.find(identifier_escape, at)) != std::string::npos;) {
        auto end = at + identifier_escape.size();
        while (end < text.size() &&
               (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_')) {
            ++end;
        }
        const auto name = std::string_view{text}.substr(at + identifier_escape.size(), end - at - identifier_escape.size());
        const auto starts = at == 0 ||
            !(std::isalnum(static_cast<unsigned char>(text[at - 1])) || text[at - 1] == '_');
        if (starts && !name.empty() && !is_cpp1_reserved_name(name)) text.erase(at, identifier_escape.size());
        else at = end;
    }
    return text;
}

auto is_operator_name(std::string_view name) noexcept -> bool {
    return name.size() > operator_name.size() && name.starts_with(operator_name) &&
        !detail::is_identifier_continue(name[operator_name.size()]);
}

auto is_escapable_cpp1_name(std::string_view value) noexcept -> bool {
    return std::find(escaped_cpp1_names.begin(), escaped_cpp1_names.end(), value) !=
        escaped_cpp1_names.end();
}

auto cpp1_identifier(std::string_view value) -> std::string {
    // `__identifier__name` spells the name `name`.
    value = without_escape(value);
    if (std::find(escaped_cpp1_names.begin(), escaped_cpp1_names.end(), value) ==
        escaped_cpp1_names.end()) {
        return std::string{value};
    }
    return std::string{escaped_cpp1_prefix} + std::string{value};
}

auto anonymous_object_name(source_position position) -> std::string {
    return std::string{anonymous_object_prefix} + std::to_string(position.line) + "_" + std::to_string(position.column);
}

auto file_hash(std::string_view path, std::string_view text) -> std::string {
    // FNV-1a, which is the same on every platform.
    constexpr auto offset_basis = std::uint32_t{2166136261};
    constexpr auto prime = std::uint32_t{16777619};
    auto hash = offset_basis;
    for (const auto part : {path, std::string_view{"\0", 1}, text}) {
        for (const auto value : part) {
            hash = (hash ^ static_cast<unsigned char>(value)) * prime;
        }
    }
    auto result = std::string{};
    constexpr auto byte_bits = std::numeric_limits<unsigned char>::digits;
    for (auto shift = std::numeric_limits<std::uint32_t>::digits - byte_bits; shift >= 0; shift -= byte_bits) {
        result += detail::hex_byte(static_cast<unsigned char>(hash >> shift), detail::lower_hex_digits);
    }
    return result;
}

auto file_name_tag(std::string_view path, std::string_view text) -> std::string {
    auto result = std::string{path.substr(path.find_last_of("/\\") + 1)};
    for (auto& value : result) {
        if (!std::isalnum(static_cast<unsigned char>(value))) value = '_';
    }
    if (result.empty()) return result;
    return result + "_" + file_hash(path, text);
}

auto tokenize(const source_text& source, std::uint32_t begin_line,
              std::uint32_t end_line_exclusive, std::vector<diagnostic>* diagnostics)
    -> token_list {
    token_list tokens;
    if (begin_line == 0 || end_line_exclusive < begin_line) {
        return tokens;
    }

    const auto& data = source.data();
    const auto& line_starts = source.line_starts();
    // The offset of the start of `line`, or the end of the text after the last line.
    const auto start_of = [&](std::uint32_t line) {
        return line <= line_starts.size() ? line_starts[line - 1] : data.size();
    };
    const auto offset = start_of(begin_line);
    // The section ends before the newline that ends its last line.
    const auto end_offset = end_line_exclusive > begin_line && end_line_exclusive <= line_starts.size()
        ? line_starts[end_line_exclusive - 1] - 1
        : end_line_exclusive > begin_line ? data.size() : offset;

    const auto length = end_offset > offset ? end_offset - offset : std::size_t{0};
    const auto text = std::string_view{data}.substr(offset, length);
    auto position = std::size_t{0};
    // Reports the text [position, end) as no token.
    const auto report = [&](std::size_t end) {
        if (diagnostics == nullptr) return;
        const auto at = offset + position;
        const auto begin = position_after(line_starts, at);
        // A `#` that begins its line's code, after the comments before it.
        const auto directive = data[at] == '#' &&
            source.lines()[begin.line - 1].code_offset + 1 == begin.column;
        diagnostics->push_back({directive ? directive_in_declaration_code : lexer_code,
            diagnostic_severity::error, {begin, position_after(line_starts, offset + end)},
            directive ? "a preprocessor directive cannot appear inside a Cpp2 declaration"
                      : unlexable_message(text.substr(position, end - position))});
    };
    // Checks the string literal `literal`, followed by `after`, whose offset
    // `at` is at the offset `source_of(at)` in the source, and the string
    // literals in its interpolations, which may hold a `)$` with no `(`.
    auto unescaped_word = std::string_view::npos;
    // `"(f("a b"))$"`: the text that a `"` in an interpolation left between
    // the literal it ended, whose `(` is still open, and the next literal.
    auto quoted_text = std::optional<std::string>{};
    // A run of adjacent string literals, which is one literal: whether one
    // interpolates, and the first with a prefix or suffix.
    struct literal_run {
        bool interpolates = false;
        std::optional<diagnostic> affixed;
        bool reported = false;
    };
    std::function<void(std::string_view, std::string_view,
                       const std::function<std::size_t(std::size_t)>&, bool, literal_run&)>
        check_string;
    check_string = [&](std::string_view literal, std::string_view after,
                       const std::function<std::size_t(std::size_t)>& source_of, bool nested,
                       literal_run& run) {
        const auto span = source_span{position_after(line_starts, source_of(0)),
                                      position_after(line_starts, source_of(literal.size()))};
        const auto dollar = literal.starts_with('$');
        const auto prefix = detail::encoding_prefix_size(literal.substr(dollar), 0);
        const auto interpolates = dollar || !detail::scan_interpolations(literal).parts.empty();
        // `"(f("a"))$"` ends the literal at the second `"`, and the next
        // begins after the word or number `a`, which is reported once.
        const auto unescaped = [](std::string_view word) {
            return "a '\"' in an interpolation '(...)$' ends the string literal - write a "
                "string literal there with escaped quotes, as \\\"" + std::string{word} + "\\\"";
        };
        // The literal's suffix, and whether a `"` follows it.
        const auto suffix = after.substr(0, static_cast<std::size_t>(
            std::find_if_not(after.begin(), after.end(), detail::is_identifier_continue) -
            after.begin()));
        const auto suffixed = !suffix.empty();
        const auto quoted = suffixed && after.substr(suffix.size()).starts_with('"');
        if (interpolates && (prefix != 0 || suffixed)) run.reported = true;
        if (!run.reported) {
            run.interpolates = run.interpolates || interpolates;
            if (!run.affixed && prefix != 0) {
                run.affixed = diagnostic{lexer_code, diagnostic_severity::error, span,
                    "a '" + std::string{literal.substr(dollar, prefix)} + "' string literal "
                    "cannot join a string literal with an interpolation '(...)$' - an "
                    "interpolation is a std::string; use an unprefixed literal"};
            }
            else if (!run.affixed && suffixed) {
                run.affixed = diagnostic{lexer_code, diagnostic_severity::error, span,
                    quoted ? unescaped(suffix) :
                    "a string literal with the suffix '" + std::string{suffix} + "' cannot join "
                    "a string literal with an interpolation '(...)$' - an interpolation is a "
                    "std::string, not a literal"};
            }
            if (run.interpolates && run.affixed) {
                diagnostics->push_back(*run.affixed);
                run.reported = true;
            }
        }
        // An interpolation is a std::string, which a prefixed literal cannot join.
        if (prefix != 0 && interpolates) {
            diagnostics->push_back({lexer_code, diagnostic_severity::error, span,
                "a string interpolation '(...)$' is not allowed in a '" +
                std::string{literal.substr(dollar, prefix)} + "' string literal - an "
                "interpolation is a std::string; use an unprefixed literal"});
            return;
        }
        // A literal operator, as in `"(x)$"sv`, takes a literal, not a std::string.
        if (interpolates && suffixed) {
            if (quoted) unescaped_word = source_of(literal.size());
            diagnostics->push_back({lexer_code, diagnostic_severity::error, span,
                quoted ? unescaped(suffix) :
                "a string literal with an interpolation '(...)$' cannot have the suffix '" +
                std::string{suffix} + "' - an interpolation is a std::string, not a literal"});
            return;
        }
        const auto interpolations = detail::scan_interpolations(literal);
        const auto begin = source_of(0);
        // A numeric escape outside the interpolations names a value that fits a code unit.
        if (const auto bits = code_unit_bits(literal.substr(dollar, prefix));
            bits != 0 && literal.substr(dollar + prefix).starts_with('"')) {
            auto part = interpolations.parts.begin();
            for (auto at = dollar + prefix + 1; at + 1 < literal.size(); ++at) {
                if (part != interpolations.parts.end() && at == part->first) {
                    at = part++->second;
                }
                else if (literal[at] == '\\') {
                    if (auto problem = escape_sequence_problem(literal, at, true);
                        !problem.empty() ||
                        !(problem = universal_name_problem(literal, at)).empty()) {
                        diagnostics->push_back({lexer_code, diagnostic_severity::error,
                            {position_after(line_starts, source_of(at)),
                             position_after(line_starts, source_of(at + 2))},
                            std::move(problem)});
                    }
                    else if (numeric_escape_too_large(literal, at, bits)) {
                        diagnostics->push_back({lexer_code, diagnostic_severity::error,
                            {position_after(line_starts, source_of(at)),
                             position_after(line_starts, source_of(at + 2))},
                            "a numeric escape sequence in this string literal names a value "
                            "that does not fit in its " + std::to_string(bits) + "-bit code unit"});
                    }
                    ++at;
                }
            }
        }
        auto word = begin;
        while (word > 0 && (detail::is_identifier_continue(data[word - 1]) ||
                            data[word - 1] == '.')) {
            --word;
        }
        if (!nested && interpolations.unmatched != std::string_view::npos &&
            word != unescaped_word) {
            const auto at = position_after(line_starts, source_of(interpolations.unmatched));
            // `"(x /* ) */)$"`: a comment's `)` ends the interpolation early.
            const auto before = literal.substr(0, interpolations.unmatched);
            diagnostics->push_back({lexer_code, diagnostic_severity::error, {at, at},
                word < begin && word > 0 && data[word - 1] == '"'
                    ? unescaped(std::string_view{data}.substr(word, begin - word))
                : quoted_text ? unescaped(*quoted_text)
                : before.find("/*") != std::string_view::npos ||
                        before.find("//") != std::string_view::npos
                    ? "a comment is not allowed in a string interpolation '(...)$', which is "
                      "text of the string"
                    : "no matching ( for string interpolation ending in )$"});
        }
        // The escapes, numbers, character and string literals in each
        // interpolation, as its expression spells them.
        for (const auto& [open, close] : interpolations.parts) {
            auto expression = std::string{};
            auto origin = std::vector<std::size_t>{};
            detail::read_interpolation(literal, open + 1, close, literal.starts_with("$R"),
                [&](char value, std::size_t at, bool in_code) {
                    // A character literal is spelled as in Cpp1, so only a
                    // string literal or code reads a backslash this way.
                    if (literal[at] == '\\' && value != '"' && value != '\\') {
                        const auto where = position_after(line_starts, source_of(at));
                        const auto escape = std::string{"'\\"} + value + "'";
                        diagnostics->push_back({lexer_code, diagnostic_severity::error,
                            {where, position_after(line_starts, source_of(at + 2))},
                            in_code
                                ? escape + " in a string interpolation's expression is not an "
                                  "escape - outside its literals, a backslash escapes only '\"' "
                                  "and '\\'"
                                : escape + " in a string literal in a string interpolation is "
                                  "not an escape - there a backslash escapes only '\"' and '\\', "
                                  "so write '\\\\" + value + "' for " + escape});
                    }
                    expression += value;
                    origin.push_back(at);
                    return false;
                });
            origin.push_back(close);
            // The format specification is not code. It is a standard one, in
            // `{:spec}`, where a brace is a nested replacement field with no
            // argument, or ends the field early.
            const auto code = detail::split_interpolation(expression).first.size();
            if (const auto brace = expression.find_first_of("{}", code);
                code < expression.size() && brace != std::string::npos) {
                const auto where = position_after(line_starts, source_of(origin[brace]));
                diagnostics->push_back({lexer_code, diagnostic_severity::error,
                    {where, position_after(line_starts, source_of(origin[brace + 1]))},
                    std::string{"'"} + expression[brace] + "' cannot appear in a string "
                    "interpolation's format specification - it formats one value, so a "
                    "nested replacement field has none, and a '}' ends it"});
            }
            // The run of adjacent string literals the last literal is in,
            // whether only whitespace, comments and its suffix follow it, and
            // where it ends.
            auto inner = literal_run{};
            auto joins = false;
            auto string_end = std::string::npos;
            for (auto at = std::size_t{0}; at < code;) {
                const auto found = detail::lexeme_at(expression, at);
                auto next = std::max(found.end, at + 1);
                const auto is_string = (found.kind == detail::lexeme_kind::string ||
                                        found.kind == detail::lexeme_kind::raw_string) &&
                    found.terminated;
                if (!is_string && found.kind != detail::lexeme_kind::line_comment &&
                    found.kind != detail::lexeme_kind::block_comment &&
                    !std::isspace(static_cast<unsigned char>(expression[at])) &&
                    !(at == string_end && detail::is_identifier_continue(expression[at]))) {
                    joins = false;
                }
                if (found.kind == detail::lexeme_kind::none &&
                    detail::is_identifier_continue(expression[at])) {
                    while (next < code && detail::is_identifier_continue(expression[next])) {
                        ++next;
                    }
                }
                else if (found.kind != detail::lexeme_kind::none && !found.terminated) {
                    next = std::min(next, code);
                    diagnostics->push_back({lexer_code, diagnostic_severity::error,
                        {position_after(line_starts, source_of(origin[at])),
                         position_after(line_starts, source_of(origin[next]))},
                        unlexable_message(std::string_view{expression}.substr(at, next - at))});
                }
                else if (is_string) {
                    if (!joins) inner = {};
                    joins = true;
                    string_end = next;
                    check_string(std::string_view{expression}.substr(at, next - at),
                                 std::string_view{expression}.substr(next, code - next),
                                 [&](std::size_t offset) { return source_of(origin[at + offset]); },
                                 true, inner);
                }
                else if ((found.kind == detail::lexeme_kind::character && found.terminated) ||
                         found.kind == detail::lexeme_kind::number) {
                    const auto lexeme = expression.substr(at, next - at);
                    if (auto problem = found.kind == detail::lexeme_kind::number
                                           ? number_problem(lexeme)
                                           : character_literal_problem(lexeme);
                        !problem.empty()) {
                        diagnostics->push_back({lexer_code, diagnostic_severity::error,
                            {position_after(line_starts, source_of(origin[at])),
                             position_after(line_starts, source_of(origin[next]))},
                            std::move(problem)});
                    }
                }
                at = next;
            }
        }
    };
    auto run = literal_run{};
    const auto push = [&](std::size_t end) {
        tokens.push_back(make_token(text.substr(position, end - position), offset + position,
                                    line_starts));
        if (diagnostics == nullptr) return;
        if (tokens.back().escaped_identifier &&
            std::isdigit(static_cast<unsigned char>(tokens.back().text.front())) != 0) {
            diagnostics->push_back({lexer_code, diagnostic_severity::error, tokens.back().span,
                "'__identifier__" + tokens.back().text + "' is not a name - '__identifier__' "
                "escapes a name, which begins with a letter or '_'"});
            return;
        }
        if (tokens.back().kind == token_kind::integer_literal) {
            if (auto problem = number_problem(text.substr(position, end - position)); !problem.empty()) {
                diagnostics->push_back({lexer_code, diagnostic_severity::error, tokens.back().span,
                                        std::move(problem)});
            }
            return;
        }
        if (tokens.back().kind == token_kind::character_literal) {
            if (auto problem = character_literal_problem(tokens.back().text); !problem.empty()) {
                diagnostics->push_back({lexer_code, diagnostic_severity::error, tokens.back().span,
                                        std::move(problem)});
            }
            return;
        }
        if (tokens.back().kind != token_kind::string_literal) return;
        quoted_text = quoted_literal_text(tokens, source);
        // `$"(x)$"`: a `$` is the prefix of a raw literal only.
        if (const auto count = tokens.size(); count > 1 && tokens[count - 2].text == "$" &&
            is_adjacent(tokens[count - 2], tokens.back())) {
            // Reported once, not again as the literal's `)$` with no `(`.
            if (quoted_text) unescaped_word = offset + position;
            diagnostics->push_back({lexer_code, diagnostic_severity::error, tokens[count - 2].span,
                quoted_text
                    ? "a '\"' in an interpolation '(...)$' ends the string literal - write a "
                      "string literal there with escaped quotes, as \\\"" + *quoted_text + "\\\""
                    : std::string{"'$' is not a prefix of a string literal other than a raw "
                      "one, $R\"(...)\" - an interpolation is written inside the literal, as "
                      "\"(x)$\""}});
        }
        // The literal joins the run the token before it, or a suffix after a
        // literal, ends.
        const auto count = tokens.size();
        const auto suffix = count > 2 && tokens[count - 2].kind == token_kind::identifier &&
            tokens[count - 3].kind == token_kind::string_literal &&
            is_adjacent(tokens[count - 3], tokens[count - 2]);
        if (!suffix && (count < 2 || tokens[count - 2].kind != token_kind::string_literal)) {
            run = {};
        }
        check_string(tokens.back().text, text.substr(end),
                     [&](std::size_t at) { return offset + position + at; }, false, run);
    };
    // The end of the token `rule` matches at `position`, or `position`.
    const auto match = [&](auto rule) {
        const auto rest = text.substr(position);
        auto input = lexy_input{rest.data(), rest.size()};
        auto scanner = lexy::scan(input, lexy::noop);
        auto lexeme = lexy::scan_result<lexy_lexeme>{};
        if (!scanner.branch(lexeme, dsl::capture(rule)) || !lexeme) return position;
        return position + static_cast<std::size_t>(lexeme.value().size());
    };

    while (position < text.size()) {
        if (std::isspace(static_cast<unsigned char>(text[position])) != 0) {
            ++position;
            continue;
        }
        const auto found = detail::lexeme_at(text, position);
        auto end = found.end;
        if (found.kind == detail::lexeme_kind::none) {
            const auto rest = text.substr(position);
            // `operator*` is not a dereference, as in `operator*=`.
            const auto operator_word = begins_with_word(rest, operator_name);
            end = operator_word ? position : match(pointer_dereference_token);
            if (end == position) end = match(identifier_token);
            if (end == position) end = match(identifier_suffix_token);
            if (end == position) end = match(punctuation_token);
            if (end == position) end = match(single_punctuation_token);
            if (end == position) {
                end = unicode::character_end(text, end);
                report(end);
            }
            else {
                push(end);
                auto& last = tokens.back();
                if (last.text == "not" && !last.escaped_identifier &&
                    detail::is_not_operator(text.substr(end))) {
                    last.text = "!";
                    last.kind = token_kind::punctuation;
                }
                // `:` and `=` with whitespace between are `:=`.
                if (last.text == "=" && tokens.size() > 1 && tokens[tokens.size() - 2].text == ":") {
                    tokens[tokens.size() - 2].text = ":=";
                    tokens[tokens.size() - 2].span.end = last.span.end;
                    tokens.pop_back();
                }
            }
        }
        else if (!found.terminated) {
            report(end);
        }
        else if (found.kind != detail::lexeme_kind::line_comment &&
                 found.kind != detail::lexeme_kind::block_comment) {
            push(end);
        }
        position = end;
    }

    if (!tokens.empty()) {
        auto end_span_position = position_after(line_starts, std::min(end_offset, data.size()));
        if (end_offset < data.size() && data[end_offset - 1] == '\n') {
            --end_span_position.line;
            end_span_position.column = 1;
        }
        tokens.back().span.end = end_span_position;
    }
    merge_symbol_tokens(tokens);
    split_type_closes(tokens);
    return tokens;
}

}
