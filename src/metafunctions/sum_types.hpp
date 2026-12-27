#pragma once

// `@union` and `@adt`, and the cases of a sum type.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"



namespace cppfrontier::reflection_detail {

// `@union`: each object member is an alternative held in shared storage with a
// discriminator, with the accessors and special members upstream's `union`
// generates, except that a move moves the alternative.
auto apply_union(metafunction_context& context) -> void;

// `@adt`: each bodyless function member `Name: (fields);` is a case, which
// becomes a nested `@struct` with those fields and `==`, so a case is built
// as `Name(fields...)` and may hold move-only fields. The type holds the
// active case in `_value`, a `std::variant` of the cases, converts implicitly
// from each case, has `is_Name()` and `as_Name()` accessors, and unless it
// declares `(out this, that)` is copied and moved as Cpp1 does. `is` and `as` see the variant through
// `cpp2_adt_value()`, which the runtime's `adt` overloads use.
auto apply_adt(metafunction_context& context) -> void;

}
