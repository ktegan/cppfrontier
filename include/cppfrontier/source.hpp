#pragma once

#include <compare>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <cppfrontier/experiments.hpp>

namespace cppfrontier {

inline constexpr auto source_extension = std::string_view{".cpp2"};
inline constexpr auto header_extension = std::string_view{".h2"};
// The name of a source without a path.
inline constexpr auto default_source_name = std::string_view{"input.cpp2"};

enum class source_category : std::uint8_t {
    empty,
    comment,
    import,
    preprocessor,
    cpp1,
    cpp2,
    raw_string,
};

struct source_line final {
    std::string text;
    source_category category = source_category::cpp1;
    // Whether the line is in an `#elif` or `#else` branch, at any depth of
    // `#if`. Each branch counts braces from the depth at the `#if`, and the
    // first one's set the depth after the `#endif`, as if it were taken.
    bool in_later_branch = false;
    // The line continues the one before it across a line splice, or a block
    // comment that a directive or an import opens.
    bool spliced = false;
    // The offset of the line's first code character, the `#` of a directive
    // after the block comments that may precede it.
    std::uint32_t code_offset = 0;
    // A Cpp1 line that begins inside Cpp1 braces, parentheses or brackets.
    bool nested = false;
};

struct source_position final {
    std::uint32_t line = 1;
    std::uint32_t column = 1;
    auto operator<=>(const source_position&) const = default;
};

struct source_span final {
    source_position begin;
    source_position end;
    auto operator<=>(const source_span&) const = default;
};

struct section_range final {
    std::uint32_t begin_line = 1;
    std::uint32_t end_line_exclusive = 1;
};

class source_text final {
public:
    // `experiments` adds the line forms an enabled experiment declares.
    explicit source_text(std::string text, const experiment_set& experiments = {});
    [[nodiscard]] static source_text from_bytes(std::string text,
                                                const experiment_set& experiments = {});
    [[nodiscard]] auto text_between(source_position begin, source_position end) const -> std::string;

    [[nodiscard]] auto data() const noexcept -> const std::string&;
    [[nodiscard]] auto lines() const noexcept -> const std::vector<source_line>&;
    // The offset of the start of each line, and of the end after a final newline.
    [[nodiscard]] auto line_starts() const noexcept -> const std::vector<std::size_t>&;
    [[nodiscard]] auto has_cpp2() const noexcept -> bool;
    [[nodiscard]] auto cpp2_sections() const -> std::vector<section_range>;

private:
    std::string text_;
    std::vector<source_line> lines_;
    std::vector<std::size_t> line_starts_;
    std::vector<section_range> sections_;
};

[[nodiscard]] auto categorize_lines(std::string_view text,
                                    const experiment_set& experiments = {})
    -> std::vector<source_line>;
// Whether line `index` continues the line before it, as `source_line::spliced`.
[[nodiscard]] auto continues_line(const source_text& source, std::size_t index) -> bool;
[[nodiscard]] auto code_begin_index(const source_text& source) -> std::size_t;
// The text of directive line `index` from its `#`, or empty when the line is
// no directive or continues one.
[[nodiscard]] auto directive_text(const source_text& source, std::size_t index) -> std::string_view;
// The name of directive line `index`'s directive, `if` for `/* c */ #  if X`,
// or empty as for `directive_text`.
[[nodiscard]] auto directive_name(const source_text& source, std::size_t index) -> std::string_view;

// A branch of an `#if` group, or a `#pragma ... push` region closed by its
// `#pragma ... pop`, as far as one point in it.
struct directive_region final {
    static constexpr auto none = static_cast<std::size_t>(-1);
    // The last directive line that enters it: the `#if`, `#ifdef` or `#ifndef`,
    // the branch's `#elif` or `#else`, the push, or a `#pragma` line of the
    // push's kind directly in it, such as `#pragma GCC diagnostic ignored "-Wx"`.
    std::uint32_t line = 0;
    // The region whose directive lines enter it before `line`: the group's
    // branch before it, or the push region before that `#pragma` line.
    std::size_t previous = none;
    // The line of the `#endif` or `#pragma ... pop` that leaves it, 0 if none.
    std::uint32_t closing = 0;
    // The line that ends it in the source: the next branch's directive, or
    // `closing`.
    std::uint32_t end = 0;
    // A branch of an `#if` group, not a push region.
    bool branch = false;
};

struct directive_regions final {
    std::vector<directive_region> regions;
    // Distinct chains of regions, outermost first.
    std::vector<std::vector<std::size_t>> chains;
    // The chain that each line begins in.
    std::vector<std::size_t> line_chains;

    // The directive lines that enter `region`, in order.
    [[nodiscard]] auto opening(std::size_t region) const -> std::vector<std::uint32_t>;
    // Whether lines `line` and `other` are in different branches of one `#if`
    // group, so that no compilation holds both.
    [[nodiscard]] auto excludes(std::uint32_t line, std::uint32_t other) const -> bool;
};

// The regions of conditional directives and of `#pragma` push/pop pairs that
// nest within them. A push and pop of different kinds, or across a branch's
// directives, are not regions.
[[nodiscard]] auto find_directive_regions(const source_text& source) -> directive_regions;

}
