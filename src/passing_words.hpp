#pragma once

#include "cppfrontier/type.hpp"
#include "operators.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string_view>

// The words that say how a parameter or an argument is passed.

namespace cppfrontier {

// What a parameter may be declared with, in the order of `passing_style`.
inline constexpr std::array<std::string_view, 7> parameter_passing_words{{
    "in", "in_ref", "copy", "inout", "out", "move", "forward",
}};

// What a value may be marked with, as `y = move x`: how `y` takes `x`.
inline constexpr std::array<std::string_view, 3> value_passing_words{{"move", "copy", "forward"}};

// What an argument may be marked with, as `f(out x)`: the styles that the
// caller must see, because the call may change, empty or duplicate `x`.
inline constexpr std::array<std::string_view, 4> argument_passing_words{{"move", "copy", "forward", "out"}};

constexpr auto passing_word(passing_style style) -> std::string_view {
    return parameter_passing_words[static_cast<std::size_t>(style)];
}

constexpr auto passing_style_of(std::string_view word) -> std::optional<passing_style> {
    const auto found = std::ranges::find(parameter_passing_words, word);
    if (found == parameter_passing_words.end()) return std::nullopt;
    return static_cast<passing_style>(found - parameter_passing_words.begin());
}

// Whether `word` says how a parameter, an argument or a result is passed;
// `forward_ref` is only for a result, `-> forward_ref _`.
constexpr auto is_passing_word(std::string_view word) -> bool {
    return passing_style_of(word).has_value() || word == "forward_ref";
}

}
