#pragma once

// The facts about the code of a declaration in one context it is bound in, by
// the expression, name or declaration they are of.

#include "../declaration_bindings.hpp"
#include "../facts.hpp"
#include "../scope_model.hpp"
#include "../source_nodes.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace cppfrontier::typed_detail {

// The node whose facts describe `node`: a call's, an operator's at its
// token, or the expression's.
[[nodiscard]] inline auto primary(const expression_text& text, const expression& node) -> std::optional<cpp2_ref> {
    if ((node.kind == expression_kind::binary || node.kind == expression_kind::assignment) &&
        node.children.size() == 2) {
        const auto at = node.children[0].last;
        return expression_node(text, at, at + 1, node_kind::operator_);
    }
    if ((node.kind == expression_kind::postfix || node.kind == expression_kind::prefix) &&
        node.children.size() == 1) {
        return expression_node(text, node.op, node.op + 1, node_kind::operator_);
    }
    return expression_node(text, node);
}

// The nodes that may hold `written`'s facts, the primary first, then
// those of the parentheses around it, inside out.
[[nodiscard]] inline auto candidates(const expression_text& text, const expression& written)
    -> std::vector<cpp2_ref> {
    auto levels = std::vector<const expression*>{&written};
    while (levels.back()->kind == expression_kind::group && levels.back()->children.size() == 1 &&
           !is_list_group(text.tokens, *levels.back())) {
        levels.push_back(&levels.back()->children.front());
    }
    auto result = std::vector<cpp2_ref>{};
    for (auto level = levels.rbegin(); level != levels.rend(); ++level) {
        const auto& node = **level;
        if (node.kind == expression_kind::name && node.last == node.first + 1 &&
            is_function_expression_name(text.tokens[node.first].text)) {
            if (const auto begin = text.position_of(node.first)) result.push_back(function_expression_node(0, *begin));
            continue;
        }
        if (const auto found = primary(text, node)) result.push_back(*found);
        for (const auto kind : {node_kind_of(node), node_kind::expression, node_kind::call}) {
            if (const auto found = expression_node(text, node.first, node.last, kind)) result.push_back(*found);
        }
    }
    return result;
}

// The name that declares `entry`, which also names the constructor it calls.
[[nodiscard]] inline auto declared_node(const scope_model::entry& entry) -> cpp2_ref {
    auto end = entry.span.begin;
    end.column += static_cast<std::uint32_t>(entry.name.size());
    return {0, {entry.span.begin, end}, node_kind::name};
}

// What the name at token `index` of `text`, at `point`, names, or null.
[[nodiscard]] inline auto name_at(const name_table& names, const scope_model& scopes, const expression_text& text,
                                  std::size_t index, scope_point point) -> const scope_model::entry* {
    const auto& name = text.tokens[index].text;
    if (const auto* binding = names.at(text, index); binding != nullptr && binding->name == name) {
        if (binding->use == name_use::capture) {
            return binding->capture != nullptr ? scopes.declared_as(*binding->capture) : nullptr;
        }
        if (binding->found != nullptr) return binding->found;
    }
    return scopes.lookup(name, point);
}

class code_facts final {
public:
    explicit code_facts(const facts& known, context_id context = pattern_context)
        : known_{&known}, context_{context} {}

    [[nodiscard]] auto known() const -> const facts& { return *known_; }
    [[nodiscard]] auto context() const -> context_id { return context_; }
    [[nodiscard]] auto info(type_ref type) const -> const type_info& { return known_->type(type); }

    // The type of `node`, dependent or not.
    [[nodiscard]] auto any_type_at(const cpp2_ref& node) const -> std::optional<type_ref> {
        return known_->type_of(node, context_);
    }
    // The type of `node`, unless it is dependent.
    [[nodiscard]] auto type_at(const std::optional<cpp2_ref>& node) const -> std::optional<type_ref> {
        const auto type = node ? any_type_at(*node) : std::nullopt;
        return type && !info(*type).dependent ? type : std::nullopt;
    }
    [[nodiscard]] auto callee_at(const std::optional<cpp2_ref>& node) const -> std::optional<callee_info> {
        return node ? known_->callee(*node, context_) : std::nullopt;
    }

    // The type of the expression `node` of `text`, unless it is dependent.
    [[nodiscard]] auto type_of(const expression_text& text, const expression& node) const -> std::optional<type_ref> {
        for (const auto& found : candidates(text, node)) {
            if (const auto type = any_type_at(found)) return info(*type).dependent ? std::nullopt : type;
        }
        return std::nullopt;
    }
    [[nodiscard]] auto category_of(const expression_text& text, const expression& node) const
        -> std::optional<value_category> {
        for (const auto& found : candidates(text, node)) {
            if (const auto category = known_->category(found, context_)) return category;
        }
        return std::nullopt;
    }
    [[nodiscard]] auto callee_of(const expression_text& text, const expression& node) const
        -> std::optional<callee_info> {
        return callee_at(primary(text, node));
    }

    // The type, dependent or not, of the object `entry` declares: at its name,
    // or for a capture `x$`, at the capture.
    [[nodiscard]] auto declared_type(const scope_model::entry& entry) const -> std::optional<type_ref> {
        if (const auto* capture = entry.declared_capture) {
            const auto& text = capture->expression;
            const auto begin = text.empty() ? std::nullopt : text.position_of(0);
            if (!begin) return std::nullopt;
            auto end = *begin;
            end.column += static_cast<std::uint32_t>(text.source().size() + 1);
            return any_type_at({0, {*begin, end}, node_kind::capture});
        }
        return any_type_at(declared_node(entry));
    }

private:
    // Never null.
    const facts* known_;
    context_id context_;
};

}
