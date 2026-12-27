#pragma once

#include <cstddef>
#include <string>

namespace cppfrontier {

inline constexpr auto indent_width = std::size_t{4};

// The spaces that begin a line at nesting `depth` of generated or printed text.
inline auto indentation(int depth) -> std::string {
    return std::string(static_cast<std::size_t>(depth) * indent_width, ' ');
}

}
