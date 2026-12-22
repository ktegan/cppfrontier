#include "facts.hpp"

#include <algorithm>
#include <functional>

namespace cppfrontier {

auto held_arguments(const body_effect& effect) -> std::optional<std::vector<body_effect::store>> {
    if (!effect.known || !effect.stores_known) return std::nullopt;
    auto result = std::vector<body_effect::store>{};
    for (const auto& value : effect.stores) {
        if (value.into.operand != body_effect::object_operand) continue;
        if ((value.into.depth != 0 && !value.into.known) || value.from.operand < 0) return std::nullopt;
        result.push_back(value);
    }
    return result;
}

auto origin_of(const facts& known, const callee_info& callee) -> result_origin {
    auto result = result_origin{};
    result.parameters.resize(callee.parameters.size());
    if (callee.result == result_borrow::nothing || callee.constructor) return result;
    const auto marked = [](std::int32_t operand) { return body_effect::place{operand, 0, "", false}; };
    const auto bound = std::ranges::any_of(callee.lifetimebound, std::identity{});
    if (callee.object && (callee.object_lifetimebound || callee.result != result_borrow::derived)) {
        result.object = marked(body_effect::object_operand);
    }
    for (std::size_t index = 0; index < callee.lifetimebound.size() && index < result.parameters.size(); ++index) {
        if (callee.lifetimebound[index]) result.parameters[index] = marked(static_cast<std::int32_t>(index));
    }
    if (result.object || bound) return result;
    const auto effect = known.effect(callee.function, callee.dispatched);
    if (callee.object) result.object = effect.returns_object;
    for (std::size_t index = 0; index < effect.returns_parameters.size() && index < result.parameters.size(); ++index) {
        result.parameters[index] = effect.returns_parameters[index];
    }
    return result;
}

auto file_facts::in(cpp2_ref node) const -> cpp2_ref {
    if (node.file == 0) node.file = file_;
    else if (node.file == file_) node.file = 0;
    return node;
}

auto file_facts::out(const std::optional<cpp2_ref>& node) const -> std::optional<cpp2_ref> {
    if (!node || node->file != file_) return std::nullopt;
    auto result = *node;
    result.file = 0;
    return result;
}

auto file_facts::contexts(const cpp2_ref& entity) const -> std::vector<context_id> {
    return all_.contexts(in(entity));
}

auto file_facts::context_name(context_id context) const -> std::string { return all_.context_name(context); }

auto file_facts::type_of(const cpp2_ref& node, context_id context) const -> std::optional<type_ref> {
    return all_.type_of(in(node), context);
}

auto file_facts::category(const cpp2_ref& node, context_id context) const -> std::optional<value_category> {
    return all_.category(in(node), context);
}

auto file_facts::callee(const cpp2_ref& call, context_id context) const -> std::optional<callee_info> {
    auto result = all_.callee(in(call), context);
    if (result) result->cpp2_declaration = out(result->cpp2_declaration);
    return result;
}

auto file_facts::declaration(const cpp2_ref& name, context_id context) const -> std::optional<decl_ref> {
    return all_.declaration(in(name), context);
}

auto file_facts::pack(const cpp2_ref& node, context_id context) const -> std::vector<type_ref> {
    return all_.pack(in(node), context);
}

auto file_facts::narrowing(const cpp2_ref& node, context_id context) const -> std::optional<narrowing_conversion> {
    return all_.narrowing(in(node), context);
}

auto file_facts::type(type_ref value) const -> const type_info& { return all_.type(value); }

auto file_facts::decl(decl_ref value) const -> const decl_info& {
    const auto [found, added] = decls_.try_emplace(value);
    if (added) {
        found->second = all_.decl(value);
        found->second.cpp2 = out(found->second.cpp2);
    }
    return found->second;
}

auto file_facts::owns(type_ref value) const -> ownership { return all_.owns(value); }

auto file_facts::same(type_ref left, type_ref right) const -> bool { return all_.same(left, right); }

auto file_facts::satisfies(type_ref value, std::string_view concept_name) const -> std::optional<bool> {
    return all_.satisfies(value, concept_name);
}

auto unit_declaration_of(const check_input& input, decl_ref declaration) -> std::optional<unit_declaration> {
    if (input.unit == nullptr) {
        const auto& node = input.types->decl(declaration).cpp2;
        if (!node) return std::nullopt;
        return unit_declaration{input.program, *input.types, *node};
    }
    auto node = input.unit->all.decl(declaration).cpp2;
    if (!node || node->file >= input.unit->files.size()) return std::nullopt;
    const auto& file = input.unit->files[node->file];
    node->file = 0;
    return unit_declaration{file.program, file.types, *node};
}

}
