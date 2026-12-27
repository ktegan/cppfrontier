#pragma once

#include <cppfrontier/expression.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/lowered.hpp>
#include <cppfrontier/source.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string_view>

// The nodes of the file being translated, by which lowered text and Clang's facts name them.

namespace cppfrontier {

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
// The node of the Cpp1 source line `line`, of `size` bytes, which is copied.
[[nodiscard]] auto cpp1_line_node(std::uint32_t line, std::size_t size) -> std::optional<cpp2_ref>;

// The node of `declaration`, or none if it is generated.
[[nodiscard]] auto declaration_node(const ir_declaration& declaration) -> std::optional<cpp2_ref>;

// The node of text a metafunction or lowering made for `declaration`.
[[nodiscard]] auto generated_node(const ir_declaration& declaration) -> std::optional<cpp2_ref>;
// The node of a parameter, from its name to the end of its type.
[[nodiscard]] auto parameter_node(const parameter& value) -> std::optional<cpp2_ref>;
// The node of the expression `text`, when it knows where it is written and its last token is on one line.
[[nodiscard]] auto expression_node(const parsed_expression& text) -> std::optional<cpp2_ref>;
// The value of the function expression that begins at `begin`, a node of no
// extent, since its text is its declaration's.
[[nodiscard]] inline auto function_expression_node(std::uint32_t file, source_position begin) -> cpp2_ref {
    return {file, {begin, begin}, node_kind::expression};
}
// The node of the capture `x$` whose expression is `captured`.
[[nodiscard]] auto capture_node(const parsed_expression& captured) -> std::optional<cpp2_ref>;
// Why the capture `written`, `x$`, cannot be changed, and what to write.
[[nodiscard]] auto read_only_capture(std::string_view written) -> std::string;

}
