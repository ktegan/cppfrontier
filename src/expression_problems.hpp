#pragma once

#include <cppfrontier/expression.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

// Why the text of an expression is not one, in the words of its author.

namespace cppfrontier::parser_detail {

inline constexpr auto cpp1_typename_message = std::string_view{
    "'typename' is Cpp1 - mark a dependent type with 'type', as 'type T::x'"};

inline constexpr auto list_range_item_message = std::string_view{
    "a list '(...)' has no type, so a range list holding one has no element type to "
    "deduce - write the item as a typed value ':T = (...)'"};

// Where an expression is written.
struct expression_context final {
    // It is a whole statement.
    bool statement = false;
    // It may be a list `(a, b)`.
    bool list = false;
    // It may not step a pointer: it is outside an `unsafe` block.
    bool checks_pointers = false;
    // It is evaluated: an `unevaluated` contract's condition is only parsed,
    // so its operands need not make sense.
    bool evaluated = true;
    // Whether a name is declared as a pack, `xs...: T`.
    std::function<bool(std::string_view)> is_pack;
};

// The source's words for what a problem's message quotes.
struct problem_words final {
    // The text at fault, and its line.
    std::string word;
    std::uint32_t line = 0;
    // Text of the expression with the names the parser gave its captures and
    // function expressions as they are written.
    std::function<std::string(std::string)> as_written;
};

struct expression_problem final {
    std::string_view code;
    // The token at fault, or the string literal whose interpolation holds the
    // fault, at `offset` in the literal's text.
    std::size_t token = 0;
    std::optional<std::size_t> offset;
    // The text at fault, as the tree spells it.
    std::string word;
    std::function<std::string(const problem_words&)> message;
};

// The first problem in `text`, then in the interpolations of its string
// literals. None is found in an inspect expression that validation reports.
[[nodiscard]] auto find_expression_problem(const expression_text& text, const expression_context& context)
    -> std::optional<expression_problem>;

}
