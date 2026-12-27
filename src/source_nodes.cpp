#include "source_nodes.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>

#include "generated_members.hpp"
#include "ir_walk.hpp"

namespace cppfrontier {
namespace {

thread_local const source_text* translated = nullptr;
thread_local const std::map<std::uint32_t, source_span>* origins = nullptr;

// Where the expression `text` is written, when it knows and its last token
// is on one line.
auto expression_span(const parsed_expression& text) -> std::optional<source_span> {
    const auto& tokens = text.tree().tokens;
    const auto begin = text.position_of(0);
    const auto last = tokens.empty() ? std::nullopt : text.position_of(tokens.size() - 1);
    if (!begin || !last || text.tree().rewritten_at(tokens.size() - 1) != nullptr) {
        return std::nullopt;
    }
    const auto& spelled = tokens.back().spelling.empty() ? tokens.back().text
                                                         : tokens.back().spelling;
    if (spelled.find('\n') != std::string::npos) return std::nullopt;
    return source_span{*begin, {last->line, last->column + static_cast<std::uint32_t>(spelled.size())}};
}

}

auto written_at(source_span span, std::string_view text) -> bool {
    return translated == nullptr || translated->text_between(span.begin, span.end) == text;
}

tagged_source::tagged_source(const source_text& source, const ir_program& program)
    : previous_{translated}, previous_origins_{origins} {
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (value.is_generated || value.span.begin.line == 0 ||
            value.span.begin.column >= generated_column || value.span.end < value.span.begin) {
            return;
        }
        const auto [at, added] = origins_.try_emplace(value.span.begin.line, value.span);
        if (!added && value.span.begin < at->second.begin) at->second = value.span;
    });
    translated = &source;
    origins = &origins_;
}

tagged_source::~tagged_source() {
    translated = previous_;
    origins = previous_origins_;
}

// The end of the first parenthesized group at or after `from` in the
// translated file, before any `;`, `{` or `}`.
auto group_end(source_position from) -> std::optional<source_position> {
    if (translated == nullptr || from.line == 0 || from.line > translated->line_starts().size()) {
        return std::nullopt;
    }
    const auto& text = translated->data();
    auto depth = 0;
    auto end = from;
    for (auto at = translated->line_starts()[from.line - 1] + from.column - 1; at < text.size();
         ++at) {
        const auto character = text[at];
        const auto advance = [&](char value) {
            if (value == '\n') end = {end.line + 1, 1};
            else ++end.column;
        };
        advance(character);
        const auto quote = character == '"' ||
            (character == '\'' && (at == 0 || std::isalnum(static_cast<unsigned char>(text[at - 1])) == 0));
        if (quote) {
            // A raw string is not looked into.
            if (at > 0 && text[at - 1] == 'R') return std::nullopt;
            for (++at; at < text.size() && text[at] != character; ++at) {
                if (text[at] == '\n') return std::nullopt;
                advance(text[at]);
                if (text[at] == '\\' && at + 1 < text.size()) advance(text[++at]);
            }
            if (at < text.size()) advance(text[at]);
            continue;
        }
        if (depth == 0 && (character == ';' || character == '{' || character == '}')) break;
        if (character == '(') ++depth;
        else if (character == ')' && --depth == 0) return end;
    }
    return std::nullopt;
}

auto parenthesized_capture(source_position open) -> std::optional<source_span> {
    if (translated == nullptr || open.line == 0 || open.line > translated->line_starts().size()) {
        return std::nullopt;
    }
    const auto& text = translated->data();
    const auto begin = translated->line_starts()[open.line - 1] + open.column - 1;
    if (begin >= text.size() || text[begin] != '(') return std::nullopt;
    const auto end = group_end(open);
    if (!end || end->line > translated->line_starts().size()) return std::nullopt;
    const auto after = translated->line_starts()[end->line - 1] + end->column - 1;
    if (after >= text.size() || text[after] != '$') return std::nullopt;
    return source_span{open, {end->line, end->column + 1}};
}

auto generated_origin(source_position position) -> std::optional<source_span> {
    if (origins == nullptr) return std::nullopt;
    const auto found = origins->find(position.line);
    if (found == origins->end()) return std::nullopt;
    return found->second;
}

auto source_node(source_span span, node_kind kind) -> std::optional<cpp2_ref> {
    if (span.begin.line == 0 || span.begin.column >= generated_column || span.end < span.begin) {
        return std::nullopt;
    }
    return cpp2_ref{0, span, kind};
}

auto name_node(source_position begin, std::string_view name) -> std::optional<cpp2_ref> {
    const auto end = source_position{begin.line, begin.column + static_cast<std::uint32_t>(name.size())};
    if (name.empty() || !written_at({begin, end}, name)) return std::nullopt;
    return source_node({begin, end}, node_kind::name);
}

auto cpp1_line_node(std::uint32_t line, std::size_t size) -> std::optional<cpp2_ref> {
    return source_node({{line, 1}, {line, static_cast<std::uint32_t>(size) + 1}},
                       node_kind::declaration);
}

auto declaration_node(const ir_declaration& declaration) -> std::optional<cpp2_ref> {
    if (declaration.made_for) return source_node(*declaration.made_for, node_kind::generated);
    if (!declaration.is_generated && declaration.span.begin.column < generated_column) {
        return source_node(declaration.span, node_kind::declaration);
    }
    // A member a metafunction parsed, which ends at a generated position, and
    // the members nested in it are tagged with the declaration it was
    // generated for.
    auto span = declaration.span;
    if (span.end.column >= generated_column) {
        const auto origin = generated_origin(span.begin);
        if (!origin) return std::nullopt;
        span = *origin;
    }
    return source_node(span, node_kind::generated);
}

auto generated_node(const ir_declaration& declaration) -> std::optional<cpp2_ref> {
    auto node = declaration_node(declaration);
    if (node) node->kind = node_kind::generated;
    return node;
}

auto parameter_node(const parameter& value) -> std::optional<cpp2_ref> {
    auto span = value.name_span;
    if (value.type.written() && span.end < value.type.span.end) span.end = value.type.span.end;
    return source_node(span, node_kind::parameter);
}

auto expression_node(const parsed_expression& text) -> std::optional<cpp2_ref> {
    const auto span = expression_span(text);
    return span ? source_node(*span, node_kind::expression) : std::nullopt;
}

auto capture_node(const parsed_expression& captured) -> std::optional<cpp2_ref> {
    const auto span = expression_span(captured);
    if (!span) return std::nullopt;
    const auto dollar = source_span{span->end, {span->end.line, span->end.column + 1}};
    if (!written_at(dollar, "$")) return std::nullopt;
    return source_node({span->begin, dollar.end}, node_kind::capture);
}

auto read_only_capture(std::string_view written) -> std::string {
    const auto captured = std::string{written.substr(0, written.rfind('$'))};
    const auto is_name = std::ranges::all_of(captured, [](unsigned char value) {
        return std::isalnum(value) != 0 || value == '_';
    });
    return "'" + std::string{written} + "' is a read-only copy" +
        (is_name ? " - to change '" + captured + "' itself, write '" + captured + "&$*' or take it as an 'inout' parameter"
                 : std::string{});
}

}
