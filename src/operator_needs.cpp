#include "operator_needs.hpp"

#include <algorithm>
#include <ranges>

namespace cppfrontier {

auto operator_need_finder::needs_of(const ir_declaration& declaration, binding_need need) const
    -> operator_needs {
    auto result = operator_needs{};
    add_definition(declaration, need, result);
    return result;
}

auto operator_need_finder::signature_needs_of(const ir_declaration& declaration,
                                              binding_need need) const -> operator_needs {
    auto result = operator_needs{};
    add_signature(declaration, need, result);
    return result;
}

auto operator_need_finder::add(const ir_declaration& value, binding_need need,
                               operator_needs& result, std::optional<source_span> part) const
    -> void {
    const auto callees = targets(value, part, &result.certain);
    for (const auto* target : callees.functions) {
        const auto [found, added] = result.indexes.try_emplace(target, result.functions.size());
        if (added) {
            result.functions.emplace_back(target, need);
            continue;
        }
        auto& known = result.functions[found->second].second;
        known = std::max(known, need);
    }
    for (const auto& name : callees.any_named) {
        const auto [found, added] = result.any_named.try_emplace(name, need);
        if (!added) found->second = std::max(found->second, need);
    }
}

auto operator_need_finder::add_definition(const ir_declaration& declaration, binding_need need,
                                          operator_needs& result) const -> void {
    if (is_namespace(declaration)) {
        for (const auto& member : declaration.members) add_definition(member, need, result);
        return;
    }
    if (!is_type(declaration)) {
        add(declaration, need, result);
        return;
    }
    for (const auto& member : declaration.members) {
        if (is_type(member)) add_definition(member, need, result);
        else if (member.kind == declaration_kind::object && !member.alias.empty() &&
                 (!is_alias_defined_out_of_line(member, &context_) ||
                  layout_.placement().aliases_defined_early.contains(&member))) {
            add(member, binding_need::defined, result);
        }
        // A data member's type evaluates what it calls; its initializer
        // calls it.
        else if (member.kind == declaration_kind::object && member.alias.empty() && !member.is_generated) {
            add(member, binding_need::declared, result);
            if (!member.type.empty()) add(member, binding_need::defined, result, member.type.span);
        }
        else if (member.kind == declaration_kind::function && !member.is_generated) {
            add_signature(member, binding_need::declared, result);
        }
    }
}

auto operator_need_finder::add_signature(const ir_declaration& declaration, binding_need need,
                                         operator_needs& result) const -> void {
    const auto add_part = [&](const source_span& part) {
        add(declaration, need, result, part);
        for (const auto& operand : measured_operands(part)) {
            const auto callees = targets(declaration, operand, nullptr);
            result.measured.insert(callees.functions.begin(), callees.functions.end());
            for (const auto& name : callees.any_named) {
                const auto& named = scan_.operators().named(name);
                result.measured.insert(named.begin(), named.end());
            }
        }
    };
    const auto add_expression = [&](const parsed_expression& value) {
        const auto& tokens = value.tree().tokens;
        if (tokens.empty()) return;
        const auto first = value.position_of(0);
        const auto last = value.position_of(tokens.size() - 1);
        if (first && last) add_part(source_span{*first, *last});
    };
    if (!declaration.type.empty()) add_part(declaration.type.span);
    for (const auto& parameter : declaration.parameters) {
        if (!parameter.type.empty()) add_part(parameter.type.span);
        add_expression(parameter.default_value);
    }
    add_expression(declaration.requires_clause);
}

auto operator_need_finder::targets(const ir_declaration& value, std::optional<source_span> part,
                                   std::unordered_set<const ir_declaration*>* certain) const
    -> operator_callees {
    auto result = scan_.operator_targets(value, part, certain);
    auto seen = std::unordered_set<const ir_declaration*>{};
    const auto expand = [&](const auto& self, const ir_declaration& alias) -> void {
        if (!seen.insert(&alias).second) return;
        const auto callees = scan_.operator_targets(alias, source_span{*alias.alias.begin(), alias.span.end});
        for (const auto* function : callees.functions) {
            if (function != &value && std::ranges::find(result.functions, function) == result.functions.end()) {
                result.functions.push_back(function);
            }
        }
        result.any_named.insert(callees.any_named.begin(), callees.any_named.end());
        for (const auto& [at, inner] : alias_templates_named(alias)) self(self, *inner);
    };
    const auto& named = alias_templates_named(value);
    auto first = named.begin();
    auto last = named.end();
    if (part) {
        first = std::ranges::lower_bound(named, line_column(part->begin), {},
                                         [](const auto& entry) { return entry.first; });
        last = std::ranges::upper_bound(first, named.end(), line_column(part->end), {},
                                        [](const auto& entry) { return entry.first; });
    }
    for (; first != last; ++first) expand(expand, *first->second);
    return result;
}

auto operator_need_finder::alias_templates_named(const ir_declaration& value) const
    -> const std::vector<std::pair<source_order, const ir_declaration*>>& {
    const auto [found, added] = alias_templates_named_.try_emplace(&value);
    if (!added) return found->second;
    for (const auto& binding : bindings_.of(value.symbol)) {
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
        const auto* alias = context_.declarations->of(binding.target->symbol);
        if (alias == nullptr) continue;
        if (alias->kind == declaration_kind::type && !alias->alias.empty() &&
            !alias->template_parameters.empty() && alias->alias.begin()) {
            found->second.emplace_back(line_column(binding.name->span.begin), alias);
        }
    }
    std::ranges::stable_sort(found->second, {}, [](const auto& entry) { return entry.first; });
    return found->second;
}

auto operator_need_finder::measured_operands(const source_span& span) const -> std::vector<source_span> {
    const auto& tokens = scan_.source_tokens();
    auto result = std::vector<source_span>{};
    auto at = std::lower_bound(tokens.begin(), tokens.end(), line_column(span.begin),
        [&](const auto* value, const auto& position) { return line_column(value->span.begin) < position; });
    for (; at != tokens.end() && line_column((*at)->span.begin) <= line_column(span.end); ++at) {
        if (((*at)->text != "sizeof" && (*at)->text != "alignof") || at + 1 == tokens.end() ||
            (*(at + 1))->text != "(") {
            continue;
        }
        auto close = at + 2;
        for (auto depth = 1; close != tokens.end(); ++close) {
            if ((*close)->text == "(") ++depth;
            else if ((*close)->text == ")" && --depth == 0) break;
        }
        if (close != tokens.end() && close > at + 2) {
            result.push_back({(*(at + 2))->span.begin, (*(close - 1))->span.begin});
        }
    }
    return result;
}

}
