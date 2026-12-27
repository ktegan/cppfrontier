#include "trait_lookup.hpp"

#include "trait_names.hpp"

#include <algorithm>

namespace cppfrontier {

namespace {

using entry = scope_model::entry;
using entry_kind = scope_model::entry_kind;

// The trait or concept that `type` names, with its arguments.
auto instance_named(const type_id& type) -> trait_instance {
    if (type.kind != type_kind::name) return {};
    return {name_without_arguments(type), arguments_of(type)};
}

// The traits and concepts that bound the type `type`, the template parameter
// `parameter` or an associated type of it, in its declaration's requires
// clause, after `bound`.
auto bounds_of(const entry& parameter, std::string_view type, const trait_instance& bound)
    -> std::vector<trait_instance> {
    auto result = std::vector<trait_instance>{};
    if (!bound.name.empty()) result.push_back(bound);
    for (const auto& value : parameter.required) {
        auto arguments = arguments_of(value);
        if (arguments.empty() || arguments.front() != type) continue;
        arguments.erase(arguments.begin());
        result.push_back({name_without_arguments(value), std::move(arguments)});
    }
    return result;
}

}

auto applied_trait::substituted(std::vector<std::string> texts) const -> std::vector<std::string> {
    return with_names_replaced(std::move(texts), names, values);
}

auto trait_lookup::functions(std::string_view name, scope_point point,
                             const std::function<bool(const trait_function&)>& selects) const
    -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    // Whether a type satisfying `type`, or an associated type of it, implements `trait`.
    const auto names = [&](const type_id& type, scope_point at, const entry& trait) {
        auto reached = std::vector<const entry*>{};
        const auto add = [&](std::string_view bound) {
            const auto* found = scopes_.lookup(bound, at);
            if (found != nullptr) found = scopes_.resolve(*found);
            if (found != nullptr && std::ranges::find(reached, found) == reached.end()) reached.push_back(found);
        };
        if (type.kind == type_kind::name) add(name_without_arguments(type));
        for (auto index = std::size_t{0}; index < reached.size(); ++index) {
            if (reached[index] == &trait) return true;
            const auto* bounded = declaration(*reached[index]);
            if (bounded == nullptr) continue;
            for (const auto& value : bounded->trait.associated) add(value.bound.name);
        }
        return false;
    };
    // Whether `trait` constrains a template parameter, or a parameter
    // `x: _ is Trait`, of a scope around `point`.
    const auto constrains = [&](const entry& trait) {
        return scopes_.any_enclosing_entry(point, [&](const entry& value) {
            const auto* constraint = value.kind == entry_kind::template_parameter ? &value.concept_type
                : value.kind == entry_kind::parameter ? value.type.constraint() : nullptr;
            const auto satisfies = [&](const type_id& type) { return names(type, value.point(), trait); };
            return (constraint != nullptr && satisfies(*constraint)) || std::ranges::any_of(value.required, satisfies);
        });
    };
    for (const auto& [trait, declaration] : scopes_.traits()) {
        const auto& functions = declaration->trait.functions;
        const auto function = std::ranges::find(functions, name, &trait_function::name);
        if (function == functions.end() || !selects(*function)) continue;
        const auto* visible = scopes_.lookup(trait->name, point);
        if ((visible == nullptr || scopes_.resolve(*visible) != trait) && !constrains(*trait)) continue;
        const auto* found = scopes_.lookup(trait_names::functions(function->trait.name) + "::" + std::string{name}, point);
        if (found != nullptr && std::ranges::find(result, found) == result.end()) result.push_back(found);
    }
    return result;
}

auto trait_lookup::declaration(const entry& trait) const -> const ir_declaration* {
    for (const auto& [declared, declaration] : scopes_.traits()) {
        if (declared == &trait) return declaration;
    }
    return nullptr;
}

auto trait_lookup::applied(const trait_instance& bound, const std::string& type, scope_point point) const
    -> std::optional<applied_trait> {
    const auto* found = scopes_.lookup(bound.name, point);
    const auto* trait = found == nullptr ? nullptr : declaration(*scopes_.resolve(*found));
    if (trait == nullptr) return std::nullopt;
    // The first parameter of the concept is the implementing type.
    auto names = std::vector<std::string>{};
    for (auto index = std::size_t{1}; index < trait->template_parameters.size(); ++index) {
        names.push_back(trait->template_parameters[index].name);
    }
    auto values = bound.arguments;
    for (auto index = values.size(); index < names.size(); ++index) {
        const auto& parameter = trait->template_parameters[index + 1];
        if (!parameter.has_default()) break;
        auto known = std::vector{trait->template_parameters.front().name};
        known.insert(known.end(), names.begin(), names.begin() + static_cast<std::ptrdiff_t>(index));
        auto arguments = std::vector{type};
        arguments.insert(arguments.end(), values.begin(), values.end());
        values.push_back(with_names_replaced(parameter.default_type.empty() ? parameter.default_value.source()
                                                                            : parameter.default_type.text, known, arguments));
    }
    if (values.size() != names.size()) return std::nullopt;
    for (const auto& value : trait->trait.associated) {
        auto arguments = with_names_replaced(value.trait.arguments, names, values);
        names.push_back(value.name);
        values.push_back(trait_names::member_of({value.name, {value.trait.name, arguments}, {}}, type));
    }
    return applied_trait{trait, std::move(names), std::move(values)};
}

auto trait_lookup::associated_types(const type_id& name, scope_point point) const
    -> std::vector<associated_type> {
    auto result = std::vector<associated_type>{};
    if (!scopes_.has_traits() || name.kind != type_kind::name || name.is_global ||
        name.components.size() < 2 || name.components.front().has_arguments) {
        return result;
    }
    auto type = name.components.front().identifier;
    const auto* found = scopes_.lookup(type, point);
    if (found == nullptr || found->kind != entry_kind::template_parameter) return result;
    auto written = type;
    auto bound = instance_named(found->concept_type);
    for (auto index = std::size_t{1}; index < name.components.size(); ++index) {
        const auto& component = name.components[index];
        if (component.has_arguments) break;
        for (const auto& value : bounds_of(*found, written, bound)) {
            const auto trait = applied(value, type, index == 1 ? found->point() : point);
            if (!trait) continue;
            const auto& types = trait->declaration->trait.associated;
            const auto member = std::ranges::find(types, component.identifier, &associated_type::name);
            if (member == types.end() || member->is_self()) continue;
            result.push_back(*member);
            result.back().trait.arguments = trait->substituted(result.back().trait.arguments);
            result.back().bound.arguments = trait->substituted(result.back().bound.arguments);
            break;
        }
        if (result.size() != index) break;
        type = trait_names::member_of(result.back(), type);
        bound = result.back().bound;
        written += "::" + component.identifier;
    }
    return result;
}

auto trait_lookup::bounding_function(const type_id& type, std::string_view function,
                                     scope_point point) const -> std::optional<trait_function> {
    if (!scopes_.has_traits()) return std::nullopt;
    auto bounds = std::vector<trait_instance>{};
    if (const auto* constraint = type.constraint(); constraint != nullptr) {
        bounds.push_back(instance_named(*constraint));
    }
    else if (type.kind == type_kind::name && !type.components.empty()) {
        const auto* parameter = scopes_.lookup(type.components.front().identifier, point);
        if (parameter == nullptr || parameter->kind != entry_kind::template_parameter) return std::nullopt;
        const auto associated = associated_types(type, point);
        if (associated.size() + 1 != type.components.size()) return std::nullopt;
        bounds = bounds_of(*parameter, type.text, associated.empty() ? instance_named(parameter->concept_type)
                                                                     : associated.back().bound);
    }
    auto result = std::optional<trait_function>{};
    for (const auto& bound : bounds) {
        const auto trait = applied(bound, type.text, point);
        if (!trait) continue;
        const auto& functions = trait->declaration->trait.functions;
        const auto found = std::ranges::find(functions, function, &trait_function::name);
        if (found == functions.end()) continue;
        auto arguments = trait->substituted(found->trait.arguments);
        if (!result) {
            result = *found;
            result->trait.arguments = std::move(arguments);
        }
        // Of several instances of a generic trait, the arguments of the call
        // choose where their types tell the instance.
        else if (result->trait.name == found->trait.name && result->trait.arguments != arguments &&
                 std::ranges::all_of(found->trait.arguments, [&](const auto& value) {
                     return std::ranges::find(found->parameters, value, [](const auto& parameter) {
                         return parameter.type.text;
                     }) != found->parameters.end();
                 })) {
            result->trait.arguments.clear();
        }
    }
    return result;
}

auto trait_lookup::static_function(const type_id& name, scope_point point) const
    -> std::optional<trait_instance> {
    if (!scopes_.has_traits() || name.kind != type_kind::name || name.components.size() < 2) return std::nullopt;
    const auto& function = name.components.back().identifier;
    if (std::ranges::none_of(scopes_.traits(), [&](const auto& trait) {
            const auto& functions = trait.second->trait.functions;
            const auto found = std::ranges::find(functions, function, &trait_function::name);
            return found != functions.end() && found->is_static;
        })) {
        return std::nullopt;
    }
    const auto separator = name.text.rfind("::", name.components.back().has_arguments
        ? name.text.rfind(function + "<") : std::string::npos);
    const auto type = parse_type(name.text.substr(0, separator));
    const auto instance = [&](const std::string& found, std::vector<std::string> arguments) {
        arguments.insert(arguments.begin(), type.text);
        return trait_instance{found, std::move(arguments)};
    };
    if (const auto found = bounding_function(type, function, point)) {
        if (!found->is_static) return std::nullopt;
        return instance(trait_names::functions(found->trait.name) + "::" + function, found->trait.arguments);
    }
    if (type.kind != type_kind::fundamental) {
        const auto* found = scopes_.lookup(name_without_arguments(type), point);
        if (found != nullptr) found = scopes_.resolve(*found);
        if (found == nullptr || found->kind != entry_kind::type || !found->bases.empty() ||
            scopes_.member(*found, function) != nullptr) {
            return std::nullopt;
        }
    }
    const auto found = functions(function, point, &trait_function::is_static);
    if (found.size() != 1) return std::nullopt;
    // A constant of a generic trait has no instance that `T::size` tells.
    if (found.front()->kind != entry_kind::function && found.front()->template_parameters.size() > 1) return std::nullopt;
    return instance(scopes_.qualified_name(*found.front()), {});
}

}
