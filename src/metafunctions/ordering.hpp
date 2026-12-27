#pragma once

// `@ordered` and its like, `@value` and its like, and `@hashable`.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"

#include <string_view>

namespace cppfrontier::reflection_detail {

// The comparison category required by an ordering metaclass, or empty.
[[nodiscard]] auto ordering_of(std::string_view metaclass) -> std::string_view;

// Whether the member function `member` of `type` takes `that`, or a parameter
// of the type, after `this`.
[[nodiscard]] auto compares_with_that(const ir_program& program, const ir_declaration& type,
                                      const ir_declaration* parent, const ir_declaration& member) -> bool;

// `@hashable`: `hash()` combines the hash of each base and data member, a
// `const` or reference one by the hash of its type without them.
auto apply_hashable(metafunction_context& context) -> void;

// `@ordered`, `@weakly_ordered` and `@partially_ordered`: a memberwise
// `operator<=>` of that category, unless the type declares one. `@value` and its
// like also apply `@basic_value`.
auto apply_ordered_value(metafunction_context& context) -> void;

}
