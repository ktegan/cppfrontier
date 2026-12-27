#pragma once

// The tags of rendered text: which Cpp2 node each part was made for. The scopes
// open on a thread are state of that thread, as lowering makes text as strings.

#include "line_text.hpp"

#include <cppfrontier/source.hpp>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cppfrontier::lowering_detail {

// The order of tags of one text: by where they begin, one that encloses another first.
[[nodiscard]] auto encloses_first(const text_tag& left, const text_tag& right) -> bool;

// `text` as a line_text tagged, all of it, with `node`, if any.
[[nodiscard]] auto tagged_text(std::string text, std::optional<cpp2_ref> node,
                               piece_role role = piece_role::synthesized) -> line_text;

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
// tags inside it on to the scope around it. The node's tag has `note`, if any.
class tag_scope final {
public:
    explicit tag_scope(std::optional<cpp2_ref> node, std::optional<lowered_note> note = std::nullopt);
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
    std::shared_ptr<const lowered_note> note_;
    line_text* output_ = nullptr;
    line_text::position begin_;
    // The scope's depth among the open ones, or none when closed or without a node.
    std::optional<std::size_t> depth_;
};

// Collects, while it lives, the tags that close outside any scope, for the output.
class tag_collector final {
public:
    tag_collector();
    tag_collector(const tag_collector&) = delete;
    auto operator=(const tag_collector&) -> tag_collector& = delete;
    ~tag_collector();
    // Tags `text`, about to be appended to the output, with those found in it.
    auto claim(line_text& text) -> void;

private:
    std::size_t depth_ = 0;
};

}
