#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <cppfrontier/source.hpp>

namespace cppfrontier {

enum class expression_token_kind { identifier, number, string, character, punctuation };

struct expression_token final {
    expression_token_kind kind = expression_token_kind::punctuation;
    std::string text;
    // The source text when it differs from `text`, as `not` for `!` or
    // `__identifier__is` for the name `is`.
    std::string spelling;
    // Whitespace and comments between the previous token and this one.
    std::string leading;
    // Where the token begins: lines after the first line of the text, and
    // the column offset in its line (from the start of the text on the first).
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    // The `type` marker of a type-id, `type T::x`: the word `type` before a
    // name, not after `.`, `..`, `->` or `::`. In a type, see `marks_type_id`.
    bool type_marker = false;
};

// The text that keyword and operator rules compare: an escaped name's
// spelling, so `__identifier__is` is a name, not `is`.
[[nodiscard]] inline auto keyword_text(const expression_token& value) -> std::string_view {
    return value.kind == expression_token_kind::identifier && !value.spelling.empty()
        ? std::string_view{value.spelling} : std::string_view{value.text};
}

enum class expression_kind {
    sequence,     // tokens that do not form one expression; parsed parts are children
    name,         // possibly qualified; template argument lists are children
    literal,
    group,        // `(items)`
    typed_value,  // `: type = value`; children are the type and the value
    call,         // children are the callee and the arguments; `op` is the open token
    subscript,
    member,       // children are the object and the member name
    postfix,      // `op` follows the operand
    prefix,       // operators precede the operand
    argument,     // `move x`, `out x`; `op` is the passing keyword
    binary,       // a chain of terms at one precedence level
    assignment,
    conditional,
    is_as,        // children are the operand and the type
    range,
    inspect,      // `op` is `inspect`; children are the subject, the result type and alternatives
    // `op` is `is` or `as`; children are the pattern and the value. An `is`
    // alternative with the `patterns` experiment's forms, `is T(a, _) | U as c
    // if g = value`, has the slots pattern, destructuring, a sequence of the
    // `|` patterns, binding, guard and value; an absent slot is an empty sequence.
    alternative,
    // `(pack op ...)`, `(... op pack)`, or `(a op ... op b)` where one of `a`
    // and `b` names a pack; `op` is `...`, and the operator is the tokens
    // between `...` and an operand. Children are the operands.
    fold,
    // `requires (parameters) { requirements }` or `requires { requirements }`;
    // children are the parameters, then the requirements.
    requires_expression,
    // A requires-expression parameter `passing? name: type`; `op` is the name
    // and the child is the type. A parameter in Cpp1 syntax is a sequence.
    parameter,
    // `expression;`, `{ expression } noexcept? -> type;`, `typename type;` or
    // `requires expression;`, told apart by the first token `op`; children
    // are the expression and the type. One that is none of these holds a
    // sequence.
    requirement,
    // `for range do (name) [if guard] yield value` or `... for ...` (experiment
    // `comprehension`); children are the range, the name, the guard when
    // written, and the value or inner comprehension; `op` is `yield` or `for`.
    comprehension,
    // `subject is pattern` with bindings (experiment `condition-bindings`):
    // `v is T as n`, `v is T(a, _)` or `v is (a, b)`. `op` is `is`; children
    // are the subject and an `alternative` whose `|`, guard and value slots
    // are empty.
    pattern_test,
};

struct expression final {
    expression_kind kind = expression_kind::sequence;
    // Tokens [first, last).
    std::size_t first = 0;
    std::size_t last = 0;
    std::size_t op = 0;
    // Ordered, non-overlapping token subranges.
    std::vector<expression> children;
};

// A token of an expression's text that stands for other source text: a
// function expression's name, a capture's, or a string literal whose
// interpolations name them; `written` is that source text.
struct rewritten_token final {
    std::size_t token = 0;
    source_span span;
    std::string written;
};

struct expression_text final {
    std::vector<expression_token> tokens;
    std::string trailing;
    expression root;
    // Where text taken from the source as written begins, and its tokens
    // that stand for other source text, in order.
    std::optional<source_position> begin;
    std::vector<rewritten_token> rewritten;

    // The source position of token `index`, when the text knows where it begins.
    [[nodiscard]] auto position_of(std::size_t index) const -> std::optional<source_position>;
    // How token `index` is written when it stands for other source text, or null.
    [[nodiscard]] auto rewritten_at(std::size_t index) const -> const rewritten_token*;
};

enum class last_use_kind : std::uint8_t {
    move,         // `cpp2::move(x)`
    forward,      // `CPP2_FORWARD(x)`
    this_member,  // `cpp2::move(*this).x`, a member named without `this.`
};

// A definite last use of a local or parameter, which lowering moves or forwards.
// A local or parameter whose type decides whether a last use moves.
struct last_use_holder final {
    std::string name;
    bool parameter = false;
    // `name` is put whole into a part, which takes it over when it is a
    // smart pointer: `cpp2::impl::taken_over<decltype(name)>`.
    bool taken_over = false;

    friend auto operator==(const last_use_holder&, const last_use_holder&) -> bool = default;
};

struct last_use final {
    // Token indices, descending through string interpolations: a string
    // token's index, then the interpolation's ordinal, then indices within it.
    std::vector<std::size_t> path;
    std::string name;
    last_use_kind kind = last_use_kind::move;
    // The locals and parameters used later that may refer to the name, each
    // through the names listed: the use moves only when, for each, one of
    // them owns its data (`cpp2::owns_data`), which the Cpp1 compiler decides.
    std::vector<std::vector<last_use_holder>> holders;
    // A whole argument that every candidate takes `move`, which must move.
    bool move_argument = false;
    // A move-only argument that a callee may copy, which must move.
    bool move_only_argument = false;
    // An `inout` argument that is a destructured name of unknown type,
    // passed as is: `cpp2::impl::inout_element`, an error unless the name
    // is a reference.
    bool inout_element = false;
};

// An assignment `name = value` whose target is token `position` of a statement's
// text, which constructs the deferred local `name`.
struct construction final {
    std::size_t position = 0;
    std::string name;
};

// The parts of an inspect `alternative` under the `patterns` experiment.
struct inspect_alternative final {
    // The pattern and each `| pattern`: a type-id (a sequence) or a value.
    // None for a tuple pattern.
    std::vector<const expression*> patterns;
    // `(a, _)` after a pattern, or a tuple pattern.
    const expression* destructuring = nullptr;
    // The name after `as`.
    const expression* binding = nullptr;
    const expression* guard = nullptr;
    const expression* value = nullptr;
    // The one pattern is `_`.
    bool wildcard = false;

    // Without a guard, `_` and a tuple pattern match any value.
    [[nodiscard]] auto matches_anything() const -> bool {
        return guard == nullptr && (patterns.empty() || wildcard);
    }
};

[[nodiscard]] auto inspect_alternative_of(const std::vector<expression_token>& tokens,
                                          const expression& alternative) -> inspect_alternative;

// Whether `node` is a tuple pattern `(a, b)`: a group of two or more items,
// each of which a valid pattern names or makes `_`.
[[nodiscard]] auto is_tuple_pattern(const expression& node) -> bool;

// Whether `node` is a list `()`, `(a, b)` or an expansion `(xs...)` or
// `(xs + 1 ...)`; `(x)` is grouping.
[[nodiscard]] auto is_list_group(const std::vector<expression_token>& tokens,
                                 const expression& node) -> bool;

// `node` without grouping parentheses: `x` for `(x)` or `((x))`.
[[nodiscard]] auto ungrouped(const std::vector<expression_token>& tokens,
                             const expression& node) -> const expression&;

// Whether `node` is the pattern `_`.
[[nodiscard]] auto is_wildcard_pattern(const std::vector<expression_token>& tokens,
                                       const expression& node) -> bool;

// Parses statement or expression text. Tokens that do not form an expression
// stay in the root sequence, so rendering every token reproduces the input.
// With `try_operator`, `?` is a postfix operator (the `try-operator` experiment);
// with `comprehension`, `for` begins a for-comprehension (the `comprehension`
// experiment); with `bindings`, an `is` may be a `pattern_test` (the
// `condition-bindings` experiment).
[[nodiscard]] auto parse_expression_text(std::string_view text, bool try_operator = false,
                                         bool comprehension = false, bool bindings = false)
    -> expression_text;

// Parses `text` as one inspect alternative, `is pattern = value;`, the root;
// nullopt when it is not exactly one.
[[nodiscard]] auto parse_inspect_alternative(std::string_view text, bool try_operator = false,
                                             bool comprehension = false)
    -> std::optional<expression_text>;

// The index of the first token of an operand that directly follows another
// operand, as in `x y`; adjacent string literals are one literal.
[[nodiscard]] auto find_juxtaposed_operand(const expression_text& text)
    -> std::optional<std::size_t>;

// The first `for` token that does not begin a for-comprehension (experiment
// `comprehension`).
// The `{` of a Cpp1 braced list that begins an argument or list item.
[[nodiscard]] auto find_braced_list(const expression_text& text) -> std::optional<std::size_t>;

// The `(` of the first list `(a, b)` in `text` used where Cpp2, having no
// comma operator, takes one value: an operand, argument, condition or index.
// A list is a value after an assignment's or a typed value's `=`, as a list
// item, as a for range, as a tuple pattern, and as `text` itself when `list`.
// So is an empty list `()`, which is also a value as an argument.
[[nodiscard]] auto find_comma_list(const expression_text& text, bool list)
    -> std::optional<std::size_t>;

// The first token of the first item of a range list that is itself a list,
// `(1, 2)` or `()`, which gives the range no element type: in a
// for-comprehension's range, or `text` itself when `range`.
[[nodiscard]] auto find_list_range_item(const expression_text& text, bool range)
    -> std::optional<std::size_t>;

// The first postfix `*` or `&` in `text` that is spaced from its operand and
// followed by a token Cpp1 reads as a prefix operator, as in `a * -1`, which
// reads as `(a*) - 1`, or `a * *p`, which reads as `(a*) * p`.
[[nodiscard]] auto find_misleading_postfix(const expression_text& text)
    -> std::optional<std::size_t>;

// The operator of the first pointer arithmetic on an address `x&` in `text`:
// a binary `+` or `-` operand, `x&[i]`, `x&++` or `x&--`, also parenthesized.
[[nodiscard]] auto find_address_arithmetic(const expression_text& text)
    -> std::optional<std::size_t>;

// The end of a `pointer-arithmetic` error after its operator: the rule and
// the ways to write the access, the opt-outs included; an `unsafe` block
// with experiment `unsafe`.
[[nodiscard]] inline auto pointer_arithmetic_message(bool unsafe) -> std::string {
    return std::string{" - pointer arithmetic is illegal - use std::span or gsl::span instead, or opt out with "
                       "'unchecked_subscript(p, i)', 'unchecked_offset(p, n)'"} +
        (unsafe ? ", 'unchecked_difference(p, q)' or an 'unsafe' block" : " or 'unchecked_difference(p, q)'");
}

// The `...` of the first pack expansion `xs...` in `text` that an operator,
// call or member access follows, as in `xs... + 1`: an expansion ends the
// list item it expands. Pack indexing `xs...[i]` and `sizeof...` are not
// expansions.
[[nodiscard]] auto find_expansion_operand(const expression_text& text)
    -> std::optional<std::size_t>;

// An operand of a binary or prefix operator that is a fundamental type name.
struct type_operand_use final {
    std::size_t token = 0;
    // The operand before it is an `is` test, as `double` in `v is int | double`.
    bool after_is = false;
    // The end of the type's tokens.
    std::size_t last = 0;
};

// The first operand in `text` that is a fundamental type name or a type
// marked `type`.
[[nodiscard]] auto find_type_operand(const expression_text& text)
    -> std::optional<type_operand_use>;

// The operator of the first assignment in `text` that is used as a value,
// as in `a = b = 3` or `f(a = 3)`; when `statement`, `text` itself may be one.
[[nodiscard]] auto find_value_assignment(const expression_text& text, bool statement)
    -> std::optional<std::size_t>;

// Whether the token `token` of `text` is inside an operand of a fold expression.
[[nodiscard]] auto in_fold(const expression_text& text, std::size_t token) -> bool;

// The list `(a, b, ...)` of two or more items that is all of `text` apart
// from trailing `;`s, or null; `(x)` and `(x,)` are grouping.
[[nodiscard]] auto whole_list(const expression_text& text) -> const expression*;

// The root tokens that are part of no parsed expression, other than a leading
// `throw` and the trailing `;`s.
[[nodiscard]] auto find_unparsed_tokens(const expression_text& text) -> std::vector<std::size_t>;

[[nodiscard]] auto find_stray_for(const expression_text& text) -> std::optional<std::size_t>;

// Expression source text and its parse. Text taken from the source as written
// knows where it begins, and which of its tokens stand for other source text.
class parsed_expression final {
public:
    parsed_expression() = default;
    explicit parsed_expression(std::string source, bool try_operator = false,
                               bool comprehension = false, bool bindings = false,
                               std::optional<source_position> begin = std::nullopt)
        : source_{std::move(source)},
          tree_{parse_expression_text(source_, try_operator, comprehension, bindings)} {
        tree_.begin = begin;
    }

    [[nodiscard]] auto source() const noexcept -> const std::string& { return source_; }
    [[nodiscard]] auto tree() const noexcept -> const expression_text& { return tree_; }
    [[nodiscard]] auto empty() const noexcept -> bool { return source_.empty(); }
    // The source position of token `index` of the tree, when the text knows where it begins.
    [[nodiscard]] auto position_of(std::size_t index) const -> std::optional<source_position> {
        return tree_.position_of(index);
    }
    // Forgets where the text begins, as for generated text, whose source is not the file's.
    auto forget_position() noexcept -> void {
        tree_.begin.reset();
        tree_.rewritten.clear();
    }
    // The tokens that stand for other source text, in order.
    auto rewrite(std::vector<rewritten_token> tokens) -> void { tree_.rewritten = std::move(tokens); }
    // How token `index` is written when it stands for other source text, or null.
    [[nodiscard]] auto rewritten(std::size_t index) const -> const rewritten_token* {
        return tree_.rewritten_at(index);
    }

private:
    std::string source_;
    expression_text tree_;
};

}
