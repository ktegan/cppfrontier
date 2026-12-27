#pragma once

#include <cppfrontier/lowered.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace cppfrontier::lowering_detail {

// Text made for a Cpp2 node: bytes [begin, end) of the text that holds it.
struct text_tag final {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    cpp2_ref node;
    piece_role role{};
    // Of two tags with the same extent, the one closed later encloses the other.
    std::uint64_t order = 0;
    std::shared_ptr<const lowered_note> note = nullptr;
};

// Rendered Cpp1 in pieces. Each piece after the first begins with a `#line`
// directive to its source line, so the line of every output line is known.
// Marks tag runs of the text with the Cpp2 nodes they were made for.
class line_text final {
public:
    struct piece final {
        std::uint32_t line = 0;
        // The last source line of the declaration or Cpp1 line that a piece
        // whose directive names the source file renders; 0 for other pieces.
        std::uint32_t end = 0;
        std::string text;
    };
    // A place in the text: a piece and an offset in its text.
    struct position final {
        std::size_t piece = 0;
        std::size_t offset = 0;
    };
    // A tag on the text from `begin` to `end`; the `inside` marks before it
    // are inside it.
    struct mark final {
        position begin;
        position end;
        text_tag tag;
        std::size_t inside = 0;
    };

    line_text() = default;
    line_text(std::string text);
    line_text(const char* text) : line_text{std::string{text}} {}
    auto operator+=(std::string_view text) -> line_text&;
    // Appends `text`, whose first piece continues the last piece.
    auto append(line_text text) -> void;
    // Inserts `text`, of one piece, at `offset` of the last piece.
    auto insert(std::size_t offset, line_text text) -> void;
    // Begins a piece on source line `line`.
    auto begin_line(std::uint32_t line, std::uint32_t end = 0) -> void;
    // The text of the last piece.
    [[nodiscard]] auto tail() -> std::string& { return pieces_.back().text; }
    [[nodiscard]] auto pieces() const -> const std::vector<piece>& { return pieces_; }
    [[nodiscard]] auto pieces() -> std::vector<piece>& { return pieces_; }
    [[nodiscard]] auto empty() const -> bool {
        return pieces_.size() == 1 && pieces_.front().text.empty();
    }
    [[nodiscard]] auto ends_with_newline() const -> bool;

    // Where text appended next goes.
    [[nodiscard]] auto end_position() const -> position {
        return {pieces_.size() - 1, pieces_.back().text.size()};
    }
    [[nodiscard]] auto marks() const -> const std::vector<mark>& { return marks_; }
    // Tags the text from `begin` to `end`.
    auto add_mark(position begin, position end, const text_tag& tag, std::size_t inside = 0)
        -> void {
        marks_.push_back({begin, end, tag, inside});
    }
    // Replaces `size` bytes at `at` of a piece's text by `text`.
    struct replacement final {
        std::size_t at = 0;
        std::size_t size = 0;
        std::string text;
    };
    // Makes the replacements, in order, that `edit` lists for each piece's
    // text. A mark that begins or ends in replaced bytes begins or ends after
    // their replacement.
    auto replace_each(const std::function<void(const std::string&, std::vector<replacement>&)>& edit)
        -> void;

    // A run of `size` bytes copied from `from` in another text to `to` in this one.
    struct copied_run final {
        position from;
        std::size_t size = 0;
        position to;
    };
    // Adds the marks of `source` at the places that `runs`, in the order of
    // `source`, copied their ends to. An end that is not copied moves to the
    // next byte copied for a mark's beginning, and after the last one before
    // it for its end.
    auto add_marks(const line_text& source, const std::vector<copied_run>& runs) -> void;
    // The text as one piece, with its marks.
    [[nodiscard]] auto joined() const -> line_text;

private:
    std::vector<piece> pieces_{1};
    std::vector<mark> marks_;
};

}
