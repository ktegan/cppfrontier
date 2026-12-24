#pragma once

// `@enum` and `@flag_enum`.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace cppfrontier::reflection_detail {

// The digits and base of the integer literal `text`, possibly negative and
// with a suffix, as in `-1'000`, `0x7f`, `0b101`, `017` or `10u`; nullopt if
// `text` is not one.
[[nodiscard]] auto integer_literal(std::string_view text) -> std::optional<std::pair<std::string, int>>;

// `@enum<U>`: each object member is an enumerator whose value is its initializer
// or one more than the previous value. Without `U`, the smallest signed type
// holding every value is the underlying type. `@flag_enum<U>` values default to
// successive powers of two, a `none = 0` enumerator is added, and the default
// underlying type is the smallest unsigned type holding twice the largest value.
auto apply_enum(metafunction_context& context) -> void;

}
