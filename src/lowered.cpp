#include <cppfrontier/lowered.hpp>

#include "generated_members.hpp"
#include "source_nodes.hpp"

namespace cppfrontier {

auto node_kind_of(const expression& node) -> node_kind {
    switch (node.kind) {
    case expression_kind::name: return node_kind::name;
    case expression_kind::call: return node_kind::call;
    case expression_kind::member: return node_kind::member;
    case expression_kind::is_as: return node_kind::is_as;
    case expression_kind::inspect: return node_kind::inspect;
    default: return node_kind::expression;
    }
}

auto expression_node(const expression_text& text, std::size_t first, std::size_t last, node_kind kind)
    -> std::optional<cpp2_ref> {
    if (first >= last) return std::nullopt;
    auto begin = text.position_of(first);
    if (const auto* rewritten = text.rewritten_at(first)) begin = rewritten->span.begin;
    if (!begin || begin->column >= generated_column) return std::nullopt;
    auto end = text.position_of(last - 1);
    if (const auto* rewritten = text.rewritten_at(last - 1)) end = rewritten->span.end;
    else if (end) {
        // An interpolation's literal is written with its escapes.
        const auto& written = text.tokens[last - 1];
        for (const auto character : written.spelling.empty() ? written.text : written.spelling) {
            if (character == '\n') end = source_position{end->line + 1, 1};
            else ++end->column;
        }
    }
    if (!end) return std::nullopt;
    return cpp2_ref{0, {*begin, *end}, kind};
}

auto lowered_file::line_map() const -> std::vector<std::pair<source_position, source_position>> {
    auto result = std::vector<std::pair<source_position, source_position>>{};
    // The source line of the next output line (0 if none), the last source
    // line of the current declaration, and the output line.
    auto line = std::uint32_t{0};
    auto last = std::uint32_t{0};
    auto generated = std::uint32_t{0};
    const auto view = std::string_view{text};
    for (std::size_t index = 0; index < lines.size(); ++index) {
        const auto& mark = lines[index];
        if (mark.line != 0) {
            line = mark.line;
            if (mark.last != 0) last = mark.last;
        }
        // A piece may begin on a line outside the declaration, as for a
        // member's declared initializer that a function copies.
        const auto limit = std::max(last, mark.line);
        if (mark.directive != 0) ++generated;
        // The piece ends where the next one's directive begins.
        const auto end = index + 1 < lines.size()
            ? lines[index + 1].offset - lines[index + 1].directive : view.size();
        for (auto rest = view.substr(mark.offset, end - mark.offset); !rest.empty();) {
            rest.remove_prefix(std::min(rest.find('\n'), rest.size() - 1) + 1);
            ++generated;
            if (line != 0 && line <= limit) result.push_back({{generated, 1}, {line, 1}});
            if (line != 0) ++line;
        }
    }
    return result;
}

}
