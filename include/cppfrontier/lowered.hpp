#pragma once

#include <cppfrontier/expression.hpp>
#include <cppfrontier/source.hpp>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

// Lowering output tagged with the Cpp2 nodes it came from, so that what Clang
// reports about the output can be read back in Cpp2 terms.

namespace cppfrontier {

class borrow_rules;

enum class node_kind : std::uint8_t {
    declaration, parameter, local, statement, expression, call, name, member, operator_,
    is_as, inspect, capture, last_use, contract, type, generated
};

// A Cpp2 node, by its file, source span and kind. Generated code refers to the
// declaration it was generated for.
struct cpp2_ref final {
    // 0 for the translated file, n for `translation_result::headers[n - 1]`.
    std::uint32_t file = 0;
    source_span span;
    node_kind kind{};
    auto operator<=>(const cpp2_ref&) const = default;
};

// The kind of node lowering tags an expression `node` with.
[[nodiscard]] auto node_kind_of(const expression& node) -> node_kind;

// The node of kind `kind` that tokens [first, last) of `text` are, as lowering
// tags it, when the text knows where it is written.
[[nodiscard]] auto expression_node(const expression_text& text, std::size_t first, std::size_t last,
                                   node_kind kind) -> std::optional<cpp2_ref>;

// `node` of `text`, as lowering tags it.
[[nodiscard]] inline auto expression_node(const expression_text& text, const expression& node)
    -> std::optional<cpp2_ref> {
    return expression_node(text, node.first, node.last, node_kind_of(node));
}

enum class piece_role : std::uint8_t {
    verbatim,     // Cpp2 token text copied (names, literals, operators): column-exact
    synthesized,  // idiom text made for `node` (CPP2_UFCS, cpp2::impl::as_, static_assert, ...)
    cpp1,         // a Cpp1 line passed through: identity map
    directive     // #line, #include, runtime boilerplate
};

// A last use, lowered as a move or a call of the runtime that decides one.
struct last_use_note final {
    std::string name;
    // The locals and parameters used later that may refer to it.
    std::vector<std::string> holders;
    // `cpp2::move(*this).x`, a member moved through its object.
    bool through_this = false;
};

// A last use that the decision round keeps unmoved.
struct unmoved_note final {
    std::string name;
};

// An argument written `move x`.
struct move_note final {};

// The structured binding `[a, b]` of an inspect alternative.
struct destructuring_note final {
    // As written, `_` for a value not named.
    std::vector<std::string> names;
    // It takes apart the subject itself, not `subject as T`.
    bool whole_subject = false;
};

// What the name of a namespace's function object for UFCS calls of `f` begins with.
inline constexpr auto ufcs_object_prefix = std::string_view{"__cpp2_ufcs_"};

// The UFCS macro or function object of a call `x.f(args)`.
struct ufcs_note final {
    // `f`, as rendered.
    std::string name;
};

// The name `f` of a call `x.f(args)` that calls only a member of `x`, where a
// member function `f` of the enclosing type takes `x, args`.
struct member_only_note final {
    // `this.f(x, args)`, as written.
    std::string this_call;
};

// A mention of a name that a pattern binds, which is a `const` reference.
struct pattern_name_note final {};

// What lowering knew of the text it made for a node.
using lowered_note = std::variant<last_use_note, unmoved_note, move_note, destructuring_note, ufcs_note,
                                  member_only_note, pattern_name_note>;

// Output bytes [begin, end) made for `node`.
struct lowered_range final {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    cpp2_ref node;
    piece_role role{};
    std::shared_ptr<const lowered_note> note = nullptr;

    // Its note of type `T`, or null.
    template <typename T>
    [[nodiscard]] auto note_as() const -> const T* { return std::get_if<T>(note.get()); }
};

// Where a piece of the output begins: lowering renders text in pieces, each of
// which may begin on a source line (see `lowering_detail::line_text`).
struct line_mark final {
    // Where the piece's text begins, after its `#line` directive, if any, of
    // `directive` bytes.
    std::uint32_t offset = 0;
    std::uint32_t directive = 0;
    // The source line of the piece's first line, or 0 when it continues the
    // lines before it.
    std::uint32_t line = 0;
    // The last source line that the declaration or Cpp1 line the piece
    // begins renders, or 0 when the piece is part of one begun before.
    std::uint32_t last = 0;
};

struct lowered_file final {
    // "x.cpp", or the overlay path of a lowered `.h2` header.
    std::string path;
    std::string text;
    // Properly nested, sorted by `begin`, an enclosing range before the ranges it contains.
    std::vector<lowered_range> map;
    // The pieces of `text`, in order; the first begins at 0.
    std::vector<line_mark> lines;
    // The function expressions, as their declarations' nodes, lowered without
    // `mutable` although a use of a capture in the body may change it: a call
    // of a member or of the capture, a subscript, a range `for` or a
    // dereference. The decision round makes one `mutable` when its parse has
    // an error there (decision 48).
    std::vector<cpp2_ref> assumed_const;
    // The spans of the declarations' nodes of the functions declared
    // `noexcept` (experiment `checked-noexcept`), sorted.
    std::vector<source_span> declared_noexcept;
    // Where each `C` of a `requires C else "message"` is written, and the message.
    std::vector<std::pair<source_span, std::string>> constraint_messages;

    // The innermost range that contains `offset` and that `accept` accepts, or null.
    template <typename Accept>
    [[nodiscard]] auto innermost(std::uint32_t offset, const Accept& accept) const -> const lowered_range* {
        auto at = std::upper_bound(map.begin(), map.end(), offset,
                                   [](std::uint32_t value, const lowered_range& range) {
                                       return value < range.begin;
                                   });
        while (at != map.begin()) {
            --at;
            if (offset < at->end && accept(*at)) return &*at;
        }
        return nullptr;
    }

    // The innermost range that contains `offset`, or null.
    [[nodiscard]] auto innermost(std::uint32_t offset) const -> const lowered_range* {
        return innermost(offset, [](const lowered_range&) { return true; });
    }

    // The innermost range of a declaration that contains `offset`, or null.
    [[nodiscard]] auto declaration_at(std::uint32_t offset) const -> const lowered_range* {
        return innermost(offset, [](const lowered_range& range) { return range.node.kind == node_kind::declaration; });
    }

    // Whether the innermost function around `offset` is declared `noexcept`.
    [[nodiscard]] auto in_declared_noexcept(std::uint32_t offset) const -> bool {
        const auto* range = declared_noexcept.empty() ? nullptr : declaration_at(offset);
        return range && std::binary_search(declared_noexcept.begin(), declared_noexcept.end(), range->node.span);
    }

    // The ranges made for `node`, in output order.
    [[nodiscard]] auto ranges_of(const cpp2_ref& node) const -> std::vector<const lowered_range*> {
        auto ranges = std::vector<const lowered_range*>{};
        for (const auto& range : map) {
            if (range.node == node) ranges.push_back(&range);
        }
        return ranges;
    }

    // Each output line, at column 1, with the source line it renders, in
    // order. A piece's lines are the lines from its source line on, through
    // the last line of the declaration it is part of, or its own source line
    // if later; its text counts one line per line break, and one for text
    // after the last.
    [[nodiscard]] auto line_map() const -> std::vector<std::pair<source_position, source_position>>;
};

struct lowered_unit final {
    lowered_file main;
    // The lowered `.h2` headers, which Clang reads from an in-memory overlay.
    std::vector<lowered_file> headers;
    // The runtime headers `main` includes, such as "cpp2util.h".
    std::vector<std::string> runtime_headers;
    // The borrow rules, which mark declarations as their attributes would
    // for every check that reads Clang's facts, or null.
    std::shared_ptr<const borrow_rules> rules;
};

}
