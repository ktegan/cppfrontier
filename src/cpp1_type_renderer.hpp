#pragma once

#include <cppfrontier/type.hpp>

#include <cstddef>
#include <string>
#include <string_view>

namespace cppfrontier {

struct lowering_context;
class scope_model;
struct scope_point;

// The Cpp1 type-id of `type`. A deduced type is `auto`. Here the expressions in
// a type, value template arguments and `decltype(e)`, render with `context`,
// the program's configuration, which may be null. With the context's name
// table, a name of a nested type of a dependent base is qualified by that base
// where the type is written.
[[nodiscard]] auto render_cpp1_type(const type_id& type, const lowering_context* context)
    -> std::string;
// The same for a base, which is implicitly a type and takes no `typename`.
[[nodiscard]] auto render_cpp1_base_type(const type_id& type, const lowering_context* context)
    -> std::string;
// The same for a type in an expression, where a fundamental alias such as
// `u8` is the runtime's `cpp2::u8`, one name, so `u8(5)` is a functional cast.
[[nodiscard]] auto render_cpp1_expression_type(const type_id& type,
                                               const lowering_context* context) -> std::string;
// The Cpp1 declaration of `name` with `type`, such as `int* p` or `void(*f)(int)`.
[[nodiscard]] auto render_cpp1_type_declaration(const type_id& type, std::string_view name,
                                                const lowering_context* context) -> std::string;
// The same for a type spelled as Cpp2 text, such as one a metafunction generates.
[[nodiscard]] auto render_cpp1_type(std::string_view type, const lowering_context* context)
    -> std::string;
[[nodiscard]] auto render_cpp1_type_declaration(std::string_view type, std::string_view name,
                                                const lowering_context* context) -> std::string;
// The check that `subject`, a Cpp1 type, satisfies the constraint `C<args...>`
// in `_ is C<args...>` or `T: C<args...>`: `C<subject, args...>`. A union or
// intersection constraint is the disjunction or conjunction of its operands',
// without surrounding parentheses.
[[nodiscard]] auto render_cpp1_constraint(const type_id& constraint, std::string_view subject,
                                          const lowering_context* context) -> std::string;
// Whether value template argument `argument` of the last component of the
// name `type`, named at `point`, is a call without arguments, `pt()`, to a
// Cpp2 template that takes a value there (`type_id::parenthesized`).
[[nodiscard]] auto parenthesizes_argument(const type_id& type, std::size_t argument,
                                          const scope_model& scopes, scope_point point) -> bool;
// The same for a type named where it is written.
[[nodiscard]] auto parenthesizes_argument(const type_id& type, std::size_t argument,
                                          const lowering_context* context) -> bool;
// Whether the Cpp1 spelling of `type`, with or without the `cpp2::` aliases of
// fundamental types, is one simple type specifier, so `T{}` value-initializes
// it; otherwise `std::type_identity_t<T>{}` is needed.
[[nodiscard]] auto is_simple_type_specifier(const type_id& type, bool aliases = false) -> bool;

}
