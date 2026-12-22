#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <cppfrontier/ast.hpp>
#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/expression.hpp>
#include <cppfrontier/options.hpp>
#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/source.hpp>
#include <cppfrontier/token.hpp>

#include "brackets.hpp"

namespace cppfrontier::parser_detail {

enum class using_parse_result : std::uint8_t { not_using, valid, invalid };

// The keywords that begin a statement, which name no type.
inline constexpr auto statement_keywords = std::array<std::string_view, 19>{
    "break", "case", "catch", "co_await", "co_return", "co_yield", "continue", "do", "else",
    "for", "goto", "if", "namespace", "return", "switch", "throw", "try", "using", "while"};

using detail::angle_close;
using detail::bracket_close;
using detail::bracket_open;

// How a `<` is read: in an expression, as a template argument list after a
// name when the tokens read as one; in a type, always as a list; in a
// declaration, as in a type up to a top-level `=`, then as in an expression.
// A `<` after `:` always begins a template parameter list.
enum class angle_rule : std::uint8_t { expression, type, declaration };

// The top-level `=` or `:=` in [begin, end) followed by nothing but `;`s, if any.
[[nodiscard]] auto empty_initializer(const token_list& tokens, std::size_t begin,
                                     std::size_t end) -> std::optional<std::size_t>;

// The first token of the postfix expression ending just before the capture
// `$` at `position`, or nullopt, under `experiments`.
[[nodiscard]] auto capture_begin(const token_list& tokens, std::size_t begin,
                                 std::size_t position, const experiment_set& experiments = {})
    -> std::optional<std::size_t>;

// Whether the `$` at `position` ends a postfix expression that already holds a
// capture, as in `x$.size()$`.
[[nodiscard]] auto follows_capture(const token_list& tokens, std::size_t position) -> bool;

// The message for a `$` at `position` that captures no expression: one after
// the type-id of an `is` or `as`, as in `x is k$`, says so.
[[nodiscard]] auto invalid_capture_message(const token_list& tokens, std::size_t begin,
                                           std::size_t position, std::string_view otherwise)
    -> std::string;

// `text` with each capture `x$` inside a string interpolation `(...)$`
// replaced by the name `capture` gives it, which is also told whether the
// interpolation expands the capture in a pack expansion and the offset in
// `text` where the captured expression is spelled.
[[nodiscard]] auto replace_interpolated_captures(
    std::string text,
    const std::function<std::string(const std::string&, bool, std::size_t)>& capture)
    -> std::string;

// The source position of the offset `offset` in the text of the string
// literal `value`, or where `value` begins when its text is not how the
// source spells it.
[[nodiscard]] auto literal_position(const token& value, std::size_t offset) -> source_position;

// The tokens of each interpolation's expression in the string literal `value`,
// without its format specification, at their source positions. `written` is
// how the source spells `value` when its text names function expressions.
[[nodiscard]] auto interpolation_tokens(const token& value, std::string_view written = {})
    -> std::vector<token_list>;

// The `$` of the first capture in an interpolation of the string literal
// `value`, also in a string literal there, or nullopt.
[[nodiscard]] auto interpolated_capture(const token& value) -> std::optional<source_span>;

// The repeated, invalid and nested captures in the interpolations of the string
// literal `value`, also in a string literal there, at their `$`; a nested
// capture is reported with `nested_message`.
[[nodiscard]] auto interpolated_capture_problems(const token& value,
                                                 std::string_view nested_message)
    -> std::vector<diagnostic>;

// The tokens of `text` at their source positions, or none when the text does
// not know where it begins.
[[nodiscard]] auto source_tokens(const parsed_expression& text) -> token_list;

// The `>` closing the template argument list opened at `open`, when the tokens
// read as one.
[[nodiscard]] auto template_argument_close(const token_list& tokens, std::size_t open)
    -> std::optional<std::size_t>;

// Whether the `type` at `position` marks the dependent type-id after it,
// `type T::x`, rather than beginning a type declaration or alias, or, with
// `type_operators`, a group, `type (A) | B`.
[[nodiscard]] auto is_type_marker(const token_list& tokens, std::size_t position,
                                  bool type_operators = false) -> bool;

// Whether the token at `position` is the keyword `type` that begins a type
// declaration or alias, not the marker of a type-id.
[[nodiscard]] auto is_type_kind(const token_list& tokens, std::size_t position) -> bool;

// Whether the `{` at `open` begins the requirements of a requires-expression,
// `requires { ... }` or `requires (parameters) { ... }`.
[[nodiscard]] auto is_requires_body(const token_list& tokens, std::size_t open) -> bool;

// The `>` closing the template argument list that each `<` of a token list
// begins, indexed by position, as `template_argument_closes` finds them.
using argument_closes = std::vector<std::optional<std::size_t>>;

// `template_argument_close` for every `<` in `tokens`, indexed by position.
[[nodiscard]] auto template_argument_closes(const token_list& tokens) -> argument_closes;

// The spelling of the token at an index of `tokens`, empty past the end.
template<class Tokens>
auto token_text(const Tokens& tokens) {
    return [&](std::size_t index) -> std::string_view {
        return index < tokens.size() ? std::string_view{tokens[index].text} : std::string_view{};
    };
}

// Whether no inspect alternative's pattern begins with `word`, as in `is is 1`.
inline auto ends_pattern(std::string_view word) noexcept -> bool {
    return word == "is" || word == "as" || word == "if" || word == "else" || word == "return" ||
        word == "while" || word == "for" || word == "do" || word == "break" || word == "continue";
}

// Whether `next` is the suffix of the string literal `previous`, as `s` in `"c"s`.
inline auto is_literal_suffix(const token& previous, const token& next) noexcept -> bool {
    return next.kind == token_kind::identifier && previous.kind == token_kind::string_literal &&
        previous.span.end.line == next.span.begin.line &&
        previous.span.end.column == next.span.begin.column;
}

inline auto is_literal_suffix(const expression_token& previous,
                              const expression_token& next) noexcept -> bool {
    return next.kind == expression_token_kind::identifier && next.leading.empty() &&
        previous.kind == expression_token_kind::string;
}

// The message for a `{` on `line` that no `}` closes.
inline auto unclosed_brace_message(std::uint32_t line) -> std::string {
    return "expected '}' to close the '{' on line " + std::to_string(line);
}

// The message for `form`, which is `kind` ("a statement") of the experiment
// `name` that is not enabled.
inline auto experiment_message(std::string_view form, std::string_view kind,
                               std::string_view name) -> std::string {
    return "'" + std::string{form} + "' is " + std::string{kind} + " of experiment '" +
        std::string{name} + "' - enable it with '-experiment=" + std::string{name} + "'";
}

// The source spelling of `value`, which keeps the escape of an escaped name.

inline auto written_text(const token& value) -> std::string {
    return value.escaped_identifier ? "__identifier__" + value.text : value.text;
}

inline auto written_text(const expression_token& value) -> std::string {
    return std::string{keyword_text(value)};
}

// The text of tokens [begin, end) separated by spaces, except that a
// literal's suffix stays attached.
template<class Tokens>
auto spaced_text(const Tokens& tokens, std::size_t begin, std::size_t end) -> std::string {
    auto result = std::string{};
    for (auto at = begin; at < end && at < tokens.size(); ++at) {
        const auto attached = at == begin || is_literal_suffix(tokens[at - 1], tokens[at]);
        result += (attached ? "" : " ") + written_text(tokens[at]);
    }
    return result;
}

// The end of the longest start of the pattern in [begin, end) after an
// inspect alternative's `is` that parses as a pattern, as in `is pattern = 0;`:
// `end` when all of it does and `begin` when none does.
template<class Tokens>
auto inspect_pattern_end(const Tokens& tokens, std::size_t begin, std::size_t end,
                         bool try_operator, bool comprehension) -> std::size_t {
    const auto parses = [&](std::size_t last) {
        return parse_inspect_alternative("is " + spaced_text(tokens, begin, last) + " = 0 ;",
                                         try_operator, comprehension)
            .has_value();
    };
    if (parses(end)) return end;
    for (auto last = end; --last > begin;) {
        if (parses(last)) return last;
    }
    return begin;
}

// Whether the token at an index of `tokens` is an operand.
template<class Tokens>
auto token_operand(const Tokens& tokens) {
    return [&](std::size_t index) {
        if (index >= tokens.size()) return false;
        const auto kind = tokens[index].kind;
        return (kind == token_kind::identifier || kind == token_kind::integer_literal ||
                kind == token_kind::string_literal || kind == token_kind::character_literal) &&
            (tokens[index].escaped_identifier || !detail::is_statement_word(tokens[index].text));
    };
}

// Whether the `<` at `open` follows a name that a `:` begins, as in
// `:std::array<` or `x: *const N::box<`, which is a type.
template<class Tokens>
auto follows_typed_name(const Tokens& tokens, std::size_t open) -> bool {
    if (open == 0 || tokens[open - 1].kind != token_kind::identifier) return false;
    auto at = open - 1;
    while (at > 1 && tokens[at - 1].text == "::" &&
           tokens[at - 2].kind == token_kind::identifier) {
        at -= 2;
    }
    while (at != 0 && (tokens[at - 1].text == "*" || tokens[at - 1].text == "const")) --at;
    return at != 0 && tokens[at - 1].text == ":";
}

// The `>` in [open, end) closing the template list that the `<` at `open`
// begins, read as in a type when `type` or after a `:` and a name, or nullopt
// when it begins none. `tokens` is a sequence of tokens such as a `token_list`;
// `closes`, when given, holds its `template_argument_closes`.
template<class Tokens>
auto template_list_close(const Tokens& tokens, std::size_t open, std::size_t end, bool type,
                         const argument_closes* closes = nullptr)
    -> std::optional<std::size_t> {
    if (type || (open != 0 && tokens[open - 1].text == ":") || follows_typed_name(tokens, open)) {
        return angle_close(tokens, open, end);
    }
    // A contextual word, as `next` in `w.next<int>()`, may name a template.
    if (open == 0 || !is_declaration_name(tokens[open - 1])) return std::nullopt;
    const auto close = closes != nullptr ? (*closes)[open]
        : detail::template_argument_close(token_text(tokens), token_operand(tokens), open,
                                          tokens.size());
    return close && *close < end ? close : std::nullopt;
}

// The first position in [begin, end) outside brackets and template lists at
// which `stop(position)` holds or a closer leaves the range, else `end`; see
// `detail::find_top_level`. `closes`, when given, holds the tokens'
// `template_argument_closes`.
template<class Tokens, class Stop, class Unclosed = detail::ignore_unclosed>
auto find_top_level(const Tokens& tokens, std::size_t begin, std::size_t end,
                    angle_rule rule, Stop stop, Unclosed unclosed = {},
                    const argument_closes* closes = nullptr) -> std::size_t {
    auto type = rule != angle_rule::expression;
    return detail::find_top_level(tokens, begin, end,
        [&](std::size_t open) {
            return template_list_close(tokens, open, tokens.size(), type, closes);
        },
        [&](std::size_t position) {
            if (rule == angle_rule::declaration && tokens[position].text == "=") type = false;
            return stop(position);
        },
        unclosed);
}

// The `;` that ends a statement or value whose bracket at `open` is left open
// before `end`: the first `;` after it outside the brackets it holds, else the
// first `;` after it, else `end`.
template<class Tokens>
auto unclosed_end(const Tokens& tokens, std::size_t open, std::size_t end) -> std::size_t {
    const auto semicolon = find_top_level(tokens, open + 1, end, angle_rule::expression,
        [&](std::size_t at) { return std::string_view{tokens[at].text} == ";"; });
    if (semicolon < end && std::string_view{tokens[semicolon].text} == ";") return semicolon;
    auto first = open;
    while (first < end && std::string_view{tokens[first].text} != ";") ++first;
    return first;
}

// The `)` of the name list `(a, b)` at `begin` when `:=` or `:` follows it:
// the start of a destructuring declaration. Each name is a declaration name
// or `_`.
[[nodiscard]] auto destructuring_names_end(const token_list& tokens, std::size_t begin)
    -> std::optional<std::size_t>;

// The comma-separated ranges of [begin, end) outside brackets and template
// lists; `closes`, when given, holds the tokens' `template_argument_closes`.
[[nodiscard]] auto top_level_items(const token_list& tokens, std::size_t begin, std::size_t end,
                                   angle_rule rule = angle_rule::expression,
                                   const argument_closes* closes = nullptr)
    -> std::vector<std::pair<std::size_t, std::size_t>>;

[[nodiscard]] auto is_type_start(const token_list& tokens, std::size_t position) -> bool;

// Where the type-id starting at `begin` ends. With `type_operators`
// (experiment `type-operators`) a parenthesized operand may follow `|` or `&`.
[[nodiscard]] auto type_end(const token_list& tokens, std::size_t begin, std::size_t end,
                            bool type_operators = false) -> std::size_t;

// Where the type-id in [begin, end) ends by the type grammar: prefixes `*`
// and `const`, a name with template lists and `::` members, a function type,
// `decltype(...)`, `_ is C` or a fundamental type, then an optional `...`;
// a `>>` at `end` may close a list. With `type_operators` an operand may
// follow `|` or `&`.
[[nodiscard]] auto type_grammar_end(const token_list& tokens, std::size_t begin, std::size_t end,
                                    bool type_operators = false) -> std::size_t;

class token_cursor final {
public:
    token_cursor(const source_text& source, const token_list& tokens,
                 std::vector<diagnostic>& diagnostics, trace_sink trace,
                 const std::vector<source_replacement>* replacements = nullptr,
                 const experiment_set* experiments = nullptr);
    [[nodiscard]] auto experiment_enabled(experiment_id id) const noexcept -> bool;
    [[nodiscard]] auto token_at(std::size_t position) const -> const token&;
    // The expression `text`, parsed with the enabled experiments; `begin` is
    // where it begins when it is taken from the source as written.
    // `own` holds the text's own replacements of source text, ordered, as a
    // contract's captures, beside the function expressions'.
    [[nodiscard]] auto expression(std::string text,
                                  std::optional<source_position> begin = std::nullopt,
                                  const std::vector<source_replacement>& own = {}) const
        -> parsed_expression {
        auto result = parsed_expression{std::move(text), experiment_enabled("try-operator"),
                                        experiment_enabled("comprehension"),
                                        experiment_enabled("condition-bindings"), begin};
        if (begin) locate_rewritten(result, *begin, own);
        return result;
    }
    // Marks the tokens of `text`, which begins at `begin`, that stand for the
    // source text a replacement covers, a function expression's or one of `own`.
    auto locate_rewritten(parsed_expression& text, source_position begin,
                          const std::vector<source_replacement>& own = {}) const -> void;
    // The expression `name = value;`, or `name;` when `value` is empty. A
    // declared `not`, `is` or other word that an expression reads as an
    // operator or statement is written escaped, so that it is a name there.
    [[nodiscard]] auto initialization(std::string_view name, std::string_view value) const
        -> parsed_expression {
        const auto written = name == "not" || detail::is_statement_word(name)
            ? "__identifier__" + std::string{name} : std::string{name};
        return expression(value.empty() ? written + ";" : written + " = " + std::string{value} + ";");
    }
    [[nodiscard]] auto token_count() const noexcept -> std::size_t;
    // `parser_detail::find_top_level`, `top_level_items` and
    // `template_list_close` over the tokens, whose template argument lists
    // are found once.
    template<class Stop, class Unclosed = detail::ignore_unclosed>
    auto find_top_level(std::size_t begin, std::size_t end, angle_rule rule,
                        Stop stop, Unclosed unclosed = {}) const -> std::size_t {
        return parser_detail::find_top_level(*tokens_, begin, end, rule, stop, unclosed,
                                             &argument_closes_);
    }
    [[nodiscard]] auto top_level_items(std::size_t begin, std::size_t end,
                                       angle_rule rule = angle_rule::expression) const
        -> std::vector<std::pair<std::size_t, std::size_t>> {
        return parser_detail::top_level_items(*tokens_, begin, end, rule, &argument_closes_);
    }
    [[nodiscard]] auto template_list_close(std::size_t open, std::size_t end, bool type) const
        -> std::optional<std::size_t> {
        return parser_detail::template_list_close(*tokens_, open, end, type, &argument_closes_);
    }
    // Keeps the template argument lists found after a token that begins none,
    // such as the `=` of a split `:=`, is inserted into the tokens at `position`.
    auto token_inserted(std::size_t position) -> void;
    [[nodiscard]] auto trace_enabled() const noexcept -> bool;
    auto trace_event(std::string_view message) const -> void;
    [[nodiscard]] auto source_at(source_position begin, source_position end) const -> std::string;
    // The source text of `written`, as a diagnostic quotes it: a capture `x$`
    // that a function expression reads as `_0` is quoted as written.
    [[nodiscard]] auto quoted(const token& written) const -> std::string;
    [[nodiscard]] auto syntax_text(std::size_t begin, std::size_t end) const -> std::string;
    // Whether source text between the tokens of [begin, end], other than
    // whitespace and comments, is not a token, which the lexer has reported.
    [[nodiscard]] auto has_unlexed_text(std::size_t begin, std::size_t end) const -> bool;
    // The type-id written in tokens [begin, end); reports a misused type
    // operator, and a pack expansion `Ts...` unless it may be a `pack`.
    [[nodiscard]] auto syntax_type(std::size_t begin, std::size_t end, bool pack = false)
        -> type_id;
    // Reports a type that is a pack expansion `Ts...`.
    auto check_pack_type(const type_id& type) -> void;
    // Reports a parameter `name` whose type is a pack expansion.
    auto check_parameter_pack_type(const type_id& type, std::string_view name) -> void;
    // Reports the first token of [begin, end) after the type-id it begins.
    auto check_type_tokens(std::size_t begin, std::size_t end) -> void;
    // The options for `parse_type` under the enabled experiments.
    [[nodiscard]] auto type_options() const noexcept -> type_parse_options;
    // Reports an operand missing from a type operator anywhere in `type`, and
    // `&` where a type rather than a constraint is expected.
    auto check_type_operators(const type_id& type, bool constraint) -> void;
    // Reports the parts of the written type `type` that Cpp2 types do not
    // have: a `_` where Cpp1 has no `auto` (unless `placeholder`), a Cpp1
    // reference `T&` or `T&&`, and a function type with named returns.
    auto check_type_parts(const type_id& type, bool placeholder, bool top) -> void;
    [[nodiscard]] auto names_pack(source_span span) const -> bool;
    // A Cpp1 type in [begin, end) that ends in a declarator's `*`, `&`, `&&`,
    // `const` or `volatile`, as written and in its Cpp2 spelling.
    struct cpp1_declarator_spelling final {
        std::string written;
        std::string cpp2;
        bool reference = false;
    };
    [[nodiscard]] auto cpp1_declarator(std::size_t begin, std::size_t end) const
        -> std::optional<cpp1_declarator_spelling>;
    // Reports a type in [begin, end) that ends in a Cpp1 declarator.
    auto diagnose_cpp1_declarator(std::size_t begin, std::size_t end) -> bool;
    // Reports the Cpp1 declaration of an object or a function that begins
    // [begin, end), as `const int c = 1;`, `S* p;` or `int f() { }`, or the
    // `parameter` [begin, end), as `const std::string& s`, with its Cpp2
    // spelling, and returns the index of its name.
    auto diagnose_cpp1_declaration(std::size_t begin, std::size_t end, bool parameter = false)
        -> std::optional<std::size_t>;
    // Reports a parameter [begin, end) that is a fundamental type alone, as
    // `(i8)`, which has no name, or an escaped `this` or `that`, which is
    // not a name, and returns whether it is one.
    auto diagnose_type_as_parameter(std::size_t begin, std::size_t end) -> bool;
    // Reports a parameter declared with a function type, which declares a function.
    auto check_function_parameter(const type_id& type) -> void;
    // Reports the expression problems of the value template arguments in
    // `type`, written in tokens [begin, end).
    auto check_type_arguments(const type_id& type, std::size_t begin, std::size_t end) -> void;
    // Reports the problems of a declared type in the type alias target in
    // tokens [begin, end).
    auto check_alias_type(std::size_t begin, std::size_t end) -> void;
    // Reports a namespace alias target in tokens [begin, end) that is not a
    // namespace name.
    auto check_namespace_alias(std::size_t begin, std::size_t end) -> void;
    // The passing style a word spells; an escaped name spells none.
    [[nodiscard]] auto parameter_passing_style(const token& value) const
        -> std::optional<passing_style>;
    // A parameter named like a passing style is told to write `style` before
    // its name, `out` for a named return value.
    [[nodiscard]] auto parse_parameter_range(std::size_t begin, std::size_t end,
                                             parameter& output,
                                             std::string_view style = "in") -> bool;
    auto template_parameters(std::size_t& index,
                             std::vector<template_parameter>& output) -> bool;
    // Reports Cpp1 `auto` as the type of `name`, which Cpp2 writes as `replacement`.
    auto check_cpp1_auto(const type_id& type, std::string_view name,
                         std::string_view replacement) -> void;
    // Reports a `const` parameter type other than a `copy` one's, and a
    // deduced pointer `* _` passed `forward`.
    auto check_parameter_qualifiers(const parameter& value) -> void;
    // Reports a function, type or concept named `_`.
    auto add_wildcard_name_diagnostic(source_span name_span) -> void;
    // Reports an object named `_` whose type is deduced, as `_ := f();`.
    auto check_anonymous_object(std::string_view name, const type_id& type,
                                source_span name_span) -> void;
    // Reports, at `name`, an object initializer that is a block, the `{` at
    // `open` and braces holding a `;`, as in `x: int = { return 1; }`; returns
    // the index of its `}`. A braced list such as `{1, 2}` holds no `;`.
    auto diagnose_block_initializer(std::size_t open, source_span name)
        -> std::optional<std::size_t>;
    // Narrows [begin, end) to the expression inside grouping parentheses that
    // enclose all of it, as in `(x)` or `((x))`; a list, a fold, a pack
    // expansion `(xs...)`, a function expression and an argument such as
    // `(move x)` keep their parentheses.
    auto strip_grouping(std::size_t& begin, std::size_t& end) const -> void;
    // Reports a `,` in [begin, end) outside brackets and template argument
    // lists; returns whether there was one.
    auto diagnose_top_level_comma(std::size_t begin, std::size_t end,
                                  angle_rule rule = angle_rule::expression) -> bool;
    // Reports a declaration `xs...: T` of anything but a parameter, its name
    // at `name`; returns whether it is one.
    auto diagnose_pack_declaration(std::size_t name) -> bool;
    // Reports an access specifier at `index` before a declaration outside a
    // type; returns whether there was one.
    auto diagnose_misplaced_access(std::size_t index) -> bool;
    // Reports a Cpp1 specifier such as `virtual` or `constexpr` before a
    // Cpp2 declaration's name.
    auto diagnose_cpp1_specifier(std::size_t index) -> bool;
    // Reports the contract keyword `pre`, `post` or `assert` at `index` when
    // its condition follows without parentheses, as in `pre x > 0`.
    auto diagnose_unparenthesized_contract(std::size_t index) -> bool;
    // Reports the `throws` or contract at `index` after a declaration that is
    // not a function.
    auto diagnose_function_only(std::size_t index) -> bool;
    // Reports an initializer at `index` that begins with `assert(` or
    // `assert<`, a contract statement, as an initializer is a statement in
    // Cpp2's grammar, and a function's expression `body` that begins with a
    // statement keyword (`for` when it begins no for-comprehension), as a
    // function's statements are a block; returns whether there was one.
    auto diagnose_statement_initializer(std::size_t index, bool body = false) -> bool;
    // Reports the first problem in the expression `value` at its token in
    // [begin, end): an operand that directly follows another, as in `x y`, a
    // token that is part of no expression, or an assignment used as a value;
    // returns whether there was one. A `statement` may itself be an assignment,
    // and a `list` value may itself be a list `(a, b)`. With `bindings`,
    // `value` is an `if` or `while` condition, and receives the names that the
    // pattern tests among its top-level `&&` operands bind (experiment
    // `condition-bindings`); every other pattern test is reported.
    auto diagnose_juxtaposition(const parsed_expression& value, std::size_t begin,
                                std::size_t end, bool statement = false, bool list = false,
                                std::vector<statement::binding>* bindings = nullptr) -> bool;
    // The `as` of each `as name` binding parsed, whose `mixed-is-as` does not apply.
    [[nodiscard]] auto binding_operators() const noexcept -> const std::vector<source_span>& {
        return binding_operators_;
    }
    // Reports a for range in [begin, end) whose list holds a list, which gives
    // it no element type.
    auto diagnose_list_range(const parsed_expression& range, std::size_t begin, std::size_t end)
        -> bool;
    // The position in [begin, end) of the tree's token `index`, the expression
    // text of those tokens.
    [[nodiscard]] auto tree_token_position(const expression_text& tree, std::size_t index,
                                           std::size_t begin, std::size_t end) const
        -> std::optional<std::size_t>;
    // The first token in [begin, end) after the expression that begins at `begin`.
    [[nodiscard]] auto expression_end(std::size_t begin, std::size_t end) const -> std::size_t;
    // Parses the using-declaration or using-directive at `index` into `target`;
    // `pack` is set for a pack expansion `using Ts::f...;`.
    [[nodiscard]] auto using_declaration(std::size_t& index, std::string& target, bool& pack) const
        -> using_parse_result;
    // Reports the invalid using declaration whose `using` is at `index`.
    auto diagnose_invalid_using(std::size_t index) -> void;
    // Reports the pack using-declaration whose `using` is at `index`, outside a type.
    auto diagnose_pack_using(std::size_t index) -> void;
    // Parses the `<group, flags...>(condition, message)` after the contract
    // keyword at `index`, and moves `index` past it. `captures`, given for a
    // postcondition, receives each `x$` of the condition, which then reads its name.
    auto contract(std::size_t& index, contract_clause& output,
                  std::vector<function_contract::capture>* captures = nullptr) -> bool;
    // Reports a function expression in [begin, end) that extraction left in
    // place because it is incomplete.
    auto diagnose_incomplete_function_expression(std::size_t begin, std::size_t end) -> bool;
    [[nodiscard]] auto diagnostic_count() const noexcept -> std::size_t {
        return diagnostics_->size();
    }
    auto add_diagnostic(std::string_view code, diagnostic_severity severity,
                        source_span span, std::string_view message) -> void;
    // Whether the function body being parsed deduces its return type, so that
    // its `return (x);` drops the grouping parentheses; returns the previous value.
    auto set_deduced_return(bool value) noexcept -> bool {
        return std::exchange(deduced_return_, value);
    }
    [[nodiscard]] auto deduced_return() const noexcept -> bool { return deduced_return_; }
    // What `throw(e);` does in the function being parsed: experiment
    // `typed-throws` makes it return the error of a function declared
    // `throws(E)`, where a `try` block, whose handlers would not see it, may not.
    enum class throw_meaning : std::uint8_t { exception, error, error_in_try };
    auto set_throw_meaning(throw_meaning value) noexcept -> throw_meaning {
        return std::exchange(throw_meaning_, value);
    }
    [[nodiscard]] auto current_throw_meaning() const noexcept -> throw_meaning { return throw_meaning_; }
    // The `unsafe` blocks parsed so far, inside which pointer arithmetic on
    // an address is permitted, also in a function expression, which is
    // parsed after the block that holds it.
    auto add_unsafe_block(source_span span) -> void { unsafe_blocks_.push_back(span); }
    [[nodiscard]] auto in_unsafe_block(source_position at) const -> bool;

private:
    const source_text* source_;
    const token_list* tokens_;
    argument_closes argument_closes_;
    std::vector<diagnostic>* diagnostics_;
    trace_sink trace_;
    const std::vector<source_replacement>* replacements_;
    const experiment_set* experiments_;
    std::vector<source_span> binding_operators_;
    bool deduced_return_ = false;
    throw_meaning throw_meaning_ = throw_meaning::exception;
    std::vector<source_span> unsafe_blocks_;

    auto check_pattern_tests(const parsed_expression& value, std::size_t begin, std::size_t end,
                             std::vector<statement::binding>* bindings) -> void;
    auto check_typed_values(const parsed_expression& value, std::size_t begin, std::size_t end)
        -> void;
    // Reports the problems of the template arguments of each name in `value`,
    // as `check_type_arguments` does for a type's; returns whether there was one.
    auto check_template_arguments(const parsed_expression& value, std::size_t begin,
                                  std::size_t end) -> bool;
};

struct statement_parser final {
    token_cursor& context;
    const token_list& tokens;

    auto parse_block(std::vector<std::unique_ptr<statement>>& statements, std::size_t& index,
                     const token& terminating_token, std::size_t depth = 0,
                     bool single_statement = false) -> void;
};

class trace final {
public:
    explicit trace(std::string_view name, trace_sink sink);
    [[nodiscard]] auto enabled() const noexcept -> bool;
    auto event(std::string_view message) const -> void;

private:
    bool enabled_;
};

}
