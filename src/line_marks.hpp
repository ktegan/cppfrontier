#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "lowering_detail.hpp"

// Marks in rendered text, as identifiers, which say where it does not follow
// the lines of its source. `substitute_lambdas` replaces them with `#line`
// directives once the text around them is known.

namespace cppfrontier {

enum class line_mark_kind : std::uint8_t {
    // Before text whose source is `lines` lines before the text ahead of the mark.
    back,
    // After text that ends `lines` source lines before the text after the
    // mark, which returns there.
    ahead,
    // Before text copied from source line `lines`, such as a requires clause
    // in an out-of-line definition.
    copy,
    // After a copy: the text after it has the line it has without the copy.
    resume,
    // Before a function expression's name in a macro argument: its lambda, and
    // the text up to the next `back` mark, which follows the macro call, are
    // emitted without `#line`.
    macro_lambda,
};

// The mark itself, without the spaces around it.
[[nodiscard]] auto line_mark_text(line_mark_kind kind, std::uint32_t lines = 0) -> std::string;

// `text`, copied from source line `line`, between the marks that place it on
// that line; unchanged if `line` is 0.
[[nodiscard]] auto on_copied_line(std::uint32_t line, std::string text) -> std::string;
// `marked` on one line, for an unevaluated copy after which the text keeps its
// lines: each comment, and each line break with the indentation after it, is
// a space, and line marks are dropped. A raw string keeps its line breaks.
[[nodiscard]] auto on_one_line(std::string_view marked) -> std::string;
// The mark after text that goes back `lines` source lines, or nothing.
[[nodiscard]] auto lines_back(std::ptrdiff_t lines) -> std::string;
// The mark after `copy`, from `on_one_line`, that goes back over the line
// breaks it keeps in a raw string, or nothing.
[[nodiscard]] auto lines_back(std::string_view copy) -> std::string;
// The mark after text that ends `lines` source lines before the text after
// it, or nothing.
[[nodiscard]] auto lines_ahead(std::ptrdiff_t lines) -> std::string;

// Whether `text` has a `back` or `ahead` mark.
[[nodiscard]] auto has_line_moves(std::string_view text) -> bool;
// `text` without its line marks and the spaces that separate them; `back`
// gains the lines they go back, less those they go ahead.
[[nodiscard]] auto without_line_marks(std::string_view text, std::ptrdiff_t& back) -> std::string;

// The source line at the end of a growing `line_text` that begins on `line`;
// a copy adds no lines to the text around it.
struct line_counter final {
    std::uint32_t line = 0;
    std::size_t piece = 0;
    std::size_t counted = 0;

    auto at_end(const lowering_detail::line_text& text) -> std::uint32_t;
};

// A function expression's lambda, and the number of line breaks in its source.
struct rendered_lambda final {
    lowering_detail::line_text text;
    std::uint32_t lines = 0;
};
using lambda_renderer = std::function<std::optional<rendered_lambda>(const std::string&)>;

// `text` with each identifier that names a function expression replaced by its
// lambda, whose own function expressions are substituted in turn, and its
// line marks by `#line` directives; `render` is called after the text around
// the name has been rendered. Literals and comments are copied unchanged, and
// each lambda is scanned once.
//
// The text follows the name with the line breaks the function expression
// spans, or pads them with blank lines after the line it ends, which the
// lambda's own lines, including its `#line` directives, replace. A line after
// a lambda, and the text after it on its line, that does not have the line it
// had in `text` begins with a `#line`. So does text after a `back` or `copy`
// mark, and text other than closing brackets and semicolons after an `ahead`
// or `resume` mark on its line.
[[nodiscard]] auto substitute_lambdas(const lowering_detail::line_text& text,
                                      const lambda_renderer& render)
    -> lowering_detail::line_text;

}
