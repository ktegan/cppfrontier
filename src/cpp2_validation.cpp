#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/type.hpp>

#include "cpp1_text.hpp"
#include "parser_context.hpp"
#include "regex_metafunction.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <array>
#include <initializer_list>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace cppfrontier {
namespace {

auto is_word(const token& value, std::string_view text) -> bool {
    return value.text == text && !value.escaped_identifier &&
        (value.kind == token_kind::identifier || value.kind == token_kind::keyword);
}

auto is_legacy_type_word(const token& value) -> bool {
    return (value.kind == token_kind::identifier || value.kind == token_kind::keyword) &&
        is_cpp1_fundamental_word(value.text);
}

auto validate_legacy_types(const token_list& tokens,
                           std::vector<diagnostic>& diagnostics) -> void {
    auto position = std::size_t{0};
    while (position < tokens.size()) {
        if (!is_legacy_type_word(tokens[position])) {
            ++position;
            continue;
        }
        auto end = position;
        auto words = std::vector<std::string_view>{};
        auto spelling = std::string{};
        while (end < tokens.size() && is_legacy_type_word(tokens[end])) {
            if (!spelling.empty()) spelling += ' ';
            spelling += tokens[end].text;
            words.push_back(tokens[end].text);
            ++end;
        }
        // `unsigned int* p`: the lexer joins the last word and its `*` or `&`.
        if (end < tokens.size() && tokens[end].kind == token_kind::pointer_dereference) {
            const std::string_view joined = tokens[end].text;
            const auto word = joined.substr(0, joined.find_first_of("*&"));
            if (is_cpp1_fundamental_word(word)) {
                spelling += ' ' + std::string{word};
                words.push_back(word);
            }
        }
        if (words.size() > 1) {
            const auto replacement = cpp2_fundamental_suggestion(words);
            auto message = "'" + spelling + "' is an old-style C/C++ multi-word type";
            if (!replacement.empty()) {
                message += " - did you mean " + std::string{replacement} + "?";
            }
            diagnostics.push_back({
                "cpp1-multiword-type", diagnostic_severity::error,
                tokens[position].span, std::move(message)});
        }
        position = end;
    }
}

// Cpp2 has no conditional operator `c ? a : b`; a `?` that cannot begin
// one, before `)`, `;`, `,`, `.`, `]` or at the end, is the postfix `?` of
// the `try-operator` experiment.
auto validate_conditional_operator(const token_list& tokens,
                                   std::vector<diagnostic>& diagnostics) -> void {
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const auto& value = tokens[index];
        if (value.text != "?") continue;
        const auto next = index + 1 < tokens.size() && tokens[index + 1].kind != token_kind::end_of_file
            ? std::string_view{tokens[index + 1].text} : std::string_view{};
        if (next.empty() || next == ")" || next == ";" || next == "," || next == "." || next == "]") {
            diagnostics.push_back({
                "experiment-operator", diagnostic_severity::error, value.span,
                "postfix '?' is an operator of experiment 'try-operator' - enable it with "
                "'-experiment=try-operator'"});
            continue;
        }
        diagnostics.push_back({
            "cpp1-conditional-operator", diagnostic_severity::error, value.span,
            "the conditional operator 'c ? a : b' is not valid Cpp2; use an 'if' statement "
            "or an 'inspect' expression"});
    }
}

// `.*` and `->*` have no Cpp2 spelling; cppfront reads them as `.` or `->`
// without a member name. (`-> *T` is a pointer return type.) A `.` or `..`
// before `:` would begin a function expression, which is not a member name.
auto validate_pointer_to_member(const token_list& tokens,
                                std::vector<diagnostic>& diagnostics) -> void {
    for (auto position = std::size_t{0}; position < tokens.size(); ++position) {
        const auto& text = tokens[position].text;
        const auto next = position + 1 < tokens.size() ? std::string_view{tokens[position + 1].text}
                                                       : std::string_view{};
        auto op = std::string{};
        auto code = "pointer-to-member-operator";
        if (text == ".*" || text == "->*") op = text.substr(0, text.size() - 1);
        else if (text == "." && next == "*") op = text;
        else if ((text == "." || text == "..") && next == ":") {
            op = text;
            code = "missing-member-name";
        }
        else continue;
        diagnostics.push_back({
            code, diagnostic_severity::error, tokens[position].span,
            "'" + op + "' must be followed by a valid member name"});
    }
}

// A statement cannot start with `.` or be an empty `()`.
auto validate_incomplete_statement(const token_list& tokens,
                                   std::vector<diagnostic>& diagnostics) -> void {
    for (auto position = std::size_t{1}; position < tokens.size(); ++position) {
        const auto& text = tokens[position].text;
        const auto& previous = tokens[position - 1].text;
        const auto empty = text == "(" && position + 2 < tokens.size() &&
            tokens[position + 1].text == ")" && tokens[position + 2].text == ";" &&
            (previous == ";" || previous == "{" || previous == "}");
        if (!empty && (previous != ";" || (text != "." && text != ".."))) continue;
        diagnostics.push_back({
            "invalid-statement", diagnostic_severity::error, tokens[position].span,
            "invalid statement encountered inside a compound-statement"});
    }
}

// How `source` spells the string literal `value`, when its text names function
// expressions or captures instead, or empty.
auto written_spelling(const token& value, const source_text* source) -> std::string {
    if (source == nullptr) return {};
    auto result = source->text_between(value.span.begin, value.span.end);
    return result != value.text ? result : std::string{};
}

// The `$` of the first capture in an interpolation of the string literal
// `value`, also in a string literal there.
auto interpolated_capture_span(const token& value, std::string_view written = {})
    -> std::optional<source_span> {
    for (const auto& part : parser_detail::interpolation_tokens(value, written)) {
        for (const auto& inner : part) {
            if (inner.text == "$") return inner.span;
            if (inner.kind != token_kind::string_literal) continue;
            if (const auto found = interpolated_capture_span(inner)) return found;
        }
    }
    return std::nullopt;
}

auto validate_captures(const token_list& tokens, std::vector<diagnostic>& diagnostics,
                       const source_text* source) -> void {
    // A postcondition `post(...)` captures with `$` as well.
    auto post_end = std::size_t{0};
    for (auto position = std::size_t{0}; position < tokens.size(); ++position) {
        const auto& value = tokens[position];
        if (value.kind == token_kind::identifier && value.text == "post" && position >= post_end) {
            // Skip a `<group, predicates...>` list, which may name `this`.
            auto end = position + 1;
            if (end < tokens.size() && tokens[end].text == "<") {
                end = parser_detail::angle_close(tokens, end, tokens.size()).value_or(end) + 1;
            }
            if (end < tokens.size() && tokens[end].text == "(") {
                if (const auto close = parser_detail::bracket_close(tokens, end, tokens.size())) {
                    post_end = *close + 1;
                }
            }
        }
        // A function expression's interpolated captures are already replaced.
        const auto interpolated = value.kind == token_kind::string_literal &&
            parser_detail::replace_interpolated_captures(value.text,
                [](const std::string&, bool, std::size_t) { return std::string{}; }) !=
                value.text;
        if ((value.text != "$" && !interpolated) || position < post_end) continue;
        // `"($)$"`: a `$` that captures nothing is that error first.
        if (interpolated) {
            auto problems = parser_detail::interpolated_capture_problems(value, {});
            std::erase_if(problems, [](const diagnostic& problem) {
                return problem.code == "nested-capture";
            });
            if (!problems.empty()) {
                diagnostics.insert(diagnostics.end(), problems.begin(), problems.end());
                continue;
            }
        }
        diagnostics.push_back({
            "unsupported-capture", diagnostic_severity::error,
            interpolated
                ? interpolated_capture_span(value, written_spelling(value, source))
                      .value_or(value.span)
                : value.span,
            interpolated
                ? "a $ capture inside a string interpolation is supported only in unnamed "
                  "function expressions and postconditions - '(expr)$' already reads expr"
                : "$ captures are supported only in unnamed function expressions, "
                  "postconditions and string interpolations"});
    }
}

auto validate_cpp1_words(const token_list& tokens, std::vector<diagnostic>& diagnostics) -> void {
    const auto add = [&](const token& at, std::string code, std::string message) {
        diagnostics.push_back({std::move(code), diagnostic_severity::error, at.span,
                               std::move(message)});
    };
    const auto text = [&](std::size_t position) -> std::string_view {
        return position < tokens.size() ? std::string_view{tokens[position].text} : "";
    };
    for (auto position = std::size_t{0}; position < tokens.size(); ++position) {
        const auto& value = tokens[position];
        if ((value.kind != token_kind::identifier && value.kind != token_kind::keyword) ||
            value.escaped_identifier) {
            continue;
        }
        if (value.text == "delete" && text(position - 1) != "operator") {
            add(value, "cpp1-delete", "'delete' and owning raw pointers are not supported in "
                "Cpp2 - use unique.new<T> or shared.new<T> instead in that order (or, in the "
                "future, gc.new<T>, but that is not yet implemented)");
        }
        // `new T`; `new` is otherwise a name, as in `unique.new<T>(args)`.
        else if (value.text == "new" && text(position - 1) != "operator" &&
                 text(position - 1) != "." && text(position - 1) != ".." &&
                 text(position - 1) != "::" && position + 1 < tokens.size() &&
                 (tokens[position + 1].kind == token_kind::identifier ||
                  tokens[position + 1].kind == token_kind::pointer_dereference) &&
                 text(position + 1) != "is" && text(position + 1) != "as") {
            add(value, "cpp1-new", "a Cpp1 'new' expression is not supported in Cpp2 - use "
                "'unique.new<T>(args)' or 'shared.new<T>(args)' instead, in that order");
        }
        else if (value.text == "NULL") {
            add(value, "cpp1-null", "'NULL' is not supported in Cpp2 - for a local pointer "
                "variable, leave it uninitialized instead, and set it to a non-null value when "
                "you have one");
        }
        else if (value.text == "decltype" && text(position + 1) == "(" &&
                 text(position + 2) == "auto" && text(position + 3) == ")") {
            add(value, "cpp1-decltype-auto", "decltype(auto) is not needed in Cpp2 - for "
                "return types, use '-> forward _' instead");
        }
        // `std::move(x)` with one argument and any `std::forward`, unqualified by `::` or `.`.
        else if (value.text == "std" && text(position + 1) == "::" &&
                 text(position - 1) != "::" && text(position - 1) != "." &&
                 text(position - 1) != "..") {
            if (text(position + 2) == "forward") {
                add(value, "cpp1-std-forward", "std::forward is not needed in Cpp2 - use "
                    "'forward' parameters/arguments instead");
            }
            else if (text(position + 2) == "move" && text(position + 3) == "(") {
                const auto open = position + 3;
                const auto close = parser_detail::bracket_close(tokens, open, tokens.size());
                auto arguments = close && *close > open + 1 ? 1 : 0;
                for (auto at = open + 1; close && at < *close; ++at) {
                    if (text(at) == ",") ++arguments;
                    else if (detail::is_open_bracket(text(at))) {
                        if (const auto inner = parser_detail::bracket_close(tokens, at, *close)) {
                            at = *inner;
                        }
                    }
                    else if (text(at) == "<" && tokens[at - 1].kind == token_kind::identifier) {
                        if (const auto inner = parser_detail::angle_close(tokens, at, *close)) {
                            at = *inner;
                        }
                    }
                }
                if (arguments == 1) {
                    add(value, "cpp1-std-move", "std::move(one_argument) is not needed in Cpp2 "
                        "- use 'move' parameters/arguments instead");
                }
            }
        }
        else if (value.text == "static_cast") {
            add(value, "cpp1-cast", "'static_cast<T>(expr)' is not supported in Cpp2 - use "
                "'expr as T' instead, which allows only type-safe conversions; to opt into "
                "possibly-lossy narrowing conversions, use 'unchecked_narrow<T>(expr)'");
        }
        else if (value.text == "dynamic_cast") {
            add(value, "cpp1-cast", "'dynamic_cast<Derived*>(pBase)' is not supported in Cpp2 - "
                "use 'pBase as *Derived' instead for safe dynamic pointer conversions");
        }
        else if (value.text == "reinterpret_cast") {
            add(value, "cpp1-cast", "'reinterpret_cast' is not supported in Cpp2 - use "
                "'unchecked_cast<T>(expr)', which reinterprets when no static conversion "
                "exists");
        }
        else if (value.text == "const_cast") {
            add(value, "cpp1-cast", "'const_cast' is not supported in Cpp2 - use "
                "'unchecked_cast<T>(expr)' if an unchecked conversion is necessary");
        }
        // A qualified name's tokens are merged, so `decltype::x` is one token.
        else if ((value.text == "decltype" && text(position + 1) != "(") ||
                 value.text.starts_with("decltype::")) {
            add(value, "invalid-decltype",
                "'decltype' must be followed by a single parenthesized expression");
        }
        // `::int`: the global `::` qualifies no fundamental type.
        else if (text(position - 1) == "::" && is_fundamental_type_name(value.text) &&
                 (position < 2 || text(position - 2) == "is" || text(position - 2) == "as" ||
                  (tokens[position - 2].kind != token_kind::identifier &&
                   text(position - 2) != ">"))) {
            add(tokens[position - 1], "global-fundamental-type",
                "'" + value.text + "' is a fundamental type, which is in no namespace - write '" +
                    value.text + "', not '::" + value.text + "'");
        }
    }
}

// Whether the tokens from `begin` reach an `=` before a `,`, `;` or closer at
// their own nesting level; `>=` and `>>=` close template arguments before `=`.
auto has_top_level_initializer(const token_list& tokens, std::size_t begin) -> bool {
    const auto end = parser_detail::find_top_level(tokens, begin, tokens.size(),
        parser_detail::angle_rule::type, [&](std::size_t position) {
            const auto& text = tokens[position].text;
            return text == "=" || text == "," || text == ";" ||
                (text.ends_with('=') && text.find_first_not_of('>') == text.size() - 1);
        });
    return end < tokens.size() && tokens[end].text.ends_with('=');
}

// `std::function<:(x: int) -> void>`: a `:(` signature without an `=` body is
// a function type, which is written without the `:`.
auto validate_function_type_colon(const token_list& tokens,
                                  std::vector<diagnostic>& diagnostics) -> void {
    for (auto position = std::size_t{1}; position + 1 < tokens.size(); ++position) {
        if (tokens[position].text != ":" || tokens[position + 1].text != "(") continue;
        const auto& previous = tokens[position - 1].text;
        if (previous != "<" && previous != ",") continue;
        if (has_top_level_initializer(tokens, position + 1)) continue;
        diagnostics.push_back({
            "function-type-colon", diagnostic_severity::error, tokens[position].span,
            "a function type is written without ':'; drop the ':' or add an '=' initializer"});
    }
}

// `(:int)`: a typed value after `(` or `,` needs an `= value` initializer.
auto validate_typed_value_initializer(const token_list& tokens,
                                      std::vector<diagnostic>& diagnostics) -> void {
    for (auto position = std::size_t{1}; position + 1 < tokens.size(); ++position) {
        if (tokens[position].text != ":") continue;
        const auto& previous = tokens[position - 1].text;
        const auto& next = tokens[position + 1].text;
        if ((previous != "(" && previous != ",") || next == "(" || next == "<") continue;
        if (has_top_level_initializer(tokens, position + 1)) continue;
        diagnostics.push_back({
            "typed-value-initializer", diagnostic_severity::error, tokens[position].span,
            "an anonymous object declaration must have '=' and an initializer"});
    }
}

// Cpp1 keywords that name types, so cannot be operands of a Cpp2 `*` or `&`.
auto is_cpp1_type_keyword(std::string_view text) -> bool {
    static constexpr auto words = std::array<std::string_view, 15>{
        "char", "short", "int", "long", "double", "signed", "unsigned", "void", "bool",
        "float", "wchar_t", "char8_t", "char16_t", "char32_t", "auto"};
    return std::find(words.begin(), words.end(), text) != words.end();
}

auto is_cv(std::string_view text) -> bool { return text == "const" || text == "volatile"; }

// Appends `text`, separated by a space where two words would join.
auto append_spelling(std::string& output, std::string_view text) -> void {
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    if (!output.empty() && !text.empty() && word(output.back()) && word(text.front())) {
        output += ' ';
    }
    output += text;
}

// A Cpp1 declarator in the template argument [begin, end): trailing `const`,
// `&&`, a `*` or `&` after a Cpp1 type keyword, or a `*` or `&` after a leading
// `const`. `T*` and `T&` are Cpp2 dereference and address-of, so stay.
auto cpp1_declarator_suggestion(const token_list& tokens, std::size_t begin, std::size_t end)
    -> std::optional<std::string> {
    // The argument's top-level words, with `int*` split into `int` and `*`.
    auto words = std::vector<std::string>{};
    for (auto index = begin; index < end; ++index) {
        const auto& value = tokens[index];
        // A bracket or template list joins the word before it, through its
        // close or, when it has none, the end of the argument.
        const auto opens = detail::is_open_bracket(value.text) || value.text == "<";
        if (opens || detail::is_close_bracket(value.text) || detail::angle_closes(value.text) != 0) {
            const auto close = !opens ? std::optional{index}
                : value.text == "<" ? parser_detail::angle_close(tokens, index, end)
                                    : parser_detail::bracket_close(tokens, index, end);
            if (words.empty()) words.emplace_back();
            for (const auto last = close.value_or(end - 1); index <= last; ++index) {
                append_spelling(words.back(), tokens[index].text);
            }
            --index;
            continue;
        }
        if (value.text == ":") return std::nullopt;
        if (value.kind == token_kind::pointer_dereference) {
            words.push_back(value.text.substr(0, value.text.size() - 1));
            words.emplace_back("*");
        }
        else {
            words.push_back(value.text);
        }
    }
    const auto is_suffix = [](const std::string& word) {
        return is_cv(word) || word == "*" || word == "&" || word == "&&";
    };
    auto base_begin = std::size_t{0};
    while (base_begin < words.size() && is_cv(words[base_begin])) ++base_begin;
    auto base_end = words.size();
    while (base_end > base_begin && is_suffix(words[base_end - 1])) --base_end;
    if (base_end == words.size() || base_end == base_begin) return std::nullopt;
    auto has_cv = false;
    for (auto index = base_end; index < words.size(); ++index) has_cv = has_cv || is_cv(words[index]);
    if (!has_cv && words.back() != "&&" && base_begin == 0 &&
        !(base_end == 1 && is_cpp1_type_keyword(words.front()))) {
        return std::nullopt;
    }
    // Cpp1 declarators read right to left; Cpp2 qualifiers read left to right.
    auto result = std::string{};
    auto has_reference = false;
    for (auto index = words.size(); index > base_end; --index) {
        const auto& word = words[index - 1];
        if (word == "&" || word == "&&") has_reference = true;
        else result += word == "*" ? "*" : word + " ";
    }
    for (auto index = std::size_t{0}; index < base_begin; ++index) result += words[index] + " ";
    for (auto index = base_begin; index < base_end; ++index) append_spelling(result, words[index]);
    return "write the Cpp2 type '" + result + "'" +
        (has_reference ? std::string{"; Cpp2 types have no references"} : std::string{});
}

// Whether `name` is declared in `tokens` as a type, `name: type`, also
// with metafunctions, a template or final, `name: @value <T: type> type`,
// or a type alias, `name: type == ...`.
auto declares_type(const token_list& tokens, std::string_view name) -> bool {
    for (auto at = std::size_t{0}; at + 2 < tokens.size(); ++at) {
        if (tokens[at].text != name || tokens[at + 1].text != ":") continue;
        auto kind = at + 2;
        // Each `@meta`, `@meta<args>` and `<parameters>`.
        while (kind < tokens.size() && (tokens[kind].text == "@" || tokens[kind].text == "<")) {
            if (tokens[kind].text == "@") kind += 2;
            if (kind < tokens.size() && tokens[kind].text == "<") {
                const auto close = parser_detail::angle_close(tokens, kind, tokens.size());
                if (!close) break;
                kind = *close + 1;
            }
        }
        if (kind < tokens.size() && tokens[kind].text == "final") ++kind;
        if (parser_detail::is_type_kind(tokens, kind)) return true;
    }
    return false;
}

// A Cpp1 function type `R(params)` in the template argument [begin, end) with
// a reference parameter, as `void(int&)`, spelled as a Cpp2 function type,
// where `R` is a fundamental type, a type declared here or a `std` name.
// An operator such as `decltype(f&)`, or a call of another function,
// `g(x&)` or `N::g(x&)`, is an expression that takes an address.
auto cpp1_function_type_suggestion(const token_list& tokens, std::size_t begin,
                                   std::size_t end) -> std::optional<std::string> {
    if (end - begin < 3 || tokens[end - 1].text != ")") return std::nullopt;
    auto open = begin;
    while (open < end && tokens[open].text != "(" && tokens[open].text != "<") ++open;
    if (open == begin || open >= end || tokens[open].text != "(" ||
        parser_detail::bracket_close(tokens, open, end) != end - 1) {
        return std::nullopt;
    }
    auto returns = std::string{};
    for (auto at = begin; at < open; ++at) append_spelling(returns, tokens[at].text);
    auto parameters = std::string{};
    auto references = false;
    auto name = 'a';
    for (const auto& [first, last] : parser_detail::top_level_items(
             tokens, open + 1, end - 1, parser_detail::angle_rule::type)) {
        auto stop = last;
        auto passing = std::string{"in"};
        if (stop > first && (tokens[stop - 1].text == "&" || tokens[stop - 1].text == "&&")) {
            references = true;
            passing = tokens[stop - 1].text == "&&" ? "move" : "inout";
            --stop;
        }
        auto start = first;
        if (passing == "inout" && start < stop && tokens[start].text == "const") {
            passing = "in";
            ++start;
        }
        if (passing == "inout" && stop > start && tokens[stop - 1].text == "const") {
            passing = "in";
            --stop;
        }
        auto type = std::string{};
        for (auto at = start; at < stop; ++at) {
            if (tokens[at].text == "*" || tokens[at].text == "(" || tokens[at].text == "const" ||
                tokens[at].kind == token_kind::pointer_dereference) {
                return std::nullopt;
            }
            append_spelling(type, tokens[at].text);
        }
        if (type.empty() || name > 'z') return std::nullopt;
        parameters += (parameters.empty() ? "" : ", ") + passing + " " + std::string(1, name++) +
            ": " + type;
    }
    const auto callee = std::string_view{tokens[open - 1].text};
    if (!references ||
        !(is_fundamental_type_name(callee) || callee.starts_with("std::") ||
          callee.starts_with("::std::") ||
          declares_type(tokens, callee.substr(callee.rfind(':') + 1)))) {
        return std::nullopt;
    }
    return "(" + parameters + ") -> " + returns;
}

// Template arguments, the defaults of type template parameters, and the
// type-id of `sizeof`, `alignof` or `typeid` that begins with `*` or `const`
// use Cpp2 type syntax, with `const` and `*` before the type. An argument
// ending in postfix `*`, a Cpp2 dereference that Cpp1 would read as a pointer
// type, is rejected, as is a `sizeof` type-id that names no type.
auto validate_template_arguments(const token_list& tokens,
                                 const std::vector<std::optional<std::size_t>>& closes,
                                 std::vector<diagnostic>& diagnostics) -> void {
    const auto check = [&](std::size_t begin, std::size_t index) {
        const auto spelling = [&] {
            auto result = std::string{};
            for (auto at = begin; at < index; ++at) {
                const auto& previous = tokens[at - 1].span.end;
                const auto& current = tokens[at].span.begin;
                if (at != begin && (current.line != previous.line ||
                                    current.column > previous.column)) {
                    result += ' ';
                }
                result += tokens[at].text;
            }
            return result;
        };
        if (const auto function = cpp1_function_type_suggestion(tokens, begin, index)) {
            diagnostics.push_back({
                "cpp1-declarator-in-template-argument", diagnostic_severity::error,
                tokens[begin].span,
                "'" + spelling() + "' is a Cpp1 function type, and Cpp2 types have no "
                "references; write the Cpp2 function type '" + *function + "'"});
        }
        else if (const auto suggestion = cpp1_declarator_suggestion(tokens, begin, index)) {
            diagnostics.push_back({
                "cpp1-declarator-in-template-argument", diagnostic_severity::error,
                tokens[begin].span,
                "'" + spelling() + "' is a Cpp1 declarator; " + *suggestion});
        }
        else if (index > begin && tokens[index - 1].text.ends_with('*')) {
            const auto text = spelling();
            const auto base = text.find_last_not_of('*') + 1;
            diagnostics.push_back({
                "postfix-star-in-template-argument", diagnostic_severity::error,
                tokens[begin].span,
                "'" + text + "' is a dereference in Cpp2; write '" + text.substr(base) +
                text.substr(0, base) + "' for a pointer type, or '(" + text +
                ")' for a dereference"});
        }
    };
    for (auto open = std::size_t{1}; open + 1 < tokens.size(); ++open) {
        const auto& word = tokens[open - 1].text;
        if (tokens[open].text != "(" || (word != "sizeof" && word != "alignof" &&
                                         word != "typeid") ||
            (tokens[open + 1].text != "*" && tokens[open + 1].text != "const")) {
            continue;
        }
        const auto close = parser_detail::bracket_close(tokens, open, tokens.size());
        if (!close) continue;
        check(open + 1, *close);
        // Only `*`, `const` and `_` leave the type to be deduced, as `const` does in
        // a declaration, which has no meaning here.
        if (std::all_of(tokens.begin() + static_cast<std::ptrdiff_t>(open + 1),
                        tokens.begin() + static_cast<std::ptrdiff_t>(*close), [](const auto& token) {
                            return token.text == "*" || token.text == "const" || token.text == "_";
                        })) {
            diagnostics.push_back({"deduced-type-operand", diagnostic_severity::error,
                tokens[open + 1].span,
                "'" + word + "' needs a type, but this one is deduced; name the type, as in '" +
                word + "(const int)'"});
        }
    }
    for (auto open = std::size_t{1}; open < tokens.size(); ++open) {
        if (tokens[open].text != "<") continue;
        if (tokens[open - 1].text == ":") {
            // A template parameter list: `T = X` and `T: type = X` default to a type.
            const auto close = parser_detail::angle_close(tokens, open, tokens.size());
            if (!close) continue;
            for (const auto& [begin, index] : parser_detail::top_level_items(
                     tokens, open + 1, *close, parser_detail::angle_rule::type)) {
                if (begin + 2 < index && tokens[begin + 1].text == "=") check(begin + 2, index);
                else if (begin + 4 < index && tokens[begin + 1].text == ":" &&
                         tokens[begin + 2].text == "type" && tokens[begin + 3].text == "=") {
                    check(begin + 4, index);
                }
            }
            continue;
        }
        // A contract's group and flags are values, as in `assert<group*>(c)`.
        const auto& name = tokens[open - 1].text;
        if (tokens[open - 1].kind != token_kind::identifier || name.starts_with("operator") ||
            name == "assert" || name == "pre" || name == "post") {
            continue;
        }
        const auto close = closes[open];
        if (!close) continue;
        // Only a trailing comma may end an empty item; a metafunction's
        // arguments are checked where they are parsed.
        for (auto item = open + 1; item < *close && (open < 2 || tokens[open - 2].text != "@");) {
            const auto comma = parser_detail::find_top_level(tokens, item, *close,
                parser_detail::angle_rule::type,
                [&](std::size_t position) { return tokens[position].text == ","; });
            if (comma >= *close || tokens[comma].text != ",") break;
            if (comma == item) {
                diagnostics.push_back({"empty-template-argument", diagnostic_severity::error,
                                       tokens[comma].span,
                                       "expected a template argument before ','"});
            }
            item = comma + 1;
        }
        for (const auto& [begin, index] : parser_detail::top_level_items(
                 tokens, open + 1, *close, parser_detail::angle_rule::type)) {
            // In `std::vector<std::vector<int*>>` the inner list ends at the same
            // `>>`, and the inner argument `int*` is checked on its own.
            const auto nested = std::any_of(tokens.begin() + static_cast<std::ptrdiff_t>(begin),
                tokens.begin() + static_cast<std::ptrdiff_t>(index), [&](const token& value) {
                    const auto at = static_cast<std::size_t>(&value - tokens.data());
                    return value.text == "<" && closes[at] == *close;
                });
            if (!nested) check(begin, index);
        }
    }
}

// The parameters of a requires-expression `requires (parameters) {` are Cpp2
// parameters.
auto validate_requires_parameters(const token_list& tokens,
                                  std::vector<diagnostic>& diagnostics) -> void {
    const auto passing = std::array<std::string_view, 7>{
        "in", "in_ref", "copy", "inout", "out", "move", "forward"};
    for (auto open = std::size_t{1}; open < tokens.size(); ++open) {
        if (tokens[open].text != "(" || tokens[open - 1].text != "requires") continue;
        const auto close = parser_detail::bracket_close(tokens, open, tokens.size());
        if (!close || *close + 1 >= tokens.size() || tokens[*close + 1].text != "{") continue;
        for (const auto& [begin, end] : parser_detail::top_level_items(
                 tokens, open + 1, *close, parser_detail::angle_rule::type)) {
            const auto name = std::find(passing.begin(), passing.end(), tokens[begin].text) !=
                    passing.end() ? begin + 1 : begin;
            const auto colon = name + 1 < end && tokens[name + 1].text == "..." ? name + 2
                                                                               : name + 1;
            if (colon + 1 < end && tokens[name].kind == token_kind::identifier &&
                tokens[colon].text == ":") {
                continue;
            }
            diagnostics.push_back({"cpp1-requires-parameter", diagnostic_severity::error,
                tokens[begin].span, "a requires-expression parameter uses Cpp2 syntax, as in "
                "'a: T' or 'inout a: T'"});
        }
    }
}

auto is_value_keyword(const token& value) -> bool {
    return value.kind == token_kind::keyword &&
        (value.text == "true" || value.text == "false" || value.text == "nullptr" ||
         value.text == "this" || value.text == "that");
}

// A name, literal or value keyword.
auto is_operand(const token& value) -> bool {
    return value.kind == token_kind::identifier || value.kind == token_kind::integer_literal ||
        value.kind == token_kind::string_literal ||
        value.kind == token_kind::character_literal ||
        value.kind == token_kind::pointer_dereference || is_value_keyword(value);
}

// How the tokens of a Cpp2 section are used in expressions, read left to right
// with the expression parser's rules.
struct token_roles final {
    // The `>` closing each template argument list, indexed by its `<`.
    std::vector<std::optional<std::size_t>> template_close;
    // The number of template argument lists each `>`, `>>` ... closes.
    std::vector<std::size_t> closed_lists;
    // The token ends an operand, so a following `*`, `&`, `~`, `++` or `--`
    // is postfix or binary.
    std::vector<bool> ends_operand;
    // An `is` or `as` operator.
    std::vector<bool> is_as;
    // A `*` here begins or continues a type: after `:`, `->`, `const`, `is`,
    // `as`, `type ==`, a template argument list's `<` or `,`, or the `(` of
    // `sizeof`, `alignof` or `typeid`; or an operand of `|` or `&`, or the
    // first token of a parenthesized operand, in a type that begins there,
    // not counting an unmarked template argument.
    std::vector<bool> in_type;
};

// Marks the operands of `|` and `&`, and the first token of each group
// operand, in the type that begins at `begin`. A `(` that begins the type is
// a parameter list unless `|` or `&` follows it or `group` says it is an
// operand; one after `*`, `const`, `|` or `&` is an operand unless it is a
// function type's.
auto mark_type_operands(const token_list& tokens,
                        const std::vector<std::optional<std::size_t>>& closes, std::size_t begin,
                        bool group, token_roles& roles) -> void {
    const auto end = parser_detail::type_end(tokens, begin, tokens.size(), true);
    const auto combines = [&](std::size_t at) {
        return at < end && (tokens[at].text == "|" || tokens[at].text == "&");
    };
    for (auto at = begin; at + 1 < end; ++at) {
        const auto& text = tokens[at].text;
        if (combines(at)) {
            roles.in_type[at + 1] = true;
        }
        else if (text == "<" && closes[at]) {
            at = *closes[at];
        }
        else if (text == "(" || text == "[" || text == "{") {
            const auto close = parser_detail::bracket_close(tokens, at, end);
            if (!close) return;
            const auto& previous = at == begin ? std::string{} : tokens[at - 1].text;
            const auto operand = text == "(" &&
                (at == begin ? group || combines(*close + 1)
                             : previous == "*" || previous == "const" || combines(at - 1)) &&
                !(*close + 1 < end &&
                  (tokens[*close + 1].text == "->" || detail::is_exception_specifier(tokens[*close + 1].text)));
            if (operand) roles.in_type[at + 1] = true;
            else at = *close;
        }
    }
}

// With `try_operator`, a `?` after an operand is postfix and ends it; with
// `type_operators`, `type (` begins a marked template argument.
auto roles_of(const token_list& tokens, bool try_operator, bool type_operators) -> token_roles {
    const auto size = tokens.size();
    auto roles = token_roles{std::vector<std::optional<std::size_t>>(size),
                             std::vector<std::size_t>(size), std::vector<bool>(size),
                             std::vector<bool>(size), std::vector<bool>(size)};
    const auto closes = parser_detail::template_argument_closes(tokens);
    // Open brackets; true for a template argument list.
    auto opens = std::vector<bool>{};
    // The closes of the template parameter lists `:<...>` the scan is in.
    auto parameter_lists = std::vector<std::size_t>{};
    for (auto index = std::size_t{0}; index < size; ++index) {
        const auto& value = tokens[index];
        const auto& text = value.text;
        const auto after_operand = index != 0 && roles.ends_operand[index - 1];
        while (!parameter_lists.empty() && parameter_lists.back() < index) parameter_lists.pop_back();
        if (text == "<" && index != 0 && tokens[index - 1].kind == token_kind::identifier) {
            roles.template_close[index] = closes[index];
            if (roles.template_close[index]) ++roles.closed_lists[*roles.template_close[index]];
        }
        else if (text == "<" && index != 0 && tokens[index - 1].text == ":") {
            if (const auto close = parser_detail::angle_close(tokens, index, size)) {
                parameter_lists.push_back(*close);
            }
        }
        if (index != 0) {
            const auto& previous = tokens[index - 1].text;
            // The default of a type parameter `T = X` or `T: type = X`, or a
            // pointer or `const` type after a kind that may be a concept, `T: C = *X`.
            const auto type_default = previous == "=" && !parameter_lists.empty() && index >= 3 &&
                ((tokens[index - 2].kind == token_kind::identifier &&
                  (tokens[index - 3].text == "<" || tokens[index - 3].text == ",")) ||
                 (tokens[index - 2].text == "type" && tokens[index - 3].text == ":") ||
                 ((text == "*" || text == "const") &&
                  tokens[index - 2].kind == token_kind::identifier &&
                  !is_fundamental_type_name(tokens[index - 2].text)));
            roles.in_type[index] = roles.in_type[index] || type_default || previous == ":" ||
                previous == "->" ||
                previous == "const" ||
                ((previous == "forward" || previous == "forward_ref") && index >= 2 &&
                 tokens[index - 2].text == "->") ||
                roles.is_as[index - 1] ||
                (previous == "==" && index >= 2 && tokens[index - 2].text == "type") ||
                roles.template_close[index - 1] ||
                (previous == "," && !opens.empty() && opens.back()) ||
                (previous == "*" && roles.in_type[index - 1]) ||
                (previous == "(" && index >= 2 &&
                 (tokens[index - 2].text == "sizeof" || tokens[index - 2].text == "alignof" ||
                  tokens[index - 2].text == "typeid"));
            // A type in which `|` and `&` may combine types: a declared, return
            // or alias type, or a template argument marked `type`.
            const auto argument = roles.template_close[index - 1] ||
                (previous == "," && !opens.empty() && opens.back());
            const auto declared = previous == ":" || previous == "->" ||
                (previous == "==" && index >= 2 && tokens[index - 2].text == "type") ||
                ((previous == "forward" || previous == "forward_ref") && index >= 2 &&
                 tokens[index - 2].text == "->");
            const auto marked = argument &&
                parser_detail::is_type_marker(tokens, index, type_operators);
            if (marked && tokens[index + 1].text == "(") {
                // `type (A) | B` is a marked argument beginning with a group.
                roles.in_type[index + 1] = true;
                mark_type_operands(tokens, closes, index + 1, true, roles);
            }
            else if ((declared && (is_type_name(value) || text == "*" || text == "const" ||
                                   text == "(" || text == "::")) ||
                     marked) {
                mark_type_operands(tokens, closes, index, false, roles);
            }
        }
        if (roles.template_close[index]) opens.push_back(true);
        else if (text == "(" || text == "[" || text == "{") opens.push_back(false);
        else if (!opens.empty() && (text == ")" || text == "]" || text == "}")) opens.pop_back();
        for (auto count = roles.closed_lists[index]; count != 0 && !opens.empty(); --count) {
            opens.pop_back();
        }
        if ((text == "is" || text == "as") && value.kind == token_kind::identifier &&
            after_operand) {
            roles.is_as[index] = true;
        }
        // `...` after an operand expands a pack; elsewhere it is a fold's operand.
        // A keyword that can be a name, such as `move`, is one unless an
        // operand follows it.
        else if (is_operand(value) || text == ")" || text == "]" || text == "}" ||
                 text == "..." || roles.closed_lists[index] != 0 ||
                 (value.kind == token_kind::keyword && is_declaration_name(value) &&
                  !(index + 1 < size && is_operand(tokens[index + 1])))) {
            roles.ends_operand[index] = true;
        }
        else if (after_operand &&
                 (text == "++" || text == "--" || text == "~" || text == "$" ||
                  (text == "?" && try_operator))) {
            roles.ends_operand[index] = true;
        }
        else if (after_operand && (text == "*" || text == "&")) {
            // As the expression parser: binary before an operand other than
            // `is` and `as`, `::`, `!` or `:`.
            const auto next = index + 1 < size ? std::string_view{tokens[index + 1].text}
                                               : std::string_view{};
            auto postfix = true;
            if (next == "(") postfix = index + 2 < size && tokens[index + 2].text == ")";
            else if ((index + 1 < size && is_operand(tokens[index + 1]) &&
                      !is_word(tokens[index + 1], "is") && !is_word(tokens[index + 1], "as")) ||
                     next == "::" ||
                     next == "!" || next == ":") {
                postfix = false;
            }
            roles.ends_operand[index] = postfix;
        }
    }
    return roles;
}

// Cpp2 has only the prefix operators `!`, `+` and `-`; `*`, `&`, `~`, `++`
// and `--` are postfix.
// A `)` or `]` where the other one is open, as in `(1 + 2]`, closes it.
auto validate_mismatched_closers(const token_list& tokens, std::vector<diagnostic>& diagnostics)
    -> void {
    auto open = std::vector<std::string_view>{};
    for (const auto& value : tokens) {
        const auto& text = value.text;
        if (text == "(" || text == "[" || text == "{") open.push_back(text);
        else if (text == "}") {
            while (!open.empty() && open.back() != "{") open.pop_back();
            if (!open.empty()) open.pop_back();
        }
        else if ((text == ")" || text == "]") && !open.empty() && open.back() != "{") {
            const auto expected = open.back() == "(" ? ")" : "]";
            if (text != expected) {
                diagnostics.push_back({"mismatched-closer", diagnostic_severity::error,
                                       value.span, "'" + text + "' does not match the open '" +
                                           std::string{open.back()} + "' - expected '" +
                                           expected + "'"});
            }
            open.pop_back();
        }
    }
}

auto validate_prefix_operators(const token_list& tokens, const token_roles& roles,
                               std::vector<diagnostic>& diagnostics) -> void {
    const auto unary = [&](std::size_t index) {
        const auto& text = tokens[index].text;
        return text == "*" || text == "&" || text == "~" || text == "!" || text == "-" ||
            text == "+" || text == "++" || text == "--";
    };
    // The end of the Cpp1 `for (init; condition; step)` header the parser
    // reports, inside which nothing else is.
    auto cpp1_for_end = std::size_t{0};
    for (auto index = std::size_t{0}; index + 1 < tokens.size(); ++index) {
        const auto& text = tokens[index].text;
        if (text == "for" && tokens[index].kind == token_kind::keyword &&
            tokens[index + 1].text == "(") {
            const auto close = parser_detail::bracket_close(tokens, index + 1, tokens.size());
            if (close && std::any_of(tokens.begin() + static_cast<std::ptrdiff_t>(index + 2),
                                     tokens.begin() + static_cast<std::ptrdiff_t>(*close),
                                     [](const token& value) { return value.text == ";"; })) {
                cpp1_for_end = *close;
            }
        }
        if (index < cpp1_for_end) continue;
        // `std::vector<&int>`: a `&` that begins a type argument is a Cpp1 reference.
        if ((text == "&" || text == "&&") && roles.in_type[index] && index != 0 &&
            (tokens[index - 1].text == "<" || tokens[index - 1].text == ",")) {
            diagnostics.push_back({"cpp1-reference-type", diagnostic_severity::error,
                                   tokens[index].span,
                                   "'" + text + "' before a type is a Cpp1 reference; Cpp2 types "
                                   "have no references - use a passing style such as 'inout' "
                                   "instead"});
            continue;
        }
        if (text != "*" && text != "&" && text != "~" && text != "++" && text != "--") continue;
        // `~X: () = { }` declares a Cpp1 destructor's name.
        if (text == "~" && index + 2 < tokens.size() &&
            tokens[index + 1].kind == token_kind::identifier && tokens[index + 2].text == ":" &&
            (index == 0 || tokens[index - 1].text == "{" || tokens[index - 1].text == "}" ||
             tokens[index - 1].text == ";")) {
            diagnostics.push_back({"invalid-member-start", diagnostic_severity::error,
                                   tokens[index].span,
                                   "a destructor is written 'operator=: (move this) = { ... }'"});
            continue;
        }
        if ((index != 0 && roles.ends_operand[index - 1]) || roles.in_type[index]) continue;
        auto operand = index + 1;
        while (operand < tokens.size() && unary(operand)) ++operand;
        if (operand == tokens.size() ||
            !(is_operand(tokens[operand]) || tokens[operand].text == "(")) {
            continue;
        }
        auto [code, message] =
            text == "*" ? std::pair{"cpp1-prefix-dereference",
                                    "prefix '*ptr' dereference is not valid Cpp2; use postfix "
                                    "'ptr*' instead"}
            : text == "&" ? std::pair{"cpp1-prefix-address-of",
                                      "prefix '&var' address-of is not valid Cpp2; use postfix "
                                      "'var&' instead"}
            : text == "~" ? std::pair{"cpp1-prefix-complement",
                                      "prefix '~var' is not valid Cpp2; use postfix 'var~' "
                                      "instead"}
            : std::pair{"cpp1-prefix-increment", ""};
        diagnostics.push_back({
            code, diagnostic_severity::error, tokens[index].span,
            *message ? std::string{message}
                     : "prefix '" + text + "var' is not valid Cpp2; use postfix 'var" + text +
                           "' instead"});
    }
}

// The type-id after `is` or `as` at `op` names a type, so neither it nor a
// template argument of it is deduced: only a whole `is _` matches any type.
auto check_named_pattern(const token_list& tokens, std::size_t op,
                         std::vector<diagnostic>& diagnostics) -> void {
    const auto deduced = [&](std::size_t at) {
        return tokens[at].text == "_" || tokens[at].text == "auto";
    };
    const auto begin = op + 1;
    // `as` takes no value: a literal, or a parenthesized expression other than
    // the parameters of a function type `(x: int) -> int` and the empty list
    // `()`, which is reported as one.
    if (tokens[op].text == "as" && begin < tokens.size()) {
        const auto& first = tokens[begin];
        auto value = first.kind == token_kind::integer_literal ||
            first.kind == token_kind::string_literal ||
            first.kind == token_kind::character_literal || first.text == "true" ||
            first.text == "false" || first.text == "nullptr";
        if (first.text == "(") {
            const auto close = parser_detail::bracket_close(tokens, begin, tokens.size());
            value = close && *close > begin + 1 && *close + 1 < tokens.size() &&
                tokens[*close + 1].text != "->" && !detail::is_exception_specifier(tokens[*close + 1].text);
        }
        if (value) {
            diagnostics.push_back({"value-after-as", diagnostic_severity::error, first.span,
                first.text == "("
                    ? "the type after 'as' is written without parentheses, as 'x as " +
                          (tokens[begin + 2].text == ")" ? tokens[begin + 1].text
                                                         : std::string{"T"}) + "'"
                    : "'as' needs a type, but this is a value; write the type to convert "
                      "to, as in 'x as int'"});
            return;
        }
    }
    auto at = begin;
    while (at < tokens.size() && (tokens[at].text == "*" || tokens[at].text == "const")) ++at;
    auto found = at < tokens.size() && deduced(at) &&
            !(at == begin && tokens[at].text == "_" && tokens[op].text == "is")
        ? std::optional{at} : std::nullopt;
    while (!found && at < tokens.size() &&
           (tokens[at].kind == token_kind::identifier || tokens[at].text == "::")) {
        if (++at < tokens.size() && tokens[at].text == "<") {
            const auto close = parser_detail::angle_close(tokens, at, tokens.size());
            if (!close) break;
            for (auto argument = at + 1; !found && argument < *close; ++argument) {
                if (deduced(argument)) found = argument;
            }
            at = *close + 1;
        }
    }
    if (!found) return;
    const auto& word = tokens[op].text;
    // A whole `as _` is reported at `as`, which a binding `is T as _` shares.
    diagnostics.push_back({"deduced-type-operand", diagnostic_severity::error,
        tokens[*found == begin ? op : *found].span,
        "'" + word + "' needs a type, but this one is deduced; name the type, as in 'x " + word +
        " int'" + (word == "is" ? "; only a whole 'is _' matches any type" : "")});
}

// A requires-expression's requirements use no `as`, which a requirement
// does not test: `x as T` either compiles or fails a `static_assert`.
auto validate_requires_as(const token_list& tokens, const token_roles& roles,
                          std::vector<diagnostic>& diagnostics) -> void {
    for (auto open = std::size_t{1}; open < tokens.size(); ++open) {
        if (tokens[open - 1].text != "requires" ||
            (tokens[open].text != "(" && tokens[open].text != "{")) {
            continue;
        }
        auto body = std::optional{open};
        if (tokens[open].text == "(") {
            const auto close = parser_detail::bracket_close(tokens, open, tokens.size());
            body = close && *close + 1 < tokens.size() && tokens[*close + 1].text == "{"
                ? std::optional{*close + 1} : std::nullopt;
        }
        const auto end = body ? parser_detail::bracket_close(tokens, *body, tokens.size())
                              : std::nullopt;
        for (auto at = body.value_or(0) + 1; end && at < *end; ++at) {
            if (!roles.is_as[at] || tokens[at].text != "as") continue;
            diagnostics.push_back({"requires-as", diagnostic_severity::error, tokens[at].span,
                "a requirement does not test whether 'as' converts; write "
                "'std::convertible_to<T, U>', or 'x is T' for a type test"});
        }
    }
}

// `x is T as U` and `x is T is U` need parentheses.
auto validate_is_as_chains(const token_list& tokens, const token_roles& roles,
                           std::vector<diagnostic>& diagnostics) -> void {
    struct chain final { bool is = false; bool as = false; };
    auto chains = std::vector<chain>{{}};
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        const auto& text = tokens[index].text;
        // A brace also ends the enclosing expression.
        if (text == "{") chains.back() = {};
        if (roles.template_close[index] || text == "(" || text == "[" || text == "{") {
            chains.emplace_back();
            continue;
        }
        const auto closes = text == ")" || text == "]" || text == "}"
            ? std::size_t{1} : roles.closed_lists[index];
        if (closes != 0) {
            for (auto count = closes; count != 0 && chains.size() > 1; --count) chains.pop_back();
            if (text == "}") chains.back() = {};
            continue;
        }
        auto& current = chains.back();
        if (roles.is_as[index]) {
            // An `as` after `is` is mixed, or a binding `is T as name`.
            if (!current.is || text != "as") check_named_pattern(tokens, index, diagnostics);
            if (current.is && text == "is") {
                diagnostics.push_back({"repeated-is", diagnostic_severity::error,
                                       tokens[index].span, "repeated 'is' are not allowed"});
            }
            else if ((current.is && text == "as") || (current.as && text == "is")) {
                // `is T as name` binds `name` with the `condition-bindings`
                // experiment, as its parser reads it.
                const auto& name = index + 1 < tokens.size() ? tokens[index + 1] : tokens[index];
                const auto after = index + 2 < tokens.size() ? std::string_view{tokens[index + 2].text}
                                                             : std::string_view{};
                const auto binding = text == "as" && &name != &tokens[index] &&
                    name.kind == token_kind::identifier && !is_fundamental_type_name(name.text) &&
                    name.text.find("::") == std::string::npos && after != "::" && after != "<";
                diagnostics.push_back({"mixed-is-as", diagnostic_severity::error,
                                       tokens[index].span,
                                       std::string{"mixed 'is' and 'as' are not allowed; add "
                                                   "parentheses"} +
                                           (binding ? ", or enable '-experiment=condition-bindings'"
                                                      " to bind '" + name.text + "'"
                                                    : "")});
            }
            (text == "is" ? current.is : current.as) = true;
        }
        // Any other operator or separator ends the chain.
        else if (tokens[index].kind == token_kind::punctuation && !roles.in_type[index] &&
                 text != "::" && text != "." && text != ".." && text != "...") {
            current = {};
        }
    }
}

// `@` names a metafunction at the start of a declaration's type: after the
// `:` or an earlier metafunction, as in `x: @a @b<"y"> <T> type`. One after
// a template parameter list is left to the parser to diagnose.
auto validate_metafunction_markers(const token_list& tokens, const token_roles& roles,
                                   std::vector<diagnostic>& diagnostics) -> void {
    // The outermost `<` that each `>`, `>>` ... closes.
    auto opens = std::vector<std::size_t>(tokens.size());
    // The `>` closing a template parameter list `: <...>`.
    auto closes_parameters = std::vector<bool>(tokens.size());
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        if (const auto close = roles.template_close[index]; close && opens[*close] == 0) {
            opens[*close] = index;
        }
        if (tokens[index].text == "<" && index != 0 && tokens[index - 1].text == ":") {
            const auto close = parser_detail::angle_close(tokens, index, tokens.size());
            if (close) closes_parameters[*close] = true;
        }
    }
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        if (tokens[index].text != "@") continue;
        // Whether a metafunction ends right before `at`.
        const auto after_metafunction = [&](std::size_t at) {
            if (at != 0 && roles.closed_lists[at - 1] != 0) at = opens[at - 1];
            return at >= 2 && tokens[at - 1].kind == token_kind::identifier &&
                tokens[at - 2].text == "@";
        };
        const auto follows_metafunction = after_metafunction(index);
        // A misplaced `final`, as in `x: final @m type`, is the parser's to report.
        const auto follows_final = index >= 2 && tokens[index - 1].text == "final" &&
            tokens[index - 2].text == ":";
        if ((index != 0 && (tokens[index - 1].text == ":" || closes_parameters[index - 1])) ||
            follows_metafunction || follows_final) {
            continue;
        }
        const auto listed = index != 0 && tokens[index - 1].text == "," &&
            after_metafunction(index - 1);
        diagnostics.push_back({"unexpected-metafunction", diagnostic_severity::error,
                               tokens[listed ? index - 1 : index].span,
                               listed ? "metafunctions are separated by spaces, not ',', as in "
                                        "'x: @a @b type'"
                                      : "unexpected text '@' - a metafunction '@name' is "
                                        "written after a declaration's ':'"});
    }
}

// The end of [position, end) at the first top-level token in `stops`, or
// where a closing delimiter leaves the range; `end` is at most the last token.
auto top_level_end(const token_list& tokens, std::size_t position,
                   std::initializer_list<std::string_view> stops,
                   std::size_t end = std::string::npos) -> std::size_t {
    return parser_detail::find_top_level(tokens, position, std::min(end, tokens.size()),
        parser_detail::angle_rule::expression, [&](std::size_t at) {
            return std::find(stops.begin(), stops.end(), tokens[at].text) != stops.end();
        });
}

// `throw;` rethrows; otherwise `throw` takes one parenthesized value, `throw(value)`.
auto validate_throw(const token_list& tokens, std::vector<diagnostic>& diagnostics) -> void {
    const auto add = [&](const token& at, std::string code, std::string message) {
        diagnostics.push_back({
            std::move(code), diagnostic_severity::error, at.span, std::move(message)});
    };
    for (auto position = std::size_t{0}; position + 1 < tokens.size(); ++position) {
        if (tokens[position].text != "throw") continue;
        const auto& next = tokens[position + 1].text;
        if (next == ";" || next == "throws") continue;
        if (next != "(") {
            add(tokens[position], "throw-requires-parentheses",
                "Cpp2 requires parentheses around a thrown value: use 'throw(value)'");
            continue;
        }
        auto values = 0;
        for (auto index = position + 2; index < tokens.size() && tokens[index].text != ")";) {
            ++values;
            index = top_level_end(tokens, index, {","});
            if (index == tokens.size() || tokens[index].text != ",") break;
            ++index;
        }
        if (values == 0) {
            add(tokens[position], "invalid-throw",
                "'throw()' has no value: use 'throw(value)', or 'throw;' to rethrow the "
                "exception being handled");
        }
        else if (values > 1) {
            add(tokens[position], "invalid-throw", "'throw' takes one value: use 'throw(value)'");
        }
        else if (tokens[position + 2].text == "(") {
            // A list `(a, b)` or `()` lowers to a braced list, which has no type to throw.
            const auto close = parser_detail::bracket_close(tokens, position + 2, tokens.size());
            if (close && *close + 1 < tokens.size() && tokens[*close + 1].text == ")" &&
                (*close == position + 3 || top_level_end(tokens, position + 3, {","}) < *close)) {
                add(tokens[position + 2], "invalid-throw",
                    "a list has no type to throw: name it, as in 'throw(T(a, b))'");
            }
        }
    }
}

// What an inspect alternative matches: anything (`_` or a tuple pattern
// without a guard), and whether it is `_` without a guard, after which no
// alternative is tested.
struct alternative_match final {
    bool anything = false;
    bool wildcard = false;
    // The names the alternative binds, other than `_`.
    std::vector<std::string> names;
};

// Whether tokens [begin, end) destructure a pattern after a '|', as
// `A | B(b)`, which does not parse.
auto destructuring_after_bar(const token_list& tokens, std::size_t begin, std::size_t end)
    -> bool {
    auto bar = false;
    for (auto at = begin, depth = std::size_t{0}; at < end; ++at) {
        const auto& value = tokens[at].text;
        if (depth == 0 && value == "|") bar = true;
        if (depth == 0 && bar && value == "(" && at > begin &&
            tokens[at - 1].kind == token_kind::identifier) {
            return true;
        }
        if (detail::is_open_bracket(value)) ++depth;
        else if (detail::is_close_bracket(value) && depth > 0) --depth;
    }
    return false;
}

// The `patterns` experiment's alternative whose `is ... =` is tokens
// [begin, end): what it matches, or why it is invalid. Its value is left to
// the expression's diagnostics.
auto pattern_alternative(const token_list& tokens, std::size_t begin, std::size_t end,
                         const experiment_set& experiments)
    -> std::variant<alternative_match, std::string> {
    const auto text = parser_detail::spaced_text(tokens, begin, end) + " 0;";
    const auto parsed = parse_inspect_alternative(text, experiments.enabled("try-operator"),
                                                  experiments.enabled("comprehension"));
    if (!parsed) {
        return std::string{"expected 'is pattern [(names)] [| pattern]... [as name] [if guard] "
                           "= value;' in an inspect alternative"};
    }
    const auto& parsed_tokens = parsed->tokens;
    const auto parts = inspect_alternative_of(parsed_tokens, parsed->root);
    const auto tuple = parts.destructuring == &parsed->root.children.front();
    if (std::any_of(parts.patterns.begin(), parts.patterns.end(), [&](const expression* item) {
            return is_wildcard_pattern(parsed_tokens, *item);
        }) && (parts.patterns.size() > 1 || parts.destructuring != nullptr)) {
        return std::string{"'_' matches anything, so it takes no destructuring or '|' patterns"};
    }
    // A tuple pattern among the `|` patterns, or a destructuring with any.
    if (std::any_of(parts.patterns.begin(), parts.patterns.end(),
                    [](const expression* item) { return is_tuple_pattern(*item); }) ||
        (parts.destructuring != nullptr && parts.patterns.size() > (tuple ? 0U : 1U))) {
        return std::string{"a destructuring cannot be combined with '|' patterns"};
    }
    auto names = std::vector<std::string_view>{};
    if (parts.binding != nullptr) names.push_back(parsed_tokens[parts.binding->first].text);
    if (parts.destructuring == nullptr) {
        return alternative_match{parts.matches_anything(),
                                 parts.wildcard && parts.guard == nullptr,
                                 {names.begin(), names.end()}};
    }
    for (const auto& item : parts.destructuring->children) {
        if (item.kind != expression_kind::name || item.last != item.first + 1) {
            return std::string{"a destructuring lists names and '_', as in 'is T(a, _)'"};
        }
        const auto& name = parsed_tokens[item.first].text;
        if (name == "_") continue;
        if (std::find(names.begin(), names.end(), name) != names.end()) {
            return "'" + name + "' is bound twice in an inspect alternative";
        }
        names.push_back(name);
    }
    if (parts.destructuring->children.empty()) {
        return std::string{"a destructuring lists one or more names and '_'"};
    }
    return alternative_match{parts.matches_anything(), false, {names.begin(), names.end()}};
}

// cppfront accepts `inspect` only as an expression with a result type whose
// alternatives are `is` alternatives with expression values, including an
// `is _` wildcard. The `patterns` experiment's forms are rejected without it;
// with it, each alternative must parse as one, and an alternative that
// matches anything, `_` or a tuple pattern without a guard, is the wildcard.
// `check_inspect_patterns` removes the wildcard error from an inspect that
// it proves exhaustive. An alternative after an unguarded `is _`, or whose
// pattern, before any `as`, is spelled as an earlier unguarded one's, can
// never be chosen (`unreachable-alternative`).
// `expression` tokens are one expression, which no statement precedes.
auto validate_inspect(const token_list& tokens, const experiment_set& experiments,
                      std::vector<diagnostic>& diagnostics, bool expression = false) -> void {
    const auto patterns = experiments.enabled("patterns");
    const auto add = [&](const token& at, std::string message) {
        diagnostics.push_back({
            "invalid-inspect", diagnostic_severity::error, at.span, std::move(message)});
    };
    const auto text = [&](std::size_t position) -> std::string_view {
        return position < tokens.size() ? std::string_view{tokens[position].text} : "";
    };
    // The tokens [begin, end) of each alternative's guard and value, where a
    // name it binds is in scope, and of each for-comprehension after its
    // `do (name)`, with what binds the name.
    auto bound = std::vector<std::tuple<std::string, std::size_t, std::size_t, std::string_view>>{};
    // A `do (name)` begins a for-comprehension's scope when, after any guards
    // and nested generators, `yield` follows.
    for (auto position = std::size_t{0};
         experiments.enabled("comprehension") && position + 3 < tokens.size(); ++position) {
        if (text(position) != "do" || text(position + 1) != "(" ||
            tokens[position + 2].kind != token_kind::identifier || text(position + 3) != ")") {
            continue;
        }
        auto after = position + 4;
        for (;;) {
            if (text(after) == "if") after = top_level_end(tokens, after + 1, {"yield", "for", "{", ";"});
            if (text(after) != "for") break;
            const auto next = top_level_end(tokens, after + 1, {"do", "{", ";"});
            if (text(next) != "do" || text(next + 1) != "(" || text(next + 3) != ")") break;
            after = next + 4;
        }
        if (text(after) != "yield") continue;
        bound.emplace_back(tokens[position + 2].text, position,
                           top_level_end(tokens, after, {";", ","}), "a for-comprehension");
    }
    for (auto position = std::size_t{0}; position < tokens.size(); ++position) {
        const auto& start = tokens[position];
        // A member named `inspect`, `s.inspect()`, is a name.
        if (!is_word(start, "inspect") ||
            (position > 0 && (text(position - 1) == "." || text(position - 1) == ".." ||
                              text(position - 1) == "::"))) {
            continue;
        }
        auto index = top_level_end(tokens, position + 1, {"->", "{", ";"});
        // `inspect(1);`, with no result type or alternatives, is a call.
        if (text(position + 1) == "(" && text(index) != "->" && text(index) != "{") {
            add(start, "'inspect' is a keyword, so this is not a call - write "
                       "'__identifier__inspect(...)' to call a function named 'inspect'");
            continue;
        }
        const auto previous = position > 0 ? text(position - 1) : expression ? "(" : ";";
        if (previous == ";" || previous == "{" || previous == "}") {
            // `inspect: ...` declares `inspect`.
            if (text(position + 1) == ":" || text(position + 1) == ":=") continue;
            add(start, "an inspect is an expression, whose value is used, as in "
                       "'r := inspect x -> T { ... };' - to run statements by pattern, write "
                       "'if x is ... { ... } else ...'");
            continue;
        }
        if (text(index) == "{") {
            add(start, "an inspect expression must have an explicit '-> result_type'");
            continue;
        }
        if (text(index) != "->") continue;
        const auto result = index + 1;
        index = top_level_end(tokens, result, {"{", ";"});
        if (text(index) != "{") continue;
        // The value of each alternative converts to the result type, so it
        // is neither deduced nor `void`.
        auto core = result;
        while (core < index && (text(core) == "*" || text(core) == "const")) ++core;
        if (text(core) == "_" || text(core) == "auto" ||
            (index == result + 1 && text(result) == "void")) {
            add(tokens[core], text(core) == "void"
                ? "an inspect expression has a value, so its result type cannot be 'void'"
                : "an inspect expression's result type cannot be deduced - write the type "
                  "after '->'");
            continue;
        }
        const auto open = index++;
        auto alternatives = 0;
        auto wildcard = false;
        // An earlier alternative is an unguarded `is _`; the first one after it
        // is reported.
        auto ended = false;
        auto reported = false;
        // The tokens [begin, end) of each earlier unguarded alternative's pattern.
        auto unguarded = std::vector<std::pair<std::size_t, std::size_t>>{};
        auto valid = true;
        while (valid && index < tokens.size() && text(index) != "}") {
            const auto& keyword = tokens[index];
            const auto pattern = index + 1;
            if (is_word(keyword, "is")) check_named_pattern(tokens, index, diagnostics);
            if (ended && !std::exchange(reported, true)) {
                diagnostics.push_back({
                    "unreachable-alternative", diagnostic_severity::error, keyword.span,
                    "this alternative follows 'is _', which matches anything, so it can "
                    "never be chosen"});
            }
            index = top_level_end(tokens, pattern, {"=", ";", "{", "}", "if"});
            const auto scope = index;
            const auto pattern_end = top_level_end(tokens, pattern, {"as"}, scope);
            const auto spelled = [&](const std::pair<std::size_t, std::size_t>& earlier) {
                return std::equal(tokens.begin() + earlier.first, tokens.begin() + earlier.second,
                                  tokens.begin() + pattern, tokens.begin() + pattern_end,
                                  [](const token& a, const token& b) { return a.text == b.text; });
            };
            if (!ended && std::ranges::any_of(unguarded, spelled)) {
                diagnostics.push_back({
                    "unreachable-alternative", diagnostic_severity::error, keyword.span,
                    "this alternative's pattern is an earlier alternative's, which is chosen "
                    "first, so it can never be chosen"});
            }
            if (text(scope) != "if") unguarded.emplace_back(pattern, pattern_end);
            // A guard may hold braces, as in `if n == T{1}`.
            if (text(index) == "if") index = top_level_end(tokens, index + 1, {"=", ";", "}"});
            // A top-level `as` in a pattern binds a name; it is not a conversion.
            for (auto at = top_level_end(tokens, pattern, {"as"}, scope); at < scope;
                 at = top_level_end(tokens, at + 1, {"as"}, scope)) {
                std::erase_if(diagnostics, [&](const diagnostic& value) {
                    return value.code == "deduced-type-operand" &&
                        value.span.begin.line == tokens[at].span.begin.line &&
                        value.span.begin.column == tokens[at].span.begin.column;
                });
            }
            if (!is_word(keyword, "is") && !is_word(keyword, "as")) {
                // `1 => 10`, another language's alternative, is `is 1 = 10`.
                const auto arrow = top_level_end(tokens, pattern - 1, {"=>", "=", ";", "}"});
                const auto arrowed = text(arrow) == "=>" ||
                    (text(arrow) == "=" && text(arrow + 1) == ">");
                add(keyword, arrowed
                    ? "an alternative is 'is pattern = value', as 'is " +
                          parser_detail::spaced_text(tokens, pattern - 1, arrow) + " = " +
                          parser_detail::spaced_text(tokens, arrow + (text(arrow) == "=>" ? 1 : 2),
                                              top_level_end(tokens, arrow, {";", "}"})) + "'"
                    : std::string{"invalid alternative in inspect"});
                valid = false;
            }
            else if (text(index) != "=") {
                add(keyword, "expected = at start of inspect alternative body");
                valid = false;
            }
            else if (keyword.text == "as") {
                add(keyword, "(temporary alpha limitation) cppfront is still learning 'inspect' - "
                             "only simple 'is' alternatives are currently supported");
                valid = false;
            }
            else if (text(index + 1) == "{") {
                add(tokens[index + 1], "an inspect expression alternative must be just an "
                    "expression (not a braced block) that will be used as the value of the "
                    "inspect expression");
                valid = false;
            }
            else if (pattern == index || parser_detail::ends_pattern(text(pattern))) {
                add(tokens[pattern], "expected a pattern after 'is', not '" +
                                         std::string{text(pattern)} + "'");
                valid = false;
            }
            else if (!patterns) {
                // A value pattern and a `decltype` operand are parenthesized;
                // a type pattern continues only with the experiment's forms,
                // and so does a value that begins with a literal or `-`,
                // `+` or `!`, whose calls are its own.
                const auto operand = text(pattern) == "(" ? pattern
                    : (text(pattern) == "decltype" || text(pattern) == "type_of") &&
                            text(pattern + 1) == "(" ? pattern + 1 : index;
                const auto& first = tokens[pattern];
                const auto value = first.kind == token_kind::integer_literal ||
                    first.kind == token_kind::string_literal ||
                    first.kind == token_kind::character_literal ||
                    first.text == "-" || first.text == "+" || first.text == "!";
                auto at = operand < index ? top_level_end(tokens, operand + 1, {")"}) + 1
                                          : pattern + 1;
                at = value ? top_level_end(tokens, at, {"|", "as", "if"}, index)
                           : top_level_end(tokens, at, {"(", "|", "as", "if"}, index);
                // A tuple pattern `(a, b)` lists two or more items.
                if (operand == pattern &&
                    text(top_level_end(tokens, pattern + 1, {",", ")"}, index)) == ",") {
                    at = pattern;
                }
                // A pattern that does not parse before them is reported below.
                if (at < index && parser_detail::inspect_pattern_end(tokens, pattern, index,
                        experiments.enabled("try-operator"),
                        experiments.enabled("comprehension")) >= at) {
                    add(tokens[at], "destructuring, alternatives, bindings and guards in an "
                        "inspect alternative require '-experiment=patterns'");
                    valid = false;
                }
            }
            // A pattern that does not parse, other than a parenthesized value,
            // whose problem the expression's diagnostic reports, before or in
            // the experiment's forms.
            const auto group_end = text(pattern) == "(" ? top_level_end(tokens, pattern + 1, {")"}) + 1
                                                        : pattern + 1;
            if (valid && (text(pattern) != "(" || group_end != index)) {
                const auto stop = parser_detail::inspect_pattern_end(tokens, pattern, index,
                    experiments.enabled("try-operator"), experiments.enabled("comprehension"));
                if (stop < index && experiments.enabled("patterns") &&
                    destructuring_after_bar(tokens, pattern, index)) {
                    add(keyword, "a destructuring cannot be combined with '|' patterns");
                    valid = false;
                }
                else if (stop < index &&
                    stop >= top_level_end(tokens, group_end, {"(", "|", "as", "if"}, index)) {
                    add(keyword, "expected 'is pattern [(names)] [| pattern]... [as name] "
                                 "[if guard] = value;' in an inspect alternative");
                    valid = false;
                }
                else if (stop < index) {
                    add(tokens[stop], "'" + tokens[stop].text + "' " +
                        (stop == pattern ? "does not begin" : "cannot follow") + " a pattern - "
                        "a pattern is a type-id or a value, and a value other than a literal is "
                        "parenthesized, as 'is (x + 1)'");
                    valid = false;
                }
            }
            const auto end = top_level_end(tokens, index + 1, {";"});
            // A value ends at its `;`; one that runs into the close or into
            // the next alternative's `is pattern =` is missing it.
            auto next = std::optional<std::size_t>{};
            if (valid && text(end) == ";") {
                const auto equals = top_level_end(tokens, index + 1, {"=", ";"});
                for (auto at = top_level_end(tokens, index + 1, {"is", "as"});
                     text(equals) == "=" && at < equals;
                     at = top_level_end(tokens, at + 1, {"is", "as"})) {
                    next = at;
                }
            }
            if (valid && (text(end) != ";" || next)) {
                add(tokens[(next ? *next : end) - 1],
                    "expected ';' at the end of the inspect alternative");
                valid = false;
            }
            if (valid && patterns) {
                const auto parts = pattern_alternative(tokens, pattern - 1, index + 1, experiments);
                if (std::holds_alternative<std::string>(parts)) {
                    add(keyword, std::get<std::string>(parts));
                    valid = false;
                }
                else {
                    const auto& match = std::get<alternative_match>(parts);
                    wildcard = wildcard || match.anything;
                    ended = ended || match.wildcard;
                    for (const auto& name : match.names) {
                        bound.emplace_back(name, scope, end, "an enclosing alternative");
                    }
                }
            }
            ++alternatives;
            if (!patterns && index == pattern + 1 && text(pattern) == "_") {
                wildcard = true;
                ended = true;
            }
            index = end + 1;
        }
        if (!valid || text(index) != "}") continue;
        if (alternatives == 0) {
            add(tokens[open], "inspect body cannot be empty - add at least one alternative");
        }
        else if (!wildcard) {
            // A subject bound by an enclosing alternative or for-comprehension
            // is not declared with a sum type, so it is not proven exhaustive.
            auto first = position + 1;
            auto last = top_level_end(tokens, first, {"->"});
            while (text(first) == "(" && last > first + 1 && text(last - 1) == ")" &&
                   top_level_end(tokens, first + 1, {")"}) == last - 1) {
                ++first;
                --last;
            }
            const auto binding = last == first + 1 || (last == first + 2 && text(first + 1) == "*")
                ? std::find_if(bound.begin(), bound.end(), [&](const auto& value) {
                      return std::get<0>(value) == text(first) && std::get<1>(value) < position &&
                          position < std::get<2>(value);
                  })
                : bound.end();
            add(start, binding == bound.end() ? std::string{inspect_wildcard_message}
                : std::string{inspect_wildcard_message} + " - '" + std::get<0>(*binding) +
                      "' is bound by " + std::string{std::get<3>(*binding)} +
                      ", so it is not declared with an @adt or @enum type");
        }
    }
}

}

// A name before `:` or `:=` is declared, so is not qualified; a conversion
// function `operator std::string:` names its type, and a name after `:` is a
// type, as in `x: int := 1`, which the type's check reports.
// Whether `value`, followed by `next`, cannot follow the `:` after a declared
// name. `pre` and `post` may name a type, but not before a contract's `(`.
auto cannot_follow_declaration_colon(const token& value, const token& next) -> bool {
    static constexpr auto punctuation = std::array<std::string_view, 11>{
        "(", "<", "@", "*", "&", "=", "==", "::", "{", "...", ";"};
    static constexpr auto words = std::array<std::string_view, 16>{
        "return", "throw", "else", "is", "as", "inspect", "break", "continue", "using",
        "assert", "catch", "try", "in", "out", "inout", "move"};
    if (value.kind == token_kind::punctuation) {
        return std::find(punctuation.begin(), punctuation.end(), value.text) == punctuation.end();
    }
    if (value.escaped_identifier) return false;
    if (value.text == "pre" || value.text == "post") return next.text == "(";
    return std::find(words.begin(), words.end(), value.text) != words.end();
}

// `operator+` or another operator function's name.
auto is_operator_name(const token& value) -> bool {
    return !value.escaped_identifier && value.text.starts_with("operator") &&
        value.text.size() > 8 && value.text[8] != '_' &&
        std::isalnum(static_cast<unsigned char>(value.text[8])) == 0;
}

auto validate_declaration_names(const token_list& tokens,
                                std::vector<diagnostic>& diagnostics) -> void {
    auto parentheses = 0;
    for (auto position = std::size_t{0}; position + 1 < tokens.size(); ++position) {
        const auto& name = tokens[position];
        const auto& next = tokens[position + 1].text;
        // The labels of a Cpp1 `switch`, which is reported, are not declarations.
        if (name.text == "switch" && !name.escaped_identifier && next == "(") {
            const auto close = parser_detail::bracket_close(tokens, position + 1, tokens.size());
            const auto body = close && *close + 1 < tokens.size() && tokens[*close + 1].text == "{"
                ? parser_detail::bracket_close(tokens, *close + 1, tokens.size()) : std::nullopt;
            if (body) {
                position = *body;
                continue;
            }
        }
        parentheses += name.text == "(" ? 1 : name.text == ")" ? -1 : 0;
        // A declaration's type, signature or kind follows its `:`; a
        // parameter's may be omitted, as in `(x:, y:)`.
        const auto omitted = parentheses > 0 && position + 2 < tokens.size() &&
            (tokens[position + 2].text == ")" || tokens[position + 2].text == ",");
        static constexpr auto styles = std::array<std::string_view, 8>{
            "in", "inout", "out", "move", "copy", "forward", "in_ref", "forward_ref"};
        const auto is_style = [&](const token& value) {
            return !value.escaped_identifier &&
                std::find(styles.begin(), styles.end(), value.text) != styles.end();
        };
        // `x: forward _`: a passing style before a type.
        const auto passing_style = [&] {
            if (position + 3 >= tokens.size() || !is_style(tokens[position + 2])) return false;
            const auto& type = tokens[position + 3];
            return type.kind == token_kind::identifier || type.text == "*" || type.text == "::";
        };
        // `x: for = 0` and `x: &int`: a statement keyword names no type, and Cpp2
        // types have no references. Outside parentheses a keyword that no `=`, `;`
        // or `::` follows begins a statement, as a labeled loop `name: while ...`.
        if (next == ":" && name.kind == token_kind::identifier && !omitted &&
            position + 2 < tokens.size()) {
            const auto& type = tokens[position + 2];
            const auto& after = tokens[std::min(position + 3, tokens.size() - 1)].text;
            if (type.text == "&" || type.text == "&&") {
                diagnostics.push_back({"cpp1-reference-type", diagnostic_severity::error,
                                       type.span,
                                       "'" + type.text + "' before a type is a Cpp1 reference; "
                                       "Cpp2 types have no references - use a passing style "
                                       "such as 'inout' instead"});
                continue;
            }
            if (!type.escaped_identifier && type.text != "namespace" &&
                std::ranges::find(parser_detail::statement_keywords, type.text) !=
                    parser_detail::statement_keywords.end() &&
                (parentheses > 0 || after == "=" || after == ";" || after == "::")) {
                diagnostics.push_back({"keyword-type", diagnostic_severity::error, type.span,
                                       "'" + type.text + "' is a keyword, not a type"});
                continue;
            }
            // `X: class = { }` and `E: enum class { }`: a Cpp1 class-key before a body.
            // A type that Cpp2 names `class` is initialized by a list, `c: class = ();`.
            const auto is_class_key = !type.escaped_identifier &&
                (type.text == "class" || type.text == "struct" || type.text == "union" ||
                 type.text == "enum");
            const auto body = position + 4 < tokens.size() && tokens[position + 4].text == "{";
            if (parentheses == 0 && is_class_key &&
                ((after == "=" && body) || after == "{" || after == ":" ||
                 (type.text == "enum" && (after == "class" || after == "struct")))) {
                diagnostics.push_back({"cpp1-declaration", diagnostic_severity::error,
                    type.span,
                    type.text == "enum"
                        ? "to define an enumeration " + name.text + ", write '" + name.text +
                              ": @enum type = { /* enumerators */ }'"
                    : type.text == "union"
                        ? "to define a union " + name.text + ", write '" + name.text +
                              ": @union type = { /* alternatives */ }'"
                        : "to define a type " + name.text + ", write '" + name.text +
                              ": type = { /* body */ }'"});
                continue;
            }
        }
        // `x: constexpr int` and `-> inline int`: a Cpp1 specifier where a type
        // begins, before the type's name or `*`.
        if (((next == ":" && name.kind == token_kind::identifier && !omitted) ||
             name.text == "->") &&
            position + 3 < tokens.size()) {
            const auto& word = tokens[position + (name.text == "->" ? 1 : 2)];
            const auto& type = tokens[position + (name.text == "->" ? 2 : 3)];
            static constexpr auto specifiers = std::array<std::string_view, 9>{
                "constexpr", "consteval", "constinit", "static", "inline", "extern", "mutable",
                "thread_local", "register"};
            if (!word.escaped_identifier &&
                std::find(specifiers.begin(), specifiers.end(), word.text) != specifiers.end() &&
                (type.kind == token_kind::identifier || type.text == "*")) {
                diagnostics.push_back({"cpp1-specifier", diagnostic_severity::error, word.span,
                    word.text.starts_with("const")
                        ? "'" + word.text + "' is not Cpp2 - '==' declares a compile-time "
                          "constant or function, as 'x: int == 1;'"
                    : word.text == "static"
                        ? std::string{"'static' is written before the name of a function-local "
                                      "object, as 'static x: int = 0;'"}
                        : "'" + word.text + "' is a Cpp1 specifier, which a Cpp2 declaration "
                          "does not take"});
                continue;
            }
        }
        if (next == ":" && name.kind == token_kind::identifier && !omitted &&
            position + 2 < tokens.size() &&
            (passing_style() || cannot_follow_declaration_colon(
                                       tokens[position + 2],
                                       tokens[std::min(position + 3, tokens.size() - 1)]))) {
            const auto& word = tokens[position + 2].text;
            diagnostics.push_back({
                "unexpected-type-token", diagnostic_severity::error, tokens[position + 2].span,
                passing_style()
                    ? "'" + word + "' is a passing style, written before a parameter's name, as '" +
                          word + " " + name.text + ": T'; other objects are not references"
                    : word == "pre" || word == "post"
                    ? "'" + word + "' is out of order - a function's parameters are followed "
                      "by 'throws', then '->' and the return type, then the contracts"
                    : "expected a type, not '" + word + "'"});
        }
        if (position != 0 && tokens[position - 1].text == ":") continue;
        // An operator name declares only a function: its `:` begins a
        // signature, after any template parameters.
        if ((next == ":" || next == ":=") && is_operator_name(name)) {
            auto signature = position + 2;
            if (next == ":" && signature < tokens.size() && tokens[signature].text == "<") {
                signature = parser_detail::angle_close(tokens, signature, tokens.size())
                    .value_or(tokens.size()) + 1;
            }
            if (next == ":=" || signature >= tokens.size() || tokens[signature].text != "(") {
                diagnostics.push_back({
                    "operator-name", diagnostic_severity::error, name.span,
                    "'" + name.text + "' can only be the name of a function"});
                continue;
            }
        }
        // `inout x := y;` declares a statement's object outside a parameter list.
        if ((next == ":" || next == ":=") && name.kind == token_kind::identifier &&
            parentheses == 0 && position != 0 && is_style(tokens[position - 1]) &&
            (position == 1 || tokens[position - 2].text == ";" ||
             tokens[position - 2].text == "{" || tokens[position - 2].text == "}")) {
            const auto& word = tokens[position - 1].text;
            diagnostics.push_back({
                "unexpected-type-token", diagnostic_severity::error, tokens[position - 1].span,
                "'" + word + "' is a passing style, written only before a parameter's name; "
                "other objects are not references"});
            continue;
        }
        // A Cpp1 keyword that is not a Cpp2 keyword and has no `cpp2_`
        // spelling cannot be declared; one after `operator`, as in
        // `operator *int` or `operator implicit bool`, is the parser's
        // `conversion-function`.
        const auto after_operator = [&](std::size_t back) {
            if (position < back) return false;
            const auto& text = tokens[position - back].text;
            return text.starts_with("operator") &&
                (text.size() == 8 || !detail::is_identifier_continue(text[8]));
        };
        if ((next == ":" || next == ":=") && name.kind == token_kind::identifier &&
            is_cpp1_reserved_name(name.text) && !is_escapable_cpp1_name(name.text) &&
            !after_operator(1) && !after_operator(2)) {
            diagnostics.push_back({
                "cpp1-keyword-name", diagnostic_severity::error, name.span,
                "'" + name.text + "' is a Cpp1 keyword, so it cannot be declared as a name"});
            continue;
        }
        if ((next == ":" || next == ":=") && name.text == "that" &&
            (name.escaped_identifier || (name.kind == token_kind::keyword && parentheses == 0))) {
            diagnostics.push_back({
                "cpp1-keyword-name", diagnostic_severity::error, name.span,
                "'that' names the source object of a copy or move, so it cannot be declared "
                "as a name"});
            continue;
        }
        // A fundamental type alias is a keyword, unless escaped.
        if ((next == ":" || next == ":=") && name.kind == token_kind::identifier &&
            !name.escaped_identifier && is_fundamental_type_keyword(name.text)) {
            diagnostics.push_back({
                "cpp1-keyword-name", diagnostic_severity::error, name.span,
                "'" + name.text + "' is a fundamental type, so it cannot be declared as a name"});
            continue;
        }
        if (name.kind != token_kind::identifier || name.text.find("::") == std::string::npos ||
            name.text.ends_with("::") || (next != ":" && next != ":=") ||
            (position != 0 && tokens[position - 1].text == "operator")) {
            continue;
        }
        diagnostics.push_back({
            "qualified-declaration-name", diagnostic_severity::error, name.span,
            "a declaration declares an unqualified name, not '" + name.text + "'"});
    }
}

// `post(r: r >= 0)`: a contract is a condition, not a declaration.
auto validate_contract_condition(const token_list& tokens,
                                 std::vector<diagnostic>& diagnostics) -> void {
    for (auto position = std::size_t{0}; position + 1 < tokens.size(); ++position) {
        const auto& word = tokens[position].text;
        // `[[pre: x > 0]]`: a contract in the form of an attribute.
        if (word == "[" && position + 3 < tokens.size() && tokens[position + 1].text == "[" &&
            (tokens[position + 2].text == "pre" || tokens[position + 2].text == "post" ||
             tokens[position + 2].text == "assert") &&
            tokens[position + 3].text == ":") {
            const auto& kind = tokens[position + 2].text;
            diagnostics.push_back({
                "invalid-contract", diagnostic_severity::error, tokens[position].span,
                "a contract is written '" + kind + "(condition)', not '[[" + kind +
                    ": condition]]'"});
            continue;
        }
        if (word != "pre" && word != "post") continue;
        auto open = position + 1;
        if (tokens[open].text == "<") {
            open = parser_detail::angle_close(tokens, open, tokens.size()).value_or(open) + 1;
        }
        if (open >= tokens.size() || tokens[open].text != "(" ||
            !parser_detail::bracket_close(tokens, open, tokens.size())) {
            continue;
        }
        const auto at = top_level_end(tokens, open + 1, {":", ")"});
        if (at >= tokens.size() || tokens[at].text != ":" ||
            tokens[at - 1].kind != token_kind::identifier) {
            continue;
        }
        diagnostics.push_back({
            "contract-declaration", diagnostic_severity::error, tokens[at].span,
            "expected ')' at the end of the contract"});
    }
}

namespace {

// How a token nests the tokens around it, for `nesting_depth_error`.
enum class nesting_role : std::uint8_t {
    none,
    // A postfix operator, `is` or `as`: it nests the operand before it.
    postfix,
    // An assignment, `else`, the `:` of a function expression or typed value,
    // or a `const` of a type: it nests what follows it.
    wrap,
    // A `..<` or `..=`: it nests what follows it a full level.
    range,
    // A binary operator, which ends the operand before it.
    binary,
};

// The first token of `tokens`, whose depth in chain links starts at `base`,
// nested deeper than `max_nesting_depth` levels of `chain_links_per_level`
// links. Each bracket, template argument list and string interpolation is a
// level for the tokens inside it. Within each bracket, a part between `,` and
// `;`, or a statement ended by its `}`, is nested a level for each `range`
// token in it and a link for each `wrap` token, and each operand between
// binary operators a link for each `postfix` token and each `::` in it, as the
// parse nests them.
auto nesting_depth_error(const token_list& tokens, int base) -> std::optional<diagnostic> {
    const auto size = tokens.size();
    const auto lists = parser_detail::template_argument_closes(tokens);
    auto list_closes = std::vector<bool>(size);
    for (const auto& close : lists) {
        if (close) list_closes[*close] = true;
    }
    const auto text = [&](std::size_t at) -> std::string_view {
        return at < size ? std::string_view{tokens[at].text} : std::string_view{};
    };
    auto roles = std::vector<nesting_role>(size);
    // `const` is part of a type, as in `* const * int`.
    const auto is_value = [&](std::size_t at) {
        return is_operand(tokens[at]) && !is_word(tokens[at], "const");
    };
    const auto ends_operand = [&](std::size_t at) {
        const auto word = text(at);
        return is_value(at) || list_closes[at] || roles[at] == nesting_role::postfix ||
            word == ")" || word == "]" || word == "}";
    };
    const auto starts_operand = [&](std::size_t at) {
        if (at >= size) return false;
        const auto word = text(at);
        return is_value(at) || word == "::" || word == ":" || word == "!" ||
            (word == "(" && text(at + 1) != ")");
    };
    // A bracket whose close is followed by a postfix operator applies one. A `{`
    // after a `}` begins a block.
    const auto continues = [&](std::size_t at) {
        if (at >= size) return false;
        const auto word = text(at);
        return word == "(" || word == "[" || word == "." || word == "++" ||
            word == "--" || word == "..." || word == "$" || word == "?" || word == "~" ||
            word == "*" || word == "&" || is_word(tokens[at], "is") || is_word(tokens[at], "as");
    };
    static constexpr auto binary_operators = std::array<std::string_view, 17>{
        "+", "-", "/", "%", "<<", ">>", "<", ">", "<=", ">=", "==", "!=", "<=>", "&&", "||",
        "|", "^"};
    static constexpr auto assignment_operators = std::array<std::string_view, 12>{
        "=", ":=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="};
    const auto among = [](const auto& words, std::string_view word) {
        return std::find(words.begin(), words.end(), word) != words.end();
    };
    // The matching close of each `{`, to tell a braced argument list.
    auto brace_opens = std::vector<std::size_t>{};
    auto brace_close = std::vector<std::size_t>(size, size);
    for (auto at = std::size_t{0}; at < size; ++at) {
        if (text(at) == "{") brace_opens.push_back(at);
        else if (text(at) == "}" && !brace_opens.empty()) {
            brace_close[brace_opens.back()] = at;
            brace_opens.pop_back();
        }
    }
    for (auto at = std::size_t{0}; at < size; ++at) {
        const auto& value = tokens[at];
        const auto word = text(at);
        const auto after_operand = at != 0 && ends_operand(at - 1);
        auto& role = roles[at];
        if (word == "." && text(at + 1) == "." && (text(at + 2) == "<" || text(at + 2) == "=")) {
            roles[at + 2] = nesting_role::range;
            at += 2;
        }
        else if (word == "(" || word == "[") {
            if (after_operand) role = nesting_role::postfix;
        }
        else if (word == "{") {
            if (after_operand && text(at - 1) != "}" && continues(brace_close[at] + 1)) {
                role = nesting_role::postfix;
            }
        }
        else if (word == "*" || word == "&" || value.kind == token_kind::pointer_dereference) {
            const auto left = value.kind == token_kind::pointer_dereference || after_operand;
            role = left && starts_operand(at + 1) ? nesting_role::binary : nesting_role::postfix;
        }
        else if (word == "." || word == "++" || word == "--" || word == "..." || word == "$" ||
                 word == "?" || word == "~" || is_word(value, "is") || is_word(value, "as")) {
            role = nesting_role::postfix;
        }
        else if (among(assignment_operators, word) || is_word(value, "else") ||
                 is_word(value, "const") ||
                 (word == ":" && !(at != 0 && (tokens[at - 1].kind == token_kind::identifier ||
                                               tokens[at - 1].kind == token_kind::keyword)))) {
            role = nesting_role::wrap;
        }
        else if (among(binary_operators, word) && !list_closes[at] &&
                 !((word == "-" || word == "+") && !after_operand) &&
                 !(word == "<" && lists[at])) {
            role = nesting_role::binary;
        }
    }
    // Each open bracket: its close when it is a template argument list, and the
    // depth of the tokens directly inside it before their own nesting.
    struct level final {
        std::optional<std::size_t> list_close;
        int depth = 0;
        std::size_t part = 0;
        std::size_t operand = 0;
    };
    // The `::`s of a token, each of which nests what it qualifies a link, as a
    // `.` does; a qualified name is one token.
    const auto qualifiers = [&](std::size_t at) {
        const auto kind = tokens[at].kind;
        if (kind == token_kind::integer_literal || kind == token_kind::string_literal ||
            kind == token_kind::character_literal) {
            return 0;
        }
        auto count = 0;
        for (auto found = text(at).find("::"); found != std::string_view::npos;
             found = text(at).find("::", found + 2)) {
            ++count;
        }
        return count;
    };
    // The `wrap` and `postfix` counts of each part and operand, in two passes.
    auto wraps = std::vector<int>{0};
    auto postfixes = std::vector<int>{0};
    for (auto pass = 0; pass < 2; ++pass) {
        auto levels = std::vector<level>{{std::nullopt, base, 0, 0}};
        auto parts = std::size_t{0};
        auto operands = std::size_t{0};
        const auto new_part = [&] {
            levels.back().part = ++parts;
            levels.back().operand = ++operands;
            if (pass == 0) {
                wraps.push_back(0);
                postfixes.push_back(0);
            }
        };
        const auto new_operand = [&] {
            levels.back().operand = ++operands;
            if (pass == 0) postfixes.push_back(0);
        };
        for (auto at = std::size_t{0}; at < size; ++at) {
            const auto word = text(at);
            const auto& current = levels.back();
            const auto depth = current.depth + wraps[current.part] + postfixes[current.operand];
            if (pass == 0) {
                if (roles[at] == nesting_role::wrap) ++wraps[current.part];
                else if (roles[at] == nesting_role::range) {
                    wraps[current.part] += chain_links_per_level;
                }
                else if (roles[at] == nesting_role::postfix) ++postfixes[current.operand];
                postfixes[current.operand] += qualifiers(at);
            }
            else {
                if (depth > max_nesting_depth * chain_links_per_level) {
                    return diagnostic{
                        "nesting-too-deep", diagnostic_severity::error, tokens[at].span,
                        "brackets, template argument lists, chained operators and else-if "
                        "chains are nested more than " + std::to_string(max_nesting_depth) +
                        " levels deep (each link of an operator or else-if chain is 1/" +
                        std::to_string(chain_links_per_level) + " level)"};
                }
                if (tokens[at].kind == token_kind::string_literal) {
                    for (const auto& part : parser_detail::interpolation_tokens(tokens[at])) {
                        if (auto found = nesting_depth_error(part, depth + chain_links_per_level)) return found;
                    }
                }
            }
            if (word == "(" || word == "[" || word == "{" || (word == "<" && lists[at])) {
                levels.push_back({word == "<" ? lists[at] : std::nullopt,
                                  depth + chain_links_per_level, 0, 0});
                new_part();
                continue;
            }
            if (word == ")" || word == "]" || word == "}") {
                while (levels.size() > 1 && levels.back().list_close) levels.pop_back();
                if (levels.size() > 1) levels.pop_back();
                // A block ends its statement unless `else` or a postfix operator follows.
                if (word == "}" && at + 1 < size && !continues(at + 1) &&
                    !is_word(tokens[at + 1], "else") &&
                    (tokens[at + 1].kind != token_kind::punctuation)) {
                    new_part();
                }
                continue;
            }
            while (levels.size() > 1 && levels.back().list_close == at) levels.pop_back();
            if (word == "," || word == ";") new_part();
            else if (roles[at] == nesting_role::binary || roles[at] == nesting_role::wrap ||
                     roles[at] == nesting_role::range) {
                new_operand();
            }
        }
    }
    return std::nullopt;
}

}

auto validate_nesting_depth(const token_list& tokens) -> std::optional<diagnostic> {
    return nesting_depth_error(tokens, 0);
}

auto validate_preprocessor(const source_text& source) -> std::vector<diagnostic> {
    auto diagnostics = std::vector<diagnostic>{};
    // One entry per open #if, after the file-level entry; true once its #else is seen.
    auto seen_else = std::vector<bool>{false};
    const auto& lines = source.lines();
    for (auto index = std::size_t{0}; index < lines.size(); ++index) {
        const auto directive = directive_name(source, index);
        if (directive.empty()) continue;
        const auto add = [&](std::string message) {
            const auto line = static_cast<std::uint32_t>(index + 1);
            const auto column = lines[index].code_offset + 1;
            diagnostics.push_back({"unmatched-preprocessor", diagnostic_severity::error,
                                   {{line, column}, {line, column}}, std::move(message)});
        };
        if (directive == "if" || directive == "ifdef" || directive == "ifndef") {
            seen_else.push_back(false);
        }
        else if (directive == "else") {
            if (seen_else.size() < 2) add("#else does not match a prior #if");
            else if (seen_else.back()) add("#else already encountered for this #if");
            else seen_else.back() = true;
        }
        else if (directive == "endif") {
            if (seen_else.size() < 2) add("#endif does not match a prior #if");
            else seen_else.pop_back();
        }
    }
    return diagnostics;
}

namespace {

// Whether `text` begins with a name and a `:`, as a Cpp2 declaration does and
// no Cpp1 code after a namespace-scope declaration does.
auto begins_declaration_name(std::string_view text) -> bool {
    const auto identifier = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    auto at = std::size_t{0};
    if (at == text.size() || !(std::isalpha(static_cast<unsigned char>(text[at])) || text[at] == '_')) {
        return false;
    }
    while (at < text.size() && identifier(text[at])) ++at;
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) ++at;
    return at < text.size() && text[at] == ':' && (at + 1 == text.size() || text[at + 1] != ':');
}

// The span of the Cpp1 token at byte `at` of line `index` (from 0), `text`: a
// literal, a word or one character.
auto token_span_at(std::string_view text, std::size_t index, std::size_t at) -> source_span {
    auto end = detail::lexeme_at(text, at).end;
    if (end <= at) {
        end = at + 1;
        if (detail::is_identifier_continue(text[at])) {
            while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
        }
    }
    const auto line = static_cast<std::uint32_t>(index + 1);
    return {{line, static_cast<std::uint32_t>(at + 1)}, {line, static_cast<std::uint32_t>(end + 1)}};
}

}

auto validate_cpp1_braces(const source_text& source) -> std::vector<diagnostic> {
    auto diagnostics = std::vector<diagnostic>{};
    auto depth = 0;
    // The `{` that opens depth 1, which a line of Cpp2 code cannot follow.
    auto outermost = source_position{};
    auto scanner = detail::line_scanner{};
    const auto& lines = source.lines();
    for (auto index = std::size_t{0}; index < lines.size(); ++index) {
        const auto& text = lines[index].text;
        const auto cpp1 = lines[index].category == source_category::cpp1 &&
            !lines[index].in_later_branch;
        // Where each namespace-scope declaration of the line ends.
        auto ends = std::vector<std::size_t>{};
        scanner.scan(text, [&](std::size_t column, std::size_t, detail::lexeme_kind kind) {
            if (!cpp1 || kind != detail::lexeme_kind::none) return;
            if (text[column] == ';' && depth == 0) ends.push_back(column + 1);
            if (text[column] == '}' && depth == 1) ends.push_back(column + 1);
            if (text[column] == '{' && ++depth == 1) {
                outermost = {static_cast<std::uint32_t>(index + 1),
                             static_cast<std::uint32_t>(column + 1)};
            }
            else if (text[column] == '}' && --depth < 0) {
                const auto line = static_cast<std::uint32_t>(index + 1);
                const auto at = static_cast<std::uint32_t>(column + 1);
                diagnostics.push_back({"unmatched-close-brace", diagnostic_severity::error,
                                       {{line, at}, {line, at + 1}},
                                       "closing } does not match a prior {"});
                depth = 0;
            }
        });
        // `int b = 2; g: () -> int = 2;`: Cpp2 code after a Cpp1 declaration
        // on its line is copied as Cpp1.
        for (const auto end : ends) {
            const auto at = text.find_first_not_of(" \t", end);
            if (at == std::string_view::npos || !begins_declaration_name(text.substr(at))) continue;
            diagnostics.push_back({"cpp2-after-cpp1", diagnostic_severity::error,
                                   token_span_at(text, index, at),
                                   "a Cpp2 declaration after Cpp1 code on its line is read as Cpp1 "
                                   "- a Cpp2 declaration begins a line of its own"});
            break;
        }
    }
    if (depth > 0) {
        diagnostics.push_back({"unterminated-block", diagnostic_severity::error,
                               {outermost, {outermost.line, outermost.column + 1}},
                               parser_detail::unclosed_brace_message(outermost.line)});
    }
    return diagnostics;
}

namespace {

// Whether `code` ends in an attribute written as a call: `alignas(8)`,
// `__attribute__((weak))` or `__declspec(dllexport)`.
auto ends_with_attribute_call(std::string_view code) -> bool {
    if (!code.ends_with(')')) return false;
    auto depth = 0;
    auto at = code.size();
    while (at > 0) {
        const auto c = code[--at];
        if (c == ')') ++depth;
        else if (c == '(' && --depth == 0) break;
    }
    if (depth != 0) return false;
    code = code.substr(0, at);
    while (code.ends_with(' ')) code.remove_suffix(1);
    const auto begin = code.find_last_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
    const auto word = code.substr(begin == std::string_view::npos ? 0 : begin + 1);
    return word == "alignas" || word == "__attribute__" || word == "__declspec";
}

// Whether `code` ends in a template header or a requires-clause:
// `template <typename T>` or `requires (sizeof(T) > 1)`.
// The end of the template header `template <...>` that begins `code`, or npos.
auto template_head_end(std::string_view code) -> std::size_t {
    if (!code.starts_with("template")) return std::string_view::npos;
    auto at = code.find_first_not_of(' ', 8);
    if (at == std::string_view::npos || code[at] != '<') return std::string_view::npos;
    for (auto depth = 0; at < code.size(); ++at) {
        depth += code[at] == '<' ? 1 : code[at] == '>' ? -1 : 0;
        if (depth == 0) return at + 1;
    }
    return std::string_view::npos;
}

auto ends_with_template_head(std::string_view code) -> bool {
    if (code.ends_with('>')) return true;
    const auto last = code.find_last_of(";{}");
    code = code.substr(last == std::string_view::npos ? 0 : last + 1);
    for (auto at = code.find("requires"); at != std::string_view::npos;
         at = code.find("requires", at + 1)) {
        const auto word = [&](std::size_t i) {
            return std::isalnum(static_cast<unsigned char>(code[i])) || code[i] == '_';
        };
        if ((at == 0 || !word(at - 1)) && (at + 8 == code.size() || !word(at + 8))) return true;
    }
    return false;
}

}

auto validate_cpp1_line_ends(const source_text& source) -> std::vector<diagnostic> {
    auto diagnostics = std::vector<diagnostic>{};
    auto scanner = detail::line_scanner{};
    // The code of the last Cpp1 code line, with a literal as `"` and a space
    // for what separates two lexemes, and the span of its first token.
    auto code = std::string{};
    auto begin = source_span{};
    const auto& lines = source.lines();
    for (auto index = std::size_t{0}; index < lines.size(); ++index) {
        const auto& line = lines[index];
        auto line_code = std::string{};
        auto first = std::size_t{0};
        auto previous_end = std::size_t{0};
        scanner.scan(line.text, [&](std::size_t at, std::size_t end, detail::lexeme_kind kind) {
            if (line_code.empty()) first = at;
            else if (at > previous_end) line_code += ' ';
            line_code += kind == detail::lexeme_kind::none ? line.text[at] : '"';
            previous_end = end;
        });
        if (line_code.empty()) continue;
        // `template <typename T> f: () = ...` on one Cpp1 line.
        const auto head_end = line.category == source_category::cpp1 && !line.nested
            ? template_head_end(line_code) : std::string_view::npos;
        if (head_end != std::string_view::npos &&
            begins_declaration_name(std::string_view{line_code}.substr(
                std::min(line_code.find_first_not_of(' ', head_end), line_code.size())))) {
            diagnostics.push_back({"cpp1-specifier", diagnostic_severity::error,
                                   token_span_at(line.text, index, first),
                                   "a Cpp1 template header does not apply to the Cpp2 "
                                   "declaration after it - a Cpp2 template declares its "
                                   "parameters after its name, as `f: <T> () = ...`"});
        }
        // `template <typename T>` before `f: () = ...`, where the Cpp2 line
        // after a `>` continues the Cpp1 line.
        else if (!code.empty() && ends_with_template_head(code) &&
            (line.category == source_category::cpp2 ||
             (line.category == source_category::cpp1 && !line.nested &&
              begins_declaration_name(std::string_view{line.text}.substr(first))))) {
            diagnostics.push_back({"cpp1-specifier", diagnostic_severity::error, begin,
                                   "a Cpp1 template header or requires-clause ends this line, "
                                   "and does not apply to the Cpp2 declaration after it - a "
                                   "Cpp2 template declares its parameters after its name, as "
                                   "`f: <T> () = ...`"});
        }
        else if (line.category == source_category::cpp2 && !code.empty()) {
            const auto word_begin = code.find_last_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
            const auto word = std::string_view{code}.substr(
                word_begin == std::string::npos ? 0 : word_begin + 1);
            constexpr auto specifiers = std::array<std::string_view, 14>{
                "static", "inline", "extern", "export", "constexpr", "consteval", "constinit",
                "thread_local", "virtual", "explicit", "friend", "mutable", "register", "typedef"};
            if (code.ends_with("]]") || code.ends_with("extern \"") ||
                std::ranges::find(specifiers, word) != specifiers.end() ||
                ends_with_attribute_call(code)) {
                diagnostics.push_back({"cpp1-specifier", diagnostic_severity::error, begin,
                                       "a Cpp1 attribute or specifier ends this line, so it "
                                       "applies to the next Cpp1 declaration, not to the Cpp2 "
                                       "declaration after it"});
            }
        }
        code = line.category == source_category::cpp1 ? line_code : std::string{};
        begin = token_span_at(line.text, index, first);
    }
    return diagnostics;
}

auto validate_expression(const token_list& tokens, const experiment_set& experiments,
                         std::vector<diagnostic>& diagnostics) -> void;

// Whether the string literal at `index` initializes a `regex` or `regex_*` member of an
// `@regex` type, `regex := "..."` or `regex: T = "..."`, which holds a pattern.
auto initializes_regex_member(const token_list& tokens, std::size_t index) -> bool {
    auto at = index;
    while (at != 0 && tokens[at - 1].kind == token_kind::string_literal) --at;
    if (at == 0 || (tokens[at - 1].text != ":=" && tokens[at - 1].text != "=")) return false;
    auto name = at - 1;
    while (name != 0 && tokens[name].text != ":=" && tokens[name].text != ":" &&
           tokens[name].text != ";" && tokens[name].text != "{") {
        --name;
    }
    if (name == 0 || (tokens[name].text != ":=" && tokens[name].text != ":")) return false;
    --name;
    if (name == 0 || !is_regex_member_name(tokens[name].text) ||
        (tokens[name - 1].text != "{" && tokens[name - 1].text != ";" &&
         tokens[name - 1].text != "}")) {
        return false;
    }
    // The `{` of the type's body.
    auto open = name;
    for (auto depth = 0; open != 0; --open) {
        const auto& text = tokens[open - 1].text;
        if (text == "}" || text == ")" || text == "]") ++depth;
        else if (text == "{" || text == "(" || text == "[") {
            if (depth == 0) break;
            --depth;
        }
    }
    if (open < 3 || tokens[open - 1].text != "{" || tokens[open - 2].text != "=" ||
        tokens[open - 3].text != "type") {
        return false;
    }
    // `: @m ... type = {`
    for (auto marker = open - 3; marker >= 2 && tokens[marker - 1].text != ":"; --marker) {
        if (tokens[marker - 1].text == "regex" && tokens[marker - 2].text == "@") return true;
    }
    return false;
}

// An interpolation's expression is checked as an expression outside a string.
// `source` spells the tokens when they are the file's.
auto validate_interpolations(const token_list& tokens, const experiment_set& experiments,
                             std::vector<diagnostic>& diagnostics,
                             const source_text* source = nullptr) -> void {
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        const auto& value = tokens[index];
        if (value.kind != token_kind::string_literal) continue;
        // `@regex` reads the literal as a pattern, which cannot hold an interpolation.
        if (initializes_regex_member(tokens, index)) {
            const auto written = written_spelling(value, source);
            if (!parser_detail::interpolation_tokens(value, written).empty() ||
                detail::scan_interpolations(written.empty() ? value.text : written).unmatched !=
                    std::string_view::npos) {
                diagnostics.push_back({"regex-metafunction", diagnostic_severity::error, value.span,
                                       std::string{regex_interpolation_message}});
            }
            continue;
        }
        for (const auto& part : parser_detail::interpolation_tokens(value,
                 written_spelling(value, source))) {
            validate_expression(part, experiments, diagnostics);
        }
    }
}

// The checks of an expression outside a declaration: an interpolation's or a capture's.
auto validate_expression(const token_list& tokens, const experiment_set& experiments,
                         std::vector<diagnostic>& diagnostics) -> void {
    const auto try_operator = experiments.enabled("try-operator");
    const auto roles = roles_of(tokens, try_operator, experiments.enabled("type-operators"));
    validate_prefix_operators(tokens, roles, diagnostics);
    validate_is_as_chains(tokens, roles, diagnostics);
    validate_requires_as(tokens, roles, diagnostics);
    if (!try_operator) validate_conditional_operator(tokens, diagnostics);
    validate_pointer_to_member(tokens, diagnostics);
    validate_cpp1_words(tokens, diagnostics);
    validate_legacy_types(tokens, diagnostics);
    validate_template_arguments(tokens, roles.template_close, diagnostics);
    validate_function_type_colon(tokens, diagnostics);
    validate_typed_value_initializer(tokens, diagnostics);
    validate_inspect(tokens, experiments, diagnostics, true);
    validate_interpolations(tokens, experiments, diagnostics);
}

auto validate_cpp2(const token_list& tokens, const experiment_set& experiments,
                   const std::vector<function_expression>& expressions,
                   const source_text* source) -> std::vector<diagnostic> {
    auto diagnostics = std::vector<diagnostic>{};
    // The parser reports nesting that is too deep, and nothing else.
    if (validate_nesting_depth(tokens)) return diagnostics;
    const auto try_operator = experiments.enabled("try-operator");
    const auto roles = roles_of(tokens, try_operator, experiments.enabled("type-operators"));
    validate_mismatched_closers(tokens, diagnostics);
    validate_prefix_operators(tokens, roles, diagnostics);
    validate_is_as_chains(tokens, roles, diagnostics);
    validate_requires_as(tokens, roles, diagnostics);
    validate_metafunction_markers(tokens, roles, diagnostics);
    if (!try_operator) validate_conditional_operator(tokens, diagnostics);
    validate_pointer_to_member(tokens, diagnostics);
    validate_incomplete_statement(tokens, diagnostics);
    validate_contract_condition(tokens, diagnostics);
    validate_declaration_names(tokens, diagnostics);
    validate_captures(tokens, diagnostics, source);
    validate_cpp1_words(tokens, diagnostics);
    validate_legacy_types(tokens, diagnostics);
    validate_throw(tokens, diagnostics);
    validate_template_arguments(tokens, roles.template_close, diagnostics);
    validate_requires_parameters(tokens, diagnostics);
    validate_function_type_colon(tokens, diagnostics);
    validate_typed_value_initializer(tokens, diagnostics);
    validate_inspect(tokens, experiments, diagnostics);
    validate_interpolations(tokens, experiments, diagnostics, source);
    for (const auto& expression : expressions) {
        for (const auto& capture : expression.captures) {
            const auto captured = parser_detail::source_tokens(capture.expression);
            const auto reported = diagnostics.size();
            validate_expression(captured, experiments, diagnostics);
            // A capture's expression is one value, as an interpolation's is.
            if (source == nullptr || captured.empty() || diagnostics.size() != reported) continue;
            auto cursor = parser_detail::token_cursor{*source, captured, diagnostics, {},
                                                      nullptr, &experiments};
            static_cast<void>(cursor.diagnose_juxtaposition(
                cursor.expression(capture.expression.source(), captured.front().span.begin), 0,
                captured.size()));
        }
    }
    std::sort(diagnostics.begin(), diagnostics.end(), compare_by_source);
    return diagnostics;
}

}
