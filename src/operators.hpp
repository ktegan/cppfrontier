#pragma once

#include <algorithm>
#include <array>
#include <string_view>

// The operators of Cpp2 expressions. The parser, the pretty printer and the
// checks share these tables, so a new operator or precedence is added here.

namespace cppfrontier {

// The binary operators by precedence, those that bind most loosely first;
// unused entries are empty. `is` and `as` bind more tightly than all of
// them, and a range (`range_operators`) more loosely.
inline constexpr std::array<std::array<std::string_view, 4>, 11> binary_levels{{
    {"||"}, {"&&"}, {"|"}, {"^"}, {"&"}, {"==", "!="}, {"<", ">", "<=", ">="}, {"<=>"},
    {"<<", ">>"}, {"+", "-"}, {"*", "/", "%"},
}};

inline constexpr std::array<std::string_view, 2> range_operators{{"..<", "..="}};

inline constexpr std::array<std::string_view, 11> assignment_operators{{
    "=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=",
}};

// The operators whose operands are `bool`. They also evaluate the right
// operand only if the left one does not decide the result.
inline constexpr std::array<std::string_view, 2> logical_operators{{"&&", "||"}};

// The operators whose result is `bool`, other than the logical ones.
inline constexpr std::array<std::string_view, 6> comparison_operators{{"==", "!=", "<", ">", "<=", ">="}};

// Whether `op` is one of `operators`, which an empty string never is.
template<std::size_t N>
constexpr auto is_one_of(std::string_view op, const std::array<std::string_view, N>& operators) -> bool {
    return !op.empty() && std::ranges::find(operators, op) != operators.end();
}

constexpr auto is_binary_operator(std::string_view op) -> bool {
    return std::ranges::any_of(binary_levels, [&](const auto& level) { return is_one_of(op, level); });
}
constexpr auto is_assignment_operator(std::string_view op) -> bool { return is_one_of(op, assignment_operators); }
constexpr auto is_logical_operator(std::string_view op) -> bool { return is_one_of(op, logical_operators); }
constexpr auto is_comparison_operator(std::string_view op) -> bool { return is_one_of(op, comparison_operators); }

}
