#pragma once

#include <cppfrontier/ast.hpp>
#include <cppfrontier/expression.hpp>
#include <cppfrontier/type.hpp>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "scope_model.hpp"

// What an expression, its operators and names are, which checks and lowering ask alike.

namespace cppfrontier {

// Whether `type` is a known integer type: a Cpp2 or Cpp1 fundamental integer
// spelling (not `bool` or a wide character type), or a `<cstdint>` name such
// as `std::int64_t` or `std::size_t`, possibly `const`. Pointers are not.
[[nodiscard]] auto is_integer_type(const type_id& type) -> bool;

// Whether `value` is a constant whose narrowing `T{x}` checks by its value: a
// literal, possibly grouped or signed, `true`, `false` or `nullptr`, a
// `sizeof`, `sizeof...` or `alignof`, a name of an object declared with `==`
// or of a value template parameter, or a binary operation on these.
[[nodiscard]] auto is_constant_value(const std::vector<expression_token>& tokens,
                                     const expression& value, const scope_model* scopes,
                                     scope_point point) -> bool;

// Whether `name` is a Cpp2 support name such as `finally`, which Cpp1 spells
// `cpp2::finally`. Declaring one is an error.
[[nodiscard]] auto is_cpp2_support_name(std::string_view name) -> bool;

// The operator between operands `index - 1` and `index` of the binary `node`,
// as one string: `>=` may be lexed as `>` `=`.
[[nodiscard]] auto binary_operator(const std::vector<expression_token>& tokens,
                                   const expression& node, std::size_t index) -> std::string;
// The kind of a comparison operator in a chain: 'l' for `<` and `<=`, 'g' for
// `>` and `>=`, 'e' for `==`, 'n' for `!=`, or '\0' for another operator.
[[nodiscard]] auto comparison_kind(std::string_view op) noexcept -> char;

// The values that `operand` refers into through member accesses,
// subscripts, member calls, postfix operators, `as` casts and `move` and
// `forward`, innermost first: each call and cast on that path, and the
// value it begins with unless that is a name or a `?`, as `mk()` and
// `mk().vals()` in `mk().vals()[0]`. `operand` itself is not one.
// Those of the operand of `?`, of a tested value or of a statement parameter
// that binds a reference are held as long as it.
[[nodiscard]] auto roots_of(const std::vector<expression_token>& tokens, const expression& operand)
    -> std::vector<const expression*>;

// The elements of a list `(a, b)`, or the arguments of a call `f(a, b)`,
// which what the call returns may hold.
[[nodiscard]] inline auto element_parts(const expression& whole) -> std::span<const expression> {
    const auto parts = std::span{whole.children};
    return whole.kind == expression_kind::call ? parts.subspan(1) : parts;
}

// Whether `value` is a construction `T(args)` that names `type`, as in
// `x: T = T(args)`, so that the object is that value and needs no copy or move.
[[nodiscard]] auto constructs_type(const type_id& type, const std::vector<expression_token>& tokens,
                                   const expression& value) -> bool;

// Whether the statement parameter `value` is a new object: a typed `in` one, a
// `T const`, or a `move` or `forward` one whose type deduces nothing, a `T`,
// from a list, `(x: T = (args))`, or a construction, `(x: T = T(args))`.
[[nodiscard]] auto constructs_object(const initialized_parameter& value) -> bool;

}
