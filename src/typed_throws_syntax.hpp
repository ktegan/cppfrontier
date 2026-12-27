#pragma once

#include <cppfrontier/ast.hpp>

namespace cppfrontier::parser_detail {

class token_cursor;

// Experiment `typed-throws`: rewrites a parsed function declared `throws(E)`
// as one that returns a `std::expected`. Each does nothing for another function.

// Whether the function returns nothing on success.
[[nodiscard]] auto succeeds_with_nothing(const declaration& function) -> bool;

// The function returns `std::expected<T, E>` for `throws(E) -> T`, and
// `std::expected<void, E>` without `->`. One that cannot is an error, and
// loses its `E`.
auto return_expected(declaration& function, token_cursor& context) -> void;

// Each `throw(e);` of the body returns the error; in a `try` block, whose
// handlers would not see it, it is an error.
auto return_errors(declaration& function, token_cursor& context) -> void;

// `return;` and the end of the body of a function that returns nothing on
// success return the `std::expected`.
auto return_success(declaration& function, const token_cursor& context) -> void;

}
