#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <cppfrontier/source.hpp>
#include <cppfrontier/token.hpp>

namespace cppfrontier {

struct translation_options;

[[nodiscard]] auto standard_include_directives(const source_text& source,
                                               const token_list& tokens,
                                               const translation_options& options)
    -> std::vector<std::string>;

// The `<header>` or `"header"` that an `#include` line names, else empty.
[[nodiscard]] auto include_header(std::string_view line) -> std::string;

// Whether `header`, as `include_header` gives it, names a `.h2` file: `"x.h2"`
// or `<x.h2>`.
[[nodiscard]] auto is_h2_header(std::string_view header) -> bool;

// The header that the `#include` directive beginning at line `index` names,
// read through the line splices that continue it, with the index of the
// line that holds its name; an empty header when it names none on one line.
struct directive_include final {
    std::string header;
    std::size_t line = 0;
};
[[nodiscard]] auto include_directive(const source_text& source, std::size_t index)
    -> directive_include;

}
