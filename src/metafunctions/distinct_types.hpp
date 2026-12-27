#pragma once

// The `newtype` experiment's `@newtype`, `@quantity` and `@unit`.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"



namespace cppfrontier::reflection_detail {

// Whether `@newtype`, `@quantity` or `@unit` follows the metafunction being
// applied, which leaves the composition to it.
[[nodiscard]] auto precedes_distinct_type(const metafunction_context& context) -> bool;

// `@newtype<U>`: a distinct type holding one `U` in the private member
// `value`, constructed from a `U` and converted back explicitly (`u as T`,
// `t as U`), copyable, and compared with the underlying type's comparison;
// nothing converts implicitly, so it has no assignment from a `U`.
// `@quantity<U>` adds same-type `+`, `-`, `+=`, `-=`, unary `-`, scaling by a
// `U` and the ratio of two quantities; `k * q` is a function at namespace
// scope, which must be able to name the type. Other operators are the user's,
// as free functions.
auto apply_newtype(metafunction_context& context) -> void;

// `@unit<U, L, M, T, I, Th, N, J>`: an alias of `cpp2::quantity<U, cpp2::dims<...>>`
// with the exponents given, in the order of the SI base dimensions, and the
// rest zero; `*` and `/` of quantities add and subtract exponents. The type
// cannot have members of its own, and is distinguished by its underlying type
// and exponents only, so two non-template `@unit` types with the same ones,
// which would name one type, are rejected.
auto apply_unit(metafunction_context& context) -> void;

}
