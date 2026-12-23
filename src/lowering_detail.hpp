#pragma once

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <cppfrontier/ir.hpp>
#include <cppfrontier/source.hpp>

#include <cppfrontier/lowered.hpp>

namespace cppfrontier::lowering_detail {

// `text`, of source line `index`, with the name of the header of an
// `#include "x.h2"` or `#include <x.h2>` directive that the line holds changed
// to the generated `x.h`.
[[nodiscard]] auto cpp1_include_line(const source_text& source, std::size_t index,
                                     std::string_view text) -> std::string;

// Text made for a Cpp2 node: bytes [begin, end) of the text that holds it.
struct text_tag final {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    cpp2_ref node;
    piece_role role{};
    // Of two tags with the same extent, the one closed later encloses the other.
    std::uint64_t order = 0;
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

// While it lives, the file being translated, against which tags check that
// a node's span holds its name and a verbatim piece copies its node.
class tagged_source final {
public:
    tagged_source(const source_text& source, const ir_program& program);
    tagged_source(const tagged_source&) = delete;
    auto operator=(const tagged_source&) -> tagged_source& = delete;
    ~tagged_source();

private:
    const source_text* previous_;
    const std::map<std::uint32_t, source_span>* previous_origins_;
    // The first declaration that begins on each line.
    std::map<std::uint32_t, source_span> origins_;
};

// The declaration that a member generated at `position` was generated for:
// a metafunction places such a member on that declaration's first line.
[[nodiscard]] auto generated_origin(source_position position) -> std::optional<source_span>;

// Whether the translated file, if there is one, holds `text` at `span`.
[[nodiscard]] auto written_at(source_span span, std::string_view text) -> bool;

// The end of the first parenthesized group at or after `from` in the
// translated file, before any `;`, `{` or `}`.
[[nodiscard]] auto group_end(source_position from) -> std::optional<source_position>;
// The capture `(e)$` whose `(` is at `open` in the translated file, if it is one.
[[nodiscard]] auto parenthesized_capture(source_position open) -> std::optional<source_span>;

// The node of kind `kind` at `span` of the translated file, or none if the
// span is generated.
[[nodiscard]] auto source_node(source_span span, node_kind kind) -> std::optional<cpp2_ref>;
// The node of the name `name` written at `begin`, or none if it is not.
[[nodiscard]] auto name_node(source_position begin, std::string_view name)
    -> std::optional<cpp2_ref>;

// `text` as a line_text tagged, all of it, with `node`, if any.
[[nodiscard]] auto tagged_text(std::string text, std::optional<cpp2_ref> node,
                               piece_role role = piece_role::synthesized) -> line_text;
// The node of the Cpp1 source line `line`, of `size` bytes, which is copied.
[[nodiscard]] auto cpp1_line_node(std::uint32_t line, std::size_t size) -> std::optional<cpp2_ref>;

// `text`, the rendering of the name `name` written at `begin`, tagged with
// that name; see `tag_scope`.
auto tag_name(source_position begin, std::string_view name, std::string text) -> std::string;

// While it lives, the tags of text made are dropped: text made only to be
// compared is not output, and its tags would take text made after it.
class discarded_tags final {
public:
    discarded_tags();
    discarded_tags(const discarded_tags&) = delete;
    auto operator=(const discarded_tags&) -> discarded_tags& = delete;
    ~discarded_tags();
};

// Text that a closed scope made, with its tags.
struct tag_record;

// The tags of text made while it is open, held back until `release`, which
// passes them on as if that text were made then: for text made before text
// that precedes it in the output.
class held_tags final {
public:
    held_tags();
    held_tags(const held_tags&) = delete;
    auto operator=(const held_tags&) -> held_tags& = delete;
    ~held_tags();
    // Ends the text whose tags are held.
    auto hold() -> void;
    // Passes on the tags held.
    auto release() -> void;

private:
    bool open_ = true;
    std::vector<tag_record> records_;
};

// `text`, made from `made`, a string that a scope closed with, as its bytes
// from `offset` on with some replaced: the tags of `made` in that part go
// with `text`, so the scope around finds them where `made` was not copied whole.
auto retagged(const std::string& made, std::string text, std::size_t offset) -> std::string;

// Tags the text made while it is open as made for a Cpp2 node, with the tags
// that the scopes opened inside it closed with, found in that text: lowering
// emits text as strings, so a scope that closes with a string passes it and
// its tags to the scope around it, which finds the string in its own text:
// at a token boundary, outside the text tagged already, and in the order
// the strings were made. Of a string not found, the strings inside it are
// looked for; tags not found are dropped. A scope without a node passes the
// tags inside it on to the scope around it.
class tag_scope final {
public:
    explicit tag_scope(std::optional<cpp2_ref> node);
    // A scope for the text appended to `output` until it closes.
    tag_scope(line_text& output, std::optional<cpp2_ref> node);
    tag_scope(const tag_scope&) = delete;
    auto operator=(const tag_scope&) -> tag_scope& = delete;
    ~tag_scope();

    // `text`, made for the node, which the scope around it finds.
    auto close(std::string text, piece_role role = piece_role::synthesized) -> std::string;
    // `text`, made for the node, with its tags.
    auto close(line_text text, piece_role role = piece_role::synthesized) -> line_text;
    // Tags the text appended to `output`.
    auto close(piece_role role = piece_role::synthesized) -> void;

private:
    auto tag(line_text& text, line_text::position begin, piece_role role) -> void;

    std::optional<cpp2_ref> node_;
    line_text* output_ = nullptr;
    line_text::position begin_;
    // The scope's depth among the open ones, or none when closed or without a node.
    std::optional<std::size_t> depth_;
};

// The source line at the end of a growing `line_text` that begins on `line`.
struct line_counter final {
    std::uint32_t line = 0;
    std::size_t piece = 0;
    std::size_t counted = 0;

    auto at_end(const line_text& text) -> std::uint32_t;
};

// Collects the tags that close outside any scope over output text; a
// line_text appended to the output is tagged with those found in it whole.
class output_builder final {
public:
    explicit output_builder(std::string source_path);
    output_builder(const output_builder&) = delete;
    auto operator=(const output_builder&) -> output_builder& = delete;
    ~output_builder();
    // Whether `add_include` included `header`. A source line that includes it
    // again is not copied; the source's own repeated includes are.
    [[nodiscard]] auto has_include(const std::string& header) const -> bool;
    auto add_include(const std::string& header) -> void;
    // Appends `#line line_number` and `text`, which renders source lines
    // `line_number` through `end_line` (`line_number` when 0).
    auto add_line(std::uint32_t line_number, line_text text, std::uint32_t end_line = 0) -> void;
    // Appends a continuation of the previous `add_line` text.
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
    // The depth of the scope that collects tags for the output.
    std::size_t collector_ = 0;

    auto claim_tags(line_text& text) -> void;
};

}
