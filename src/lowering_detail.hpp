#pragma once

#include "text_tags.hpp"

#include <cppfrontier/source.hpp>

#include <set>
#include <string>

namespace cppfrontier::lowering_detail {

// `text`, of source line `index`, with the name of the header of an
// `#include "x.h2"` or `#include <x.h2>` directive that the line holds changed
// to the generated `x.h`.
[[nodiscard]] auto cpp1_include_line(const source_text& source, std::size_t index,
                                     std::string_view text) -> std::string;

// The output of one file, whose text is tagged as it is appended.
class output_builder final {
public:
    explicit output_builder(std::string source_path);
    // Whether `add_include` included `header`. A source line that includes it
    // again is not copied; the source's own repeated includes are.
    [[nodiscard]] auto has_include(const std::string& header) const -> bool;
    auto add_include(const std::string& header) -> void;
    // Appends `#line line_number` and `text`, which renders source lines
    // `line_number` through `end_line` (`line_number` when 0).
    auto add_line(std::uint32_t line_number, line_text text, std::uint32_t end_line = 0) -> void;
    // Adds source line `line_number`, `text`, after the line before it, as Cpp1.
    auto add_verbatim_line(std::uint32_t line_number, std::string_view text) -> void;
    auto add_raw(line_text text) -> void;
    [[nodiscard]] auto take() -> line_text;
    // The output `text` (taken and then rewritten) with its pieces and tags.
    // `#line` directives are emitted only if `line_directives`, and one
    // without the file name only where it changes the line.
    [[nodiscard]] auto finish(const line_text& text, bool line_directives) const
        -> lowered_file;

private:
    std::string source_path_;
    line_text output_;
    std::set<std::string> includes_;
    // The piece the last `add_line` began.
    std::size_t last_line_ = 0;
    tag_collector tags_;
};

}
