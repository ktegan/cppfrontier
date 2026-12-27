#pragma once

// The lines and words of a source, as the language server reads them where
// tokens do not serve.

#include <cppfrontier/source.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace cppfrontier::lsp {

// The lines of `text` as the translator counts them: ended by an LF, a CRLF or a CR.
[[nodiscard]] auto split_lines(std::string_view text) -> std::vector<std::string>;

// The lines of a header's `text`, whose columns do not count a byte order mark.
[[nodiscard]] auto header_lines_of(std::string_view text) -> std::vector<std::string>;

[[nodiscard]] auto line_at(const std::vector<std::string>& lines, std::uint32_t number) -> std::string_view;

[[nodiscard]] auto word_character(char value) -> bool;

// The columns at which `name` is a word in `line`.
[[nodiscard]] auto word_columns(std::string_view line, std::string_view name) -> std::vector<std::uint32_t>;

// The word at 1-based `column` of `line`.
[[nodiscard]] auto word_at(std::string_view line, std::uint32_t column) -> std::string_view;

// Where `span`, on its first line, spells `name`: the last time for a
// qualified name, else the first; `span` when it does not.
[[nodiscard]] auto spelled(const std::vector<std::string>& lines, source_span span, std::string_view name, bool last)
    -> source_span;

// Where a declaration that begins at `at` spells `name`: `at`, or the first
// `name` after it on its line, as a member's after `public`.
[[nodiscard]] auto name_place(const std::vector<std::string>& lines, source_position at, std::string_view name)
    -> source_position;

// The last component of a qualified name, without template arguments.
[[nodiscard]] auto unqualified(std::string_view name) -> std::string;

// How a word of a file is written: in Cpp2 code, as a name or within an
// interpolation `(...)$`; as a Cpp2 keyword; on a Cpp1 line or in a directive
// other than an include; or in a comment or a string.
enum class word_use : std::uint8_t { code, keyword, cpp1, text };

// How `line`, a Cpp1 line or a directive, writes the word at 0-based `at`:
// in a comment or a literal, or else as Cpp1 code. An `#include`, `#pragma`
// or `import` names no declaration.
[[nodiscard]] auto cpp1_use(std::string_view line, std::size_t at) -> word_use;

// The words other than keywords that Cpp2's grammar gives a meaning in some
// place, as `in` and `is`.
inline constexpr std::string_view cpp2_contextual_words[] = {
    "copy", "inout", "out", "in_ref", "forward_ref", "is", "as", "inspect", "final", "override", "virtual",
    "implicit", "throws", "pre", "post", "assert", "finally"};

}
