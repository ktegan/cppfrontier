#pragma once

#include <cppfrontier/expression.hpp>

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The interpolations `(expr)$` of string literals, and where they are written.

namespace cppfrontier {

struct interpolation final {
    std::string expression;
    std::optional<std::string> format;
};
// The expression that the interpolation text [begin, end) of an ordinary string literal spells.
[[nodiscard]] auto unescape_interpolation(std::string_view literal, std::size_t begin, std::size_t end)
    -> std::string;
// The interpolations `(expr)$` and `(expr:format)$` in a string literal token, in order.
[[nodiscard]] auto read_interpolations(std::string_view literal) -> std::vector<interpolation>;
// The expressions of the interpolations in a string literal token, in order.
[[nodiscard]] auto interpolated_expressions(std::string_view literal) -> std::vector<std::string>;
// The expressions of the interpolations in string token `token` of `text`,
// parsed, each beginning where its piece of the literal is when `text` knows
// where it is written, so that they read the name table as other text does.
[[nodiscard]] auto interpolated_texts(const expression_text& text, std::size_t token)
    -> std::vector<expression_text>;
// The offset in `literal` of the character at `offset` in the interpolated
// expression `ordinal` of `interpolated_expressions(literal)`.
[[nodiscard]] auto interpolated_offset(std::string_view literal, std::size_t ordinal,
                                       std::size_t offset) -> std::size_t;
// The offset in `literal` of the character `extra` characters into token
// `token` of `parsed`, the interpolated expression `ordinal` of
// `interpolated_expressions(literal)`.
[[nodiscard]] auto interpolated_token_offset(std::string_view literal, std::size_t ordinal,
                                             const expression_text& parsed, std::size_t token,
                                             std::size_t extra = 0) -> std::size_t;
// The offset in `literal` and the size of the token that `path` names in its
// interpolations, as a mention's path does: an interpolation's ordinal and a
// token of its expression, then the same for a string literal token there.
[[nodiscard]] auto interpolated_path_offset(std::string_view literal,
                                            std::span<const std::size_t> path)
    -> std::optional<std::pair<std::size_t, std::size_t>>;

}
