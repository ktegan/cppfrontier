#include <cppfrontier/include_policy.hpp>
#include <cppfrontier/pipeline.hpp>
#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include "ir_walk.hpp"
#include "lowering.hpp"
#include "lowering_detail.hpp"
#include "autodiff_metafunction.hpp"
#include "cpp1_expression_renderer.hpp"
#include "cpp1_text.hpp"
#include "declaration_bindings.hpp"
#include "declaration_order.hpp"
#include "generated_members.hpp"
#include "mentions.hpp"
#include "no_return.hpp"
#include "operator_calls.hpp"
#include "parser_context.hpp"

namespace cppfrontier {

namespace {

auto ends_with_namespace_wildcard(std::string_view name) -> bool {
    return name.ends_with("::_");
}

}

auto render_name(std::string_view name) -> std::string {
    return cpp1_identifier(name);
}

namespace {

// A qualified name `a::b` as written, with each identifier spelled as in Cpp1.
auto render_qualified_name(std::string_view name) -> std::string {
    const auto word = [](char value) {
        return value == '_' || std::isalnum(static_cast<unsigned char>(value)) != 0;
    };
    auto result = std::string{};
    for (auto position = std::size_t{0}; position < name.size();) {
        if (!word(name[position])) {
            result += name[position++];
            continue;
        }
        auto end = position;
        while (end < name.size() && word(name[end])) ++end;
        const auto identifier = name.substr(position, end - position);
        result += std::isdigit(static_cast<unsigned char>(identifier.front())) != 0
            ? std::string{identifier} : render_name(identifier);
        position = end;
    }
    return result;
}

}

auto render_using(std::string_view name) -> std::string {
    const auto namespace_wildcard = ends_with_namespace_wildcard(name);
    auto target = std::string{name};
    if (namespace_wildcard) target.resize(target.size() - 3);
    return "using " + (namespace_wildcard ? std::string{"namespace "} : std::string{}) +
        render_qualified_name(target) + ";";
}

auto namespace_head(std::string_view name) -> std::string {
    return name == "_" ? "namespace" : "namespace " + render_name(name);
}

namespace {

// A local named `_` gets a name unique by its position, as a namespace-scope
// object or data member does in the IR.
auto render_object_name(std::string_view name, source_position position) -> std::string {
    return name == "_" ? anonymous_object_name(position) : render_name(name);
}

auto render_parameter_name(const parameter& value, std::size_t ordinal) -> std::string {
    if (value.name == "_") return "unnamed_param_" + std::to_string(ordinal);
    return lowering_detail::tag_name(value.name_span.begin, value.name, render_name(value.name));
}

// The node of a parameter, from its name to the end of its type.
auto parameter_node(const parameter& value) -> std::optional<cpp2_ref> {
    auto span = value.name_span;
    if (value.type.written() && span.end < value.type.span.end) span.end = value.type.span.end;
    return lowering_detail::source_node(span, node_kind::parameter);
}

// A Cpp1 template parameter `kind name = default_argument`.
struct cpp1_template_parameter final {
    std::string kind;
    // A non-type parameter's type.
    std::optional<type_id> value_type;
    std::string name;
    std::string default_argument;
    bool is_variadic = false;
};

// A type alias's target is a type position.
auto alias_type_options(const cpp1_expression_options& options) -> expression_grammar {
    return grammar_of(options.lowering().experiments);
}

auto render_default_argument(const parsed_expression& text, const type_id& type,
                             const lowering_context* context,
                             const scope_model* scopes = nullptr, scope_point point = {},
                             bool member_calls = false)
    -> std::string;

auto render_template_arguments(const ir_declaration& type) -> std::string;
auto is_defaulted_comparison(const ir_declaration& declaration) -> bool;

// Replaces each whole name `name` in `type` with `value`.
auto substitute_name(type_id& type, std::string_view name, const type_id& value) -> void {
    if (type.kind == type_kind::name && !type.is_global && type.components.size() == 1 &&
        type.components.front().identifier == name && !type.components.front().has_arguments) {
        type = value;
        return;
    }
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) substitute_name(argument, name, value);
    }
    for (auto& child : type.children) substitute_name(child, name, value);
}

// Outside the bodies of the types `outside` encloses, innermost first, a
// template head names their type aliases by their values and their nested
// types qualified, `template<T N>` for `N: count` with `count: type == T`,
// since Cpp1 does not match a head that names an alias of a class template
// qualified, `typename tpl<T>::count`, with the head in the class.
auto qualify_outside(type_id& type, const enclosing_type* outside, const scope_model* scopes)
    -> void {
    auto chain = std::vector<const ir_declaration*>{};
    for (const auto* scope = outside; scope != nullptr; scope = scope->outer) {
        chain.insert(chain.begin(), scope->type);
    }
    const auto is_alias = [](const ir_declaration& nested) {
        return nested.kind == declaration_kind::type && !nested.alias.empty() &&
            nested.template_parameters.empty();
    };
    // An alias's value may name another alias. Each round substitutes one
    // alias deeper, so without a cycle, `A: type == B; B: type == A;`, a
    // round past the number of aliases substitutes nothing.
    auto aliases = std::size_t{0};
    for (const auto* scope : chain) aliases += static_cast<std::size_t>(std::ranges::count_if(scope->members, is_alias));
    for (auto round = std::size_t{0}; round <= aliases; ++round) {
        auto substituted = false;
        for (auto index = chain.size(); index-- != 0;) {
            for (const auto& nested : chain[index]->members) {
                if (!is_alias(nested) || !mentions_name(type, nested.name)) continue;
                const auto point = scopes != nullptr && nested.symbol != invalid_symbol
                    ? scopes->outside(nested.symbol) : scope_point{};
                substitute_name(type, nested.name,
                                parse_dependent_type(nested.alias.source(), scopes, point));
                substituted = true;
            }
        }
        if (!substituted) break;
    }
    auto qualifiers = std::vector<std::pair<std::string, bool>>{};
    for (const auto* scope : chain) {
        const auto& [qualifier, dependent] = qualifiers.empty()
            ? std::pair<std::string, bool>{} : qualifiers.back();
        qualifiers.emplace_back(
            qualifier + render_name(scope->name) + render_template_arguments(*scope) + "::",
            dependent || !scope->template_parameters.empty());
    }
    for (auto index = chain.size(); index-- != 0;) {
        for (const auto& nested : chain[index]->members) {
            if (nested.kind != declaration_kind::type || is_alias(nested)) continue;
            qualify_name(type, nested.name, parse_type(qualifiers[index].first + nested.name),
                         qualifiers[index].second);
        }
    }
}

// A default value's names are looked up at `point`; a value parameter's type
// is qualified for a head outside the types `outside` encloses.
auto render_template_parameter(const template_parameter& parameter,
                               const lowering_context* context,
                               const scope_model* scopes = nullptr, scope_point point = {},
                               const enclosing_type* outside = nullptr)
    -> cpp1_template_parameter {
    auto result = cpp1_template_parameter{};
    if (!parameter.is_type_parameter()) {
        result.value_type = parameter.type;
        qualify_outside(*result.value_type, outside, scopes);
    }
    result.kind = parameter.is_type_parameter() ? "typename"
                                                : render_cpp1_type(*result.value_type, context);
    result.name = lowering_detail::tag_name(parameter.name_span.begin, parameter.name,
                                            render_name(parameter.name));
    if (!parameter.default_type.empty()) {
        result.default_argument = render_cpp1_type(parameter.default_type, context);
    }
    else if (!parameter.default_value.empty()) {
        // A call in a template head is not a lambda, as in a template's signature.
        result.default_argument = render_default_argument(parameter.default_value, parameter.type,
                                                          context, scopes, point, true);
    }
    result.is_variadic = parameter.is_variadic;
    return result;
}

// `<kind name, ...>`; `suffix` keeps unnamed parameters of a member template
// distinct from those of its type.
auto render_template_parameter_list(const std::vector<cpp1_template_parameter>& parameters,
                                    const lowering_context* context, std::string_view suffix = {})
    -> std::string {
    auto result = std::string{"<"};
    for (auto index = std::size_t{0}; index < parameters.size(); ++index) {
        const auto& parameter = parameters[index];
        if (index != 0) result += ", ";
        auto name = parameter.name;
        if (name.empty()) name = "UnnamedTemplateParam" + std::to_string(index + 1) + std::string{suffix};
        // A function pointer declarator encloses the name: `int(*F)(int)`.
        if (parameter.value_type &&
            !render_cpp1_type_declaration(*parameter.value_type, name, context).ends_with(name)) {
            result += render_cpp1_type_declaration(*parameter.value_type,
                                                   (parameter.is_variadic ? "..." : "")
                                                       + name, context);
        }
        else {
            result += parameter.kind + (parameter.is_variadic ? " ..." : " ") + name;
        }
        if (!parameter.default_argument.empty()) result += " = " + parameter.default_argument;
    }
    return result + ">";
}

auto render_template_parameters(const std::vector<cpp1_template_parameter>& parameters,
                                const lowering_context* context, std::string_view suffix = {})
    -> std::string {
    if (parameters.empty()) return {};
    return "template" + render_template_parameter_list(parameters, context, suffix) + " ";
}

auto render_template_parameters(const std::vector<template_parameter>& parameters,
                                const lowering_context* context) -> std::string {
    auto rendered = std::vector<cpp1_template_parameter>{};
    for (const auto& parameter : parameters) {
        rendered.push_back(render_template_parameter(parameter, context));
    }
    return render_template_parameters(rendered, context);
}

// The template arguments `<T, Ts...>` naming a declaration's own template parameters.
auto render_template_arguments(const ir_declaration& type) -> std::string {
    if (type.template_parameters.empty()) return {};
    const auto suffix = type.scope == declaration_scope::type_scope ? "_" + type.name : "";
    auto result = std::string{"<"};
    for (auto index = std::size_t{0}; index < type.template_parameters.size(); ++index) {
        const auto& parameter = type.template_parameters[index];
        if (index != 0) result += ", ";
        auto name = render_name(parameter.name);
        if (name.empty()) name = "UnnamedTemplateParam" + std::to_string(index + 1) + suffix;
        result += name + (parameter.is_variadic ? "..." : "");
    }
    return result + ">";
}

auto parameter_unused_prefix(const parameter& value) -> std::string_view {
    return value.name == "_" ? "[[maybe_unused]] " : "";
}

}

auto using_declared_name(const ir_declaration& declaration) -> std::string {
    const auto& name = declaration.using_name;
    const auto separator = name.rfind("::");
    return separator == std::string::npos ? name : name.substr(separator + 2);
}

declaration_index::declaration_index(const ir_program& program) {
    const auto visit = [&](const auto& self, const ir_declaration& value,
                           const ir_declaration* parent) -> void {
        if (value.symbol != invalid_symbol) by_symbol_.emplace(value.symbol, &value);
        if (parent != nullptr) parents_.emplace(&value, parent);
        for (const auto& member : value.members) self(self, member, &value);
    };
    for (const auto& declaration : program.declarations) visit(visit, declaration, nullptr);
}

auto declaration_index::of(symbol_id symbol) const -> const ir_declaration* {
    const auto found = by_symbol_.find(symbol);
    return found == by_symbol_.end() ? nullptr : found->second;
}

auto declaration_index::parent(const ir_declaration& declaration) const -> const ir_declaration* {
    const auto found = parents_.find(&declaration);
    return found == parents_.end() ? nullptr : found->second;
}

auto declaration_index::within(const ir_declaration& inner, const ir_declaration& outer) const
    -> bool {
    for (const auto* at = &inner; at != nullptr; at = parent(*at)) {
        if (at == &outer) return true;
    }
    return false;
}

namespace {

// The declaration a binding names, by the index of `context`; null if none.
auto bound_declaration(const declaration_binding& binding, const lowering_context& context)
    -> const ir_declaration* {
    if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
        context.declarations == nullptr) {
        return nullptr;
    }
    return context.declarations->of(binding.target->symbol);
}

// Adds to `held` the types the type alias `alias` holds whole or qualifies a
// name by, by its bindings, through the aliases among them.
auto add_alias_held(const ir_declaration& alias, const lowering_context& context,
                    std::vector<const ir_declaration*>& held,
                    std::set<const ir_declaration*>& seen) -> void {
    if (!seen.insert(&alias).second || context.bindings == nullptr) return;
    for (const auto& binding : context.bindings->of(alias.symbol)) {
        const auto* target = bound_declaration(binding, context);
        if (target == nullptr || target->kind != declaration_kind::type) continue;
        if (!target->alias.empty()) {
            add_alias_held(*target, context, held, seen);
            continue;
        }
        if (binding.held || binding.name->use == name_use::qualifier) held.push_back(target);
    }
}

}

namespace {

// The nested types of `type` defined after it, by the bindings of their
// declarations: one whose data members, at any depth, need `type` complete,
// other than to qualify a name, or need complete or defined what is in
// another so defined, or those in `late`; and one whose template head,
// signatures, data members' types or type aliases evaluate a member
// function of `type` or of a type in it, which is defined only once `type`
// is complete, when `type` needs it complete in none of its own members'
// declarations.
auto nested_types_after(const ir_declaration& type, const lowering_context& context,
                                      const std::set<const ir_declaration*>* late)
    -> std::vector<const ir_declaration*> {
    if (context.bindings == nullptr || context.declarations == nullptr) return {};
    const auto& index = *context.declarations;
    const auto& bindings = *context.bindings;
    auto nested = std::vector<const ir_declaration*>{};
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::type && member.alias.empty()) nested.push_back(&member);
    }
    if (nested.empty()) return {};
    // The nested type of `type` that is or holds `value`; null if none.
    const auto child_of = [&](const ir_declaration& value) -> const ir_declaration* {
        for (const auto* at = &value; at != nullptr;) {
            const auto* parent = index.parent(*at);
            if (parent == &type) {
                return at->kind == declaration_kind::type && at->alias.empty() ? at : nullptr;
            }
            at = parent;
        }
        return nullptr;
    };
    // The bindings of a declaration's text that are evaluated or needed
    // complete where it is declared.
    const auto declared_in = [](const ir_declaration& owner, const declaration_binding& binding) {
        return binding.piece == binding_piece::template_head ||
            binding.piece == binding_piece::signature || binding.piece == binding_piece::type ||
            (binding.piece == binding_piece::value && owner.kind == declaration_kind::type &&
             !owner.alias.empty());
    };
    // For each nested type, the nested types (or `type`) whose declarations
    // its own need, and whether it evaluates a member function in `type`.
    auto needs = std::map<const ir_declaration*, std::set<const ir_declaration*>>{};
    auto evaluates = std::set<const ir_declaration*>{};
    for (const auto* member : nested) {
        auto& needed = needs[member];
        const auto add = [&](const ir_declaration& target) {
            if (&target == &type) needed.insert(&type);
            else if (const auto* child = child_of(target); child != nullptr && child != member) {
                needed.insert(child);
            }
        };
        const auto visit = [&](const auto& self, const ir_declaration& value) -> void {
            for (const auto& binding : bindings.of(value.symbol)) {
                const auto* target = bound_declaration(binding, context);
                const auto alias = target != nullptr && target->kind == declaration_kind::type &&
                    !target->alias.empty();
                if (target == nullptr ||
                    (!alias && (!index.within(*target, type) || index.within(*target, *member)))) {
                    continue;
                }
                if (binding.need == binding_need::defined && declared_in(value, binding) &&
                    target->kind == declaration_kind::function) {
                    evaluates.insert(member);
                    add(*target);
                }
                if (value.kind != declaration_kind::object || value.is_lazy ||
                    binding.piece != binding_piece::type || binding.need != binding_need::complete ||
                    (binding.name->use == name_use::qualifier && index.within(*member, *target))) {
                    continue;
                }
                if (alias) {
                    auto held = std::vector<const ir_declaration*>{};
                    auto seen = std::set<const ir_declaration*>{};
                    add_alias_held(*target, context, held, seen);
                    for (const auto* inner : held) {
                        if (index.within(*inner, type) && !index.within(*inner, *member)) add(*inner);
                    }
                    continue;
                }
                add(*target);
            }
            for (const auto& inner : value.members) self(self, inner);
        };
        visit(visit, *member);
    }
    // The nested types that the declarations of `type`'s other members need
    // complete or evaluate, which are defined in it.
    auto in_class = std::set<const ir_declaration*>{};
    for (const auto& binding : bindings.of(type.symbol)) {
        const auto* target = bound_declaration(binding, context);
        if (target == nullptr || binding.need == binding_need::declared) continue;
        if (const auto* child = child_of(*target)) in_class.insert(child);
    }
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::type && member.alias.empty()) continue;
        for (const auto& binding : bindings.of(member.symbol)) {
            const auto* target = bound_declaration(binding, context);
            if (target == nullptr || binding.need == binding_need::declared ||
                !(declared_in(member, binding) || (member.kind == declaration_kind::object &&
                                                   binding.piece == binding_piece::value))) {
                continue;
            }
            if (const auto* child = child_of(*target)) in_class.insert(child);
        }
    }
    auto after = std::set<const ir_declaration*>{};
    auto pending = std::vector<const ir_declaration*>{};
    for (const auto* member : nested) {
        if ((late != nullptr && late->contains(member)) || needs[member].contains(&type) ||
            (evaluates.contains(member) && !in_class.contains(member))) {
            after.insert(member);
            pending.push_back(member);
        }
    }
    auto users = std::multimap<const ir_declaration*, const ir_declaration*>{};
    for (const auto& [member, needed] : needs) {
        for (const auto* other : needed) users.emplace(other, member);
    }
    while (!pending.empty()) {
        const auto* placed = pending.back();
        pending.pop_back();
        for (auto [user, last] = users.equal_range(placed); user != last; ++user) {
            if (after.insert(user->second).second) pending.push_back(user->second);
        }
    }
    auto position = std::unordered_map<const ir_declaration*, std::size_t>{};
    for (std::size_t at = 0; at < nested.size(); ++at) position.emplace(nested[at], at);
    auto order = std::vector<const ir_declaration*>{};
    auto placed = std::set<const ir_declaration*>{};
    for (const auto* member : nested) {
        visit_needs_first(member,
            [&](const ir_declaration* value) {
                return after.contains(value) && placed.insert(value).second;
            },
            [&](const ir_declaration* value) {
                auto named = std::vector<const ir_declaration*>{};
                for (const auto* other : needs[value]) {
                    if (other != &type) named.push_back(other);
                }
                std::ranges::sort(named, {}, [&](const ir_declaration* other) {
                    return position.at(other);
                });
                return std::optional{std::move(named)};
            },
            [&](const ir_declaration* value) { order.push_back(value); });
    }
    return order;
}

}

auto nested_types_defined_after(const ir_declaration& type, const lowering_context* context,
                                const std::set<const ir_declaration*>* late)
    -> std::vector<const ir_declaration*> {
    return nested_types_after(type, context_or_default(context), late);
}

namespace {

// The names in the template parameter defaults of `declaration`.
auto mentions_template_parameter(const std::vector<template_parameter>& parameters,
                                 const type_id& type) -> bool {
    return std::any_of(parameters.begin(), parameters.end(), [&](const auto& parameter) {
        return !parameter.name.empty() && mentions_name(type, parameter.name);
    });
}

// A type naming any of the function's template parameters, including a
// non-type one such as `N` in `std::array<T, N>`: `cpp2::impl::in<...>` would
// make it non-deducible.
auto is_dependent_parameter_type(const declaration_signature& declaration, const type_id& type)
    -> bool {
    return mentions_template_parameter(declaration.template_parameters, type);
}

// A function expression's type naming a template parameter of a function
// template it is written in, which is `T const&` as in that function and in
// every function type written there.
auto names_enclosing_function_template_parameter(const ir_declaration& declaration,
                                                 const type_id& type) -> bool {
    const auto& names = declaration.enclosing_function_template_names;
    return std::any_of(names.begin(), names.end(),
        [&](const std::string& name) { return mentions_name(type, name); });
}

auto is_member_that(const ir_declaration& declaration, std::size_t index) -> bool {
    return declaration.scope == declaration_scope::type_scope && index == 1 &&
        that_parameter(declaration) != nullptr;
}

auto is_empty_initializer(std::string_view text) -> bool {
    auto first = std::size_t{0};
    while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first]))) ++first;
    auto last = text.size();
    while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1]))) --last;
    if (last - first < 2) return false;
    const auto opening = text[first];
    const auto closing = text[last - 1];
    if (!((opening == '(' && closing == ')') || (opening == '{' && closing == '}'))) {
        return false;
    }
    for (auto position = first + 1; position < last - 1; ++position) {
        if (!std::isspace(static_cast<unsigned char>(text[position]))) return false;
    }
    return true;
}

// The expression `parsed` holds when it is one, else its root sequence.
auto single_expression(const expression_text& parsed) -> const expression& {
    return parsed.root.kind == expression_kind::sequence && parsed.root.children.size() == 1
        ? parsed.root.children.front() : parsed.root;
}

// Whether `text` is one parenthesized expression list, such as `(1, 2)`.
auto is_expression_list(const parsed_expression& text) -> bool {
    const auto& root = single_expression(text.tree());
    return root.kind == expression_kind::group && root.first == 0 &&
        root.last == text.tree().tokens.size();
}

auto render_object_initializer(const parsed_expression& text,
                               cpp1_expression_options expression_options) -> std::string {
    if (text.empty() || is_empty_initializer(text.source())) return "{}";
    if (is_expression_list(text)) {
        const auto rendered = render_cpp1_expression(text, expression_options);
        return "{" + (rendered.size() >= 2 && rendered.front() == '(' &&
                      rendered.back() == ')'
            ? lowering_detail::retagged(rendered, rendered.substr(1, rendered.size() - 2), 1)
            : rendered) + "}";
    }
    const auto rendered = render_cpp1_expression(text, expression_options);
    if (rendered.size() >= 2 && rendered.front() == '{' && rendered.back() == '}') {
        return rendered;
    }
    return "{" + rendered + "}";
}

// Whether `text` is a list `(a, b)` of two or more elements or a pack
// expansion `(xs...)`; `(x)` and `(x,)` are grouping. Cpp2 has no comma
// operator, so a list is list-initialized.
auto is_list_expression(const parsed_expression& text) -> bool {
    const auto& tree = text.tree();
    const auto& root = single_expression(tree);
    if (root.kind != expression_kind::group || root.first != 0 ||
        root.last != tree.tokens.size()) {
        return false;
    }
    return !root.children.empty() && is_list_group(tree.tokens, root);
}

// Whether `type` names a type declared here at or after `from`, or one of
// `late`, other than one of `enclosing`, outside a pointer, a standard smart
// pointer or a function type: one that may not be defined yet.
auto names_undefined_type(const type_id& type, const scope_model& scopes, scope_point point,
                          const enclosing_type* enclosing, source_position from,
                          const std::set<const ir_declaration*>* late) -> bool {
    if (type.kind == type_kind::pointer || type.kind == type_kind::function) return false;
    if (type.kind == type_kind::name) {
        const auto& first = type.components.front().identifier;
        if (type.components.size() == 2 && first == "std" &&
            std::set<std::string_view>{"unique_ptr", "shared_ptr", "weak_ptr"}.contains(
                type.components.back().identifier)) {
            return false;
        }
        auto name = std::string{};
        for (const auto& component : type.components) {
            name += (name.empty() ? "" : "::") + component.identifier;
            for (const auto& argument : component.arguments) {
                if (names_undefined_type(argument, scopes, point, enclosing, from, late)) return true;
            }
        }
        const auto* found = first == "std" ? nullptr : scopes.lookup(name, point);
        const auto* named = found != nullptr && found->kind == scope_model::entry_kind::type
            ? scopes.aliased(*found) : nullptr;
        if (named != nullptr && (std::pair{named->span.begin.line, named->span.begin.column} >=
                                     std::pair{from.line, from.column} ||
                                 (late != nullptr &&
                                  std::ranges::any_of(*late, [&](const ir_declaration* type) {
                                      return type->symbol == named->symbol;
                                  })))) {
            auto inside = false;
            for (const auto* outer = enclosing; !inside && outer != nullptr; outer = outer->outer) {
                inside = outer->type->symbol == named->symbol;
            }
            if (!inside) return true;
        }
    }
    return std::ranges::any_of(type.children, [&](const type_id& child) {
        return names_undefined_type(child, scopes, point, enclosing, from, late);
    });
}

// Whether the data member `member` is a `std::vector`, `std::list` or
// `std::forward_list` default-initialized by `()` that holds a type that may
// not be defined yet: one declared after its outermost enclosing type or, as
// that type moves ahead of an earlier one, `ahead_of`, after that one (two
// types that hold each other in vectors), or one of `late`, defined with the
// function definitions. It has no default member initializer, which
// would name the container's constructor where that type is incomplete,
// which the standard library forbids; default initialization constructs it
// as `{}` does, also for a `const` one or one named through an alias.
auto default_holds_incomplete(const ir_declaration& member, const scope_model* scopes,
                              const enclosing_type* enclosing, const ir_declaration* ahead_of,
                              const std::set<const ir_declaration*>* late) -> bool {
    if (scopes == nullptr || enclosing == nullptr || !is_empty_initializer(member.body.source())) {
        return false;
    }
    const auto point = scopes->inside(member.symbol);
    auto type = unaliased(member.type, *scopes, point);
    while (type.kind == type_kind::constant && !type.children.empty()) {
        auto held = std::move(type.children.front());
        type = std::move(held);
    }
    if (type.kind != type_kind::name || type.components.size() != 2 ||
        type.components.front().identifier != "std" ||
        !std::set<std::string_view>{"vector", "list", "forward_list"}.contains(
            type.components.back().identifier)) {
        return false;
    }
    auto outermost = enclosing;
    while (outermost->outer != nullptr) outermost = outermost->outer;
    const auto from = (ahead_of != nullptr ? ahead_of : outermost->type)->span.begin;
    return std::ranges::any_of(type.components.back().arguments, [&](const type_id& argument) {
        return names_undefined_type(argument, *scopes, point, enclosing, from, late);
    });
}

// Whether `text` is list-initialized where a braced list is expected: `()`, or
// a parenthesized expression list.
auto is_braced_initializer(const parsed_expression& text) -> bool {
    return is_empty_initializer(text.source()) || is_expression_list(text);
}

// Whether `text` is a list, `()` or `(a, b)`; `(x)` is grouping.
auto is_list_initializer(const parsed_expression& text) -> bool {
    return is_empty_initializer(text.source()) || is_list_expression(text);
}

// An initializer rendered once: a list `()`, `(a, b)` or `((a, b))` braced,
// `{a, b}`, or `single`, the one value of `x` or `(x)`, without the
// parentheses.
struct rendered_initializer final {
    std::string text;
    bool single = false;
};

auto render_initializer(const parsed_expression& text, cpp1_expression_options options)
    -> rendered_initializer {
    if (text.empty() || is_list_initializer(text)) {
        return {render_object_initializer(text, options)};
    }
    auto rendered = render_cpp1_expression(text, options);
    if (is_expression_list(text)) {
        if (rendered.size() >= 2 && rendered.front() == '(' && rendered.back() == ')') {
            rendered = lowering_detail::retagged(rendered, rendered.substr(1, rendered.size() - 2), 1);
        }
        // A grouped list `((a, b))` is the one element `{{a, b}}`.
        const auto nested = rendered.size() >= 2 && rendered.front() == '{' &&
            rendered.back() == '}';
        return nested ? rendered_initializer{"{" + rendered + "}"}
                      : rendered_initializer{std::move(rendered), true};
    }
    if (rendered.size() >= 2 && rendered.front() == '{' && rendered.back() == '}') {
        return {std::move(rendered)};
    }
    return {std::move(rendered), true};
}

// Whether `T{x}` initializing `type` from the one value `text` may take an
// `x` that is already a `T` as the one element of an initializer_list.
auto initializes_through_braced(const type_id& type, const parsed_expression& text,
                                const cpp1_expression_options& options) -> bool {
    return !text.empty() && initializes_through_braced(type, text.tree().tokens,
        single_expression(text.tree()), options.scopes, options.point);
}

// `cpp2::impl::braced<T>(x)`, which is `T{x}` unless `x` is already a `T`.
auto braced_call(const type_id& type, std::string_view value,
                 const lowering_context* context) -> std::string {
    return "cpp2::impl::braced<" + render_cpp1_type(type, context) + ">(" + std::string{value} +
        ")";
}

// The value of the alias `declaration`, which knows where it is written.
auto written_alias(const ir_declaration& declaration) -> parsed_expression {
    return declaration.alias;
}

// Where the value of the alias `declaration` is written, or nothing.
auto alias_span(const ir_declaration& declaration) -> source_span {
    return declaration.alias.begin() ? source_span{*declaration.alias.begin(), declaration.span.end}
                                   : source_span{};
}

// The initializer after the declarator of an object of `type`: a list is
// braced, `{a, b}`; one value `x` or `(x)` is `= x` for a deduced type, so
// `auto w = v;` copies `v`, `= cpp2::impl::braced<T>(x)` where `T{x}` may take
// an `x` of type `T` as an initializer_list's element, and otherwise `{x}`,
// which rejects narrowing and may call an explicit constructor.
auto render_declared_initializer(const parsed_expression& text, const type_id& type,
                                 cpp1_expression_options options) -> std::string {
    auto value = render_initializer(text, options);
    if (!value.single) return std::move(value.text);
    if (type.is_wildcard()) return "= " + value.text;
    if (initializes_through_braced(type, text, options)) {
        return "= " + braced_call(type, value.text, options.context);
    }
    return "{" + value.text + "}";
}

// The default initializer of a data member of `type`, as for an object,
// except that one value of a type that may be a reference is
// `= cpp2::impl::braced<T>(x)`, which rejects binding a temporary that the
// member would outlive.
auto render_member_initializer(const parsed_expression& text, const type_id& type,
                               cpp1_expression_options options) -> std::string {
    if (text.empty() || is_list_initializer(text) ||
        !may_be_reference_type(type, options.scopes, options.point)) {
        return render_declared_initializer(text, type, std::move(options));
    }
    auto value = render_initializer(text, options);
    return value.single ? "= " + braced_call(type, value.text, options.context)
                        : std::move(value.text);
}

// The value `T{x}` of `type`, spelled `spelling{x}`, from `text`: as
// `cpp2::impl::braced<T>(x)` for one value where `T{x}` may take an `x` of
// type `T` as an initializer_list's element.
auto render_typed_initializer(const parsed_expression& text, const type_id& type,
                              std::string_view spelling, cpp1_expression_options options)
    -> std::string {
    auto value = render_initializer(text, options);
    if (!value.single) return std::string{spelling} + value.text;
    if (!text.empty() && value_initializes_through_braced(type, text.tree().tokens,
            single_expression(text.tree()), options.scopes, options.point)) {
        return braced_call(type, value.text, options.context);
    }
    return std::string{spelling} + "{" + value.text + "}";
}

// A returned list `(a, b)` or `(x)` of a function with one typed return,
// whose return type `function` holds.
auto render_returned_initializer(const parsed_expression& text, const lowering_options& function,
                                 const cpp1_expression_options& options) -> std::string {
    if (is_list_initializer(text) || function.declared_return_type == nullptr) {
        return (is_list_initializer(text) ? function.braced_return_type
                                          : function.grouped_return_type) +
            render_object_initializer(text, options);
    }
    // A type that may be a reference, also an enclosing type's template
    // parameter, is `cpp2::impl::braced<T>(x)`, which binds one and may call
    // an explicit constructor, or for a constant
    // `cpp2::impl::braced_constant<T>{x}`, which also binds one, and is `T{x}`
    // for another type, whose narrowing checks the constant's value.
    const auto& type = *function.declared_return_type;
    const auto constant = !text.empty() &&
        is_constant_value(text.tree().tokens, single_expression(text.tree()), options.scopes,
                          options.point);
    if (function.grouped_return_type.empty() ||
        (constant && may_be_reference_type(type, options.scopes, options.point, true))) {
        const auto value = render_initializer(text, options).text;
        return constant ? "cpp2::impl::braced_constant<" +
                render_cpp1_type(type, options.context) + ">{" + value + "}"
                        : braced_call(type, value, options.context);
    }
    return render_typed_initializer(text, type, function.grouped_return_type, options);
}

// `T` as it begins `T{items}`, or `std::type_identity_t<T>` when `T` is not a
// simple type specifier, such as `int const*`.
auto value_initialized_type(const type_id& type, const lowering_context* context) -> std::string {
    const auto spelling = render_cpp1_type(type, context);
    return is_simple_type_specifier(type) ? spelling : "std::type_identity_t<" + spelling + ">";
}

// The type that a braced value initializing `type` names, or empty for a
// deduced type or a reference (`cpp1_ref<T>` or an alias of one), which a
// braced value binds and `T{x}` does not.
auto braced_value_type(const type_id& type, const scope_model* scopes, scope_point point,
                       const lowering_context* context) -> std::string {
    const auto reference = scopes != nullptr ? is_reference_type(type, *scopes, point)
        : type.kind == type_kind::name && !type.components.empty() &&
            (type.components.back().identifier == "cpp1_ref" ||
             type.components.back().identifier == "cpp1_rvalue_ref");
    return type.core().is_wildcard() || reference ? std::string{}
                                                  : value_initialized_type(type, context);
}

// The type that a grouped `(x)` initializing `type` names, also empty for a
// `decltype` type or one of `parameters`, which may be a reference that `{x}`
// binds (`forward x: T` deduces one).
auto grouped_value_type(const type_id& type, const scope_model* scopes, scope_point point,
                        const lowering_context* context,
                        const std::vector<template_parameter>& parameters = {}) -> std::string {
    const auto names_parameter = type.kind == type_kind::name && type.components.size() == 1 &&
        !type.components.front().has_arguments &&
        std::ranges::any_of(parameters, [&](const template_parameter& parameter) {
            return parameter.name == type.components.front().identifier;
        });
    return type.kind == type_kind::decltype_of || names_parameter
        ? std::string{} : braced_value_type(type, scopes, point, context);
}

// `= 5` stays an expression; `= (1, 2)`, `= (x)` and `= ()` initialize a
// declared type, as `T{1, 2}`, so that they may call an explicit constructor,
// and `= (x)` of a deduced type is `x`.
// One holding a UFCS call or a function expression, also in the type of `T{}`,
// is parenthesized: GCC ends a member's default argument in a type body at the
// first `, name =` in a lambda's template head, such as the UFCS lambda's
// `, bool IsNothrow =`.
auto render_default_argument(const parsed_expression& text, const type_id& type,
                             const lowering_context* context, const scope_model* scopes,
                             scope_point point, bool member_calls) -> std::string {
    auto options = cpp1_expression_options{};
    options.context = context;
    options.nonlocal = true;
    options.member_calls = member_calls;
    if (scopes != nullptr && point.valid()) {
        options.scopes = scopes;
        options.point = point;
    }
    auto result = is_list_initializer(text)
        ? braced_value_type(type, options.scopes, options.point, context) +
            render_object_initializer(text, options)
        : is_braced_initializer(text) && !type.is_wildcard()
        ? render_typed_initializer(text, type,
                                   grouped_value_type(type, options.scopes, options.point, context),
                                   options)
        : render_cpp1_expression(text, options);
    const auto holds = [&](std::string_view text) {
        return result.find(text) != std::string::npos;
    };
    if (holds("CPP2_UFCS") || holds("__cpp2_function_expression_")) return "(" + result + ")";
    return result;
}

// Options for an initializer or alias outside a function body.
auto nonlocal_options(cpp1_expression_options options) -> cpp1_expression_options {
    options.nonlocal = true;
    return options;
}

// The requires clause of `declaration`, whose names `scopes` finds inside it.
// `wrapped` holds the deferred locals and `out` parameters the clause may
// name in `decltype`. `x.f()` is a member call, as in `decltype`: a UFCS call
// would be a lambda, which differs in each declaration of the template.
auto render_requires_clause(
    const ir_declaration& declaration, const lowering_context* context, const scope_model* scopes,
    const wrapped_parameter_list& wrapped = {}) -> std::string {
    auto options = nonlocal_options({});
    options.context = context;
    if (scopes != nullptr && declaration.symbol != invalid_symbol) {
        options.scopes = scopes;
        options.point = scopes->inside(declaration.symbol);
    }
    options.member_calls = true;
    options.constant = true;
    options.wrapped_parameters = wrapped;
    return render_cpp1_expression(declaration.requires_clause, options);
}

// A loop's rendered `next` clause, one expression without a `;`, or each
// item of a list `(a, b)`.
auto render_next_items(const parsed_expression& next, const cpp1_expression_options& options)
    -> std::vector<std::string> {
    auto items = whole_list(next.tree()) != nullptr ? render_cpp1_expression_items(next, options)
                                                    : std::vector{render_cpp1_expression(next, options)};
    for (auto& item : items) {
        while (!item.empty() && (item.back() == ';' ||
               std::isspace(static_cast<unsigned char>(item.back())))) {
            item.pop_back();
        }
    }
    return items;
}

// The `next` items as statements on one line.
auto next_statements(const std::vector<std::string>& items) -> std::string {
    auto result = std::string{};
    for (const auto& item : items) result += item + "; ";
    return result;
}

// The `next` items as one expression; a list runs in a lambda, one statement
// per item, so they run in order.
auto next_expression(const std::vector<std::string>& items) -> std::string {
    return items.size() == 1 ? items.front() : "[&]{ " + next_statements(items) + "}()";
}

// `auto`, or `C auto` for a deduced type constrained by `is C`; Cpp1 has no
// `A & B auto`, so an operator constraint is asserted by the caller.
auto render_deduced_type(const type_id& type, const lowering_context* context) -> std::string {
    const auto* constraint = type.constraint();
    if (constraint == nullptr || constraint->is_operator()) return "auto";
    return render_cpp1_type(*constraint, context) + " auto";
}

// Whether `type` is deduced, as `_` or with `_` below `*` and `const`.
auto has_deduced_type(const type_id& type) -> bool { return type.core().is_wildcard(); }

// A typed pack `xs...: X` whose type expands no template parameter pack, of
// the function or of an enclosing class (not for a `forward` pack, whose class
// type does not deduce, nor in an assignment, which takes one argument), takes
// any number of arguments convertible to `X`: `auto const& ...xs` with a
// constraint.
auto is_typed_pack(const ir_declaration& declaration, const parameter& parsed_parameter)
    -> bool {
    const auto expands = [&](const std::vector<template_parameter>& parameters) {
        return std::ranges::any_of(parameters, [&](const auto& value) {
            return value.is_variadic && expands_name(parsed_parameter.type, value.name);
        });
    };
    const auto expands_enclosing = [&] {
        return expands(declaration.owner_template_parameters) ||
            (!is_assignment(declaration) &&
             std::ranges::any_of(declaration.enclosing_packs, [&](const auto& name) {
                 return expands_name(parsed_parameter.type, name);
             }));
    };
    return parsed_parameter.is_variadic && !has_deduced_type(parsed_parameter.type) &&
        !expands(declaration.template_parameters) &&
        (parsed_parameter.passing == passing_style::forward || !expands_enclosing());
}

// `static_assert(...);` for an operator constraint on the deduced type of
// `name`, which `render_deduced_type` leaves out, or with `any` for every
// constraint; empty otherwise.
auto deduced_constraint_assertion(const type_id& type, const std::string& name,
                                  const lowering_context* context, bool any = false)
    -> std::string {
    const auto* constraint = type.constraint();
    if (!type.is_wildcard() || constraint == nullptr || (!any && !constraint->is_operator())) {
        return {};
    }
    // The assertion is tagged with the constrained type.
    auto scope = lowering_detail::tag_scope{type.written()
        ? lowering_detail::source_node(type.span, node_kind::type) : std::nullopt};
    return scope.close("static_assert(" +
        render_cpp1_constraint(*constraint, "CPP2_TYPEOF(" + name + ")", context) + ");");
}

// Whether the statement or loop parameter `value` is a typed `forward` one,
// which is a forwarding reference, as a `forward` function parameter is.
auto is_typed_forward(const parameter& value) -> bool {
    return value.passing == passing_style::forward && !has_deduced_type(value.type);
}

// The assertions on a statement or loop parameter `value`: its operator
// constraint, or any constraint of a `forward` one, since `C auto&&` would
// check `C<T&>` for an lvalue; for a deduced `move` one, which is a forwarding
// reference, that it binds an rvalue; and for a typed `forward` one, that it
// binds a value convertible to its type; as for function parameters.
auto statement_parameter_assertions(const parameter& value,
                                    const lowering_context* context) -> std::string {
    const auto name = render_parameter_name(value, 1);
    auto result = deduced_constraint_assertion(value.type, name, context,
                                               value.passing == passing_style::forward);
    const auto add = [&](const std::string& assertion) {
        result += std::string{result.empty() ? "" : " "} + assertion;
    };
    // The assertions are tagged with the parameter.
    if (value.passing == passing_style::move && value.type.is_wildcard()) {
        add(lowering_detail::tag_scope{parameter_node(value)}.close(
            "static_assert(!std::is_lvalue_reference_v<decltype(" + name +
            ")>, \"a 'move' parameter takes an rvalue\");"));
    }
    if (is_typed_forward(value)) {
        auto scope = lowering_detail::tag_scope{parameter_node(value)};
        add(scope.close("static_assert(std::is_convertible_v<CPP2_TYPEOF(" + name +
            "), std::add_const_t<" + render_cpp1_type(value.type, context) +
            ">&>, \"a 'forward' parameter takes a value convertible to its type\");"));
    }
    return result;
}

auto render_range_parameter_text(const parameter& value, const lowering_context* context)
    -> std::string;

auto render_range_parameter(const parameter& value,
                            const lowering_context* context) -> std::string {
    auto scope = lowering_detail::tag_scope{parameter_node(value)};
    return scope.close(render_range_parameter_text(value, context));
}

auto render_range_parameter_text(const parameter& value, const lowering_context* context)
    -> std::string {
    const auto deduced = value.type.is_wildcard() || is_typed_forward(value);
    auto type = !deduced ? render_cpp1_type(value.type, context)
        : value.passing == passing_style::forward ? std::string{"auto"}
        : render_deduced_type(value.type, context);
    // A function type, as for a function's parameter: a `copy` one is declared
    // by value, and a qualified one names it as one type name.
    if (!deduced && value.type.core().is_function()) {
        if (value.passing == passing_style::copy) {
            return std::string{parameter_unused_prefix(value)} +
                render_cpp1_type_declaration(value.type, render_parameter_name(value, 1), context);
        }
        type = "std::type_identity_t<" + type + ">";
    }
    if (value.passing == passing_style::in && !has_deduced_type(value.type)) {
        return std::string{parameter_unused_prefix(value)} + "cpp2::impl::in<" + type + "> " +
            render_parameter_name(value, 1);
    }
    auto qualifier = std::string_view{};
    switch (value.passing) {
    case passing_style::in:
    case passing_style::in_ref: qualifier = " const&"; break;
    case passing_style::copy: break;
    case passing_style::inout:
    case passing_style::out: qualifier = "&"; break;
    case passing_style::move:
    case passing_style::forward: qualifier = "&&"; break;
    }
    return std::string{parameter_unused_prefix(value)} + type + std::string{qualifier} + " " +
        render_parameter_name(value, 1);
}

auto render_catch_parameter(const parameter& value,
                            const lowering_context* context) -> std::string {
    if (value.name == "_" && value.type.is_wildcard()) return "...";
    auto type = value.type.is_wildcard() ? std::string{"auto"} :
        render_cpp1_type(value.type, context);
    if (value.passing == passing_style::in && !value.type.is_wildcard()) {
        type = "cpp2::impl::in<" + type + ">";
    }
    else if (value.passing == passing_style::in_ref) {
        type += " const&";
    }
    else if (value.passing == passing_style::inout || value.passing == passing_style::out) {
        type += "&";
    }
    else if (value.passing == passing_style::move || value.passing == passing_style::forward) {
        type += "&&";
    }
    return value.name == "_" ? type : type + " " + render_parameter_name(value, 1);
}

struct loop_context final {
    bool wraps_next = false;
    std::string break_flag;
};

// The definite last uses in `text`.
auto last_uses_in(const lowering_options& options, const text_key& text)
    -> const std::vector<last_use>* {
    if (options.that_last_uses != nullptr) {
        if (const auto found = options.that_last_uses->find(text);
            found != options.that_last_uses->end()) {
            return &found->second;
        }
    }
    return options.plan == nullptr ? nullptr : options.plan->last_uses_in(text);
}

// Options for rendering `text`, whose definite last uses become rvalues.
auto text_options(const lowering_options& options, const text_key& text)
    -> cpp1_expression_options {
    auto result = cpp1_expression_options{options};
    result.last_uses = last_uses_in(options, text);
    return result;
}

// Options for rendering the text of the expression statement `value`, whose
// assignments construct the deferred locals the safety analysis recorded for it.
auto statement_text_options(const lowering_options& options, const statement& value)
    -> cpp1_expression_options {
    auto result = text_options(options, statement_key(value));
    if (options.plan != nullptr) result.constructions = options.plan->constructions_in(value.id);
    return result;
}

// A range list `(a, b)` iterates the list `{ a, b }`.
auto render_range(const parsed_expression& range, cpp1_expression_options options)
    -> std::string {
    const auto rendered = render_cpp1_expression(range, options);
    if (!is_list_expression(range)) return rendered;
    return "{ " + rendered.substr(1, rendered.size() - 2) + " }";
}

// A loop over a list whose every element is a pack expansion, `(xs...)`, which
// may be empty, where `{ }` deduces no element type, runs only when it is not:
// `if constexpr (std::tuple_size_v<decltype(std::forward_as_tuple(xs...))> != 0)`
// before the loop; empty otherwise. `rendered` is the range as `render_range`
// renders it.
auto empty_pack_range_guard(const parsed_expression& range, std::string_view rendered)
    -> std::string {
    if (!is_list_expression(range)) return {};
    const auto& tree = range.tree();
    const auto& root = single_expression(tree);
    for (const auto& item : root.children) {
        if (item.last == item.first || tree.tokens[item.last - 1].text != "...") return {};
    }
    return "if constexpr (std::tuple_size_v<decltype(std::forward_as_tuple(" +
        std::string{rendered.substr(2, rendered.size() - 4)} + "))> != 0)";
}

}

auto options_at(lowering_options options, scope_point point) -> lowering_options {
    if (point.valid()) options.point = point;
    return options;
}

namespace {

auto render_statements(const std::vector<std::unique_ptr<statement>>& statements,
                       line_text& output, int depth, lowering_options& expression_options,
                       const loop_context* loop = nullptr) -> void;

auto body_breaks_loop(const statement_list& body, std::string_view loop_label) -> bool;

auto breaks_loop(const statement& statement, std::string_view loop_label) -> bool {
    if (statement.kind == statement_kind::break_statement) {
        const auto& label = statement.as<statement::jump_form>().label;
        return label.empty() || loop_label.empty() || label == loop_label;
    }
    if (statement.is<statement::loop_form>()) return false;
    auto breaks = false;
    for_each_nested_list(statement, [&](const auto& nested) {
        breaks = breaks || body_breaks_loop(nested, loop_label);
    });
    return breaks;
}

auto body_breaks_loop(const std::vector<std::unique_ptr<statement>>& body,
                      std::string_view loop_label) -> bool {
    return std::any_of(body.begin(), body.end(), [&](const auto& statement) {
        return statement && breaks_loop(*statement, loop_label);
    });
}

// The Cpp1 name of a loop label. Cpp1 labels have function scope, so a loop
// whose label an earlier loop of the function has is numbered.
auto cpp1_label(std::string_view label, std::size_t instance) -> std::string {
    if (instance == 0) return std::string{label};
    return std::string{generated_name_prefix} + std::to_string(instance) + "_" +
        std::string{label};
}

// The Cpp1 name of a loop's labels, or "" when it needs none, since its
// jumps are Cpp1 `break` and `continue`.
auto cpp1_label(const statement::loop_form& form) -> std::string {
    return form.needs_labels ? cpp1_label(form.label, form.label_instance) : std::string{};
}

// The flag that a jump from a nested loop sets in the body of the loop with
// Cpp1 label `label`: 1 to break that loop, 2 to continue it. Each loop between
// is left with a Cpp1 `break`, so the jump is also a constant expression.
auto jump_flag(std::string_view label) -> std::string {
    if (label.starts_with(generated_name_prefix)) label.remove_prefix(generated_name_prefix.size());
    return std::string{generated_name_prefix} + "jump_" + std::string{label};
}

// The jumps from nested loops in `body`, by their target's Cpp1 label and
// whether they break, and the labels of the loops in `body` they may target.
struct nested_jumps final {
    std::vector<std::pair<std::string, bool>> jumps;
    std::vector<std::string> loops;
};

auto collect_jumps(const statement_list& body, nested_jumps& found) -> void {
    for (const auto& value : body) {
        if (!value) continue;
        if (const auto* jump = std::get_if<statement::jump_form>(&value->form);
            jump != nullptr && jump->crosses_loops) {
            found.jumps.emplace_back(cpp1_label(jump->label, jump->label_instance),
                                     value->kind == statement_kind::break_statement);
        }
        if (const auto* form = std::get_if<statement::loop_form>(&value->form)) {
            if (const auto label = cpp1_label(*form); !label.empty()) found.loops.push_back(label);
        }
        for_each_nested_list(*value, [&](const auto& nested) { collect_jumps(nested, found); });
    }
}

// The loops outside `loop` that a jump in its body leaves it for, by Cpp1
// label, with whether a jump breaks and whether one continues each, and
// whether a jump from a nested loop breaks `loop` itself.
struct jump_target final {
    std::string label;
    bool breaks = false;
    bool continues = false;
};

struct leaving_jumps final {
    std::vector<jump_target> targets;
    bool breaks_loop = false;
};

auto jumps_leaving(const statement::loop_form& loop) -> leaving_jumps {
    auto found = nested_jumps{};
    collect_jumps(loop.body, found);
    const auto own = cpp1_label(loop);
    auto result = leaving_jumps{};
    for (const auto& [label, breaks] : found.jumps) {
        if (label == own) {
            result.breaks_loop = result.breaks_loop || breaks;
        }
        else if (std::ranges::find(found.loops, label) == found.loops.end()) {
            auto target = std::ranges::find(result.targets, label, &jump_target::label);
            if (target == result.targets.end()) {
                result.targets.push_back({label});
                target = std::prev(result.targets.end());
            }
            (breaks ? target->breaks : target->continues) = true;
        }
    }
    return result;
}

// Leaves the innermost enclosing loop, whose context is `loop`.
auto leave_loop(const loop_context* loop) -> std::string {
    return loop != nullptr && loop->wraps_next ? loop->break_flag + " = true; continue;"
                                               : std::string{"break;"};
}

// Options for the body of the loop with Cpp1 label `label`, "" when no jump from
// a nested loop names it.
auto loop_body_options(lowering_options options, std::string_view label) -> lowering_options {
    options.loop_label = label;
    options.in_jump_target = options.in_jump_target || !label.empty();
    return options;
}

auto render_labeled_iteration(std::string_view label,
                              const std::vector<std::unique_ptr<statement>>& body,
                              line_text& output, int depth,
                              lowering_options& expression_options,
                              const loop_context* loop = nullptr) -> void {
    auto body_options = loop_body_options(expression_options, label);
    if (!label.empty()) {
        output += std::string(depth * 4, ' ') + "int " + jump_flag(label) + " = 0;\n";
    }
    render_statements(body, output, depth, body_options, loop);
}

// Places the next line of `output`, which `anchor` describes, on source line
// `line`: with newlines while that is ahead, else with a `#line`. A line that
// continues an output line stays there.
auto place_on_line(line_anchor& anchor, line_text& output, std::uint32_t line) -> void {
    if (line == 0 || !output.ends_with_newline()) return;
    const auto current = anchor.lines.at_end(output);
    if (line > current) output += std::string(line - current, '\n');
    else if (line < current) output.begin_line(line);
}

// The source line of `statement` if `output` is the function body that
// `options` keeps on its source lines, else 0. A generated statement, at a
// generated column or where its function begins, has no source line of its own:
// in a generated function it is on the function's line.
auto kept_line(const lowering_options& options, const line_text& output,
               const statement& statement) -> std::uint32_t {
    const auto* anchor = options.anchor;
    const auto begin = statement.span.begin;
    if (anchor == nullptr || anchor->output != &output) return 0;
    if (begin.column >= generated_column ||
        (begin.line == anchor->function.line && begin.column == anchor->function.column)) {
        return anchor->generated ? anchor->function.line : 0;
    }
    return begin.line;
}

// The line breaks between the first line of `statement` and that of its part
// `text`, which begins on a later line than the statement's rendering puts it.
auto breaks_before(const statement& statement, const parsed_expression& text) -> std::string {
    const auto begin = text.position_of(0);
    if (!begin || statement.span.begin.column >= generated_column ||
        begin->line <= statement.span.begin.line) {
        return {};
    }
    return std::string(begin->line - statement.span.begin.line, '\n');
}

// The line breaks between the first line of `declaration` and that of its
// value, which begins at `value`.
auto breaks_before(const ir_declaration& declaration, std::optional<source_position> value)
    -> std::string {
    if (!value || declaration.span.begin.column >= generated_column ||
        value->column >= generated_column || value->line <= declaration.span.begin.line) {
        return {};
    }
    return std::string(value->line - declaration.span.begin.line, '\n');
}

// The line breaks between the name of `parameter` and its default value.
auto default_breaks(const parameter& parameter) -> std::string {
    const auto value = parameter.default_value.position_of(0);
    const auto line = parameter.name_span.begin.line;
    return value && line != 0 && value->line > line ? std::string(value->line - line, '\n')
                                                    : std::string{};
}

// Places the next line of `output` on the source line of `statement`, or on
// `line` if given, if `statement` has a `kept_line`.
auto place_on_line(const lowering_options& options, line_text& output,
                   const statement& statement, std::optional<std::uint32_t> line = {})
    -> void {
    if (kept_line(options, output, statement) != 0) {
        place_on_line(*options.anchor, output, line.value_or(statement.span.begin.line));
    }
}

// Ends the output line that continues after a `}`, as `} else if` and
// `} while (c);` do, and begins one on source line `line`, if the line it
// continues maps to another source line. Returns whether it did.
auto continue_on_line(const lowering_options& options, line_text& output,
                      const statement& statement, std::uint32_t line) -> bool {
    auto* anchor = options.anchor;
    if (anchor == nullptr || anchor->output != &output || line == 0 ||
        statement.span.begin.column >= generated_column || line == anchor->lines.at_end(output)) {
        return false;
    }
    output += "\n";
    place_on_line(*anchor, output, line);
    return true;
}

// The node of the contract `form`, through its parenthesized arguments.
auto contract_node(const contract_clause& form) -> std::optional<cpp2_ref> {
    const auto end = lowering_detail::group_end(form.begin);
    return end ? lowering_detail::source_node({form.begin, *end}, node_kind::contract)
               : std::nullopt;
}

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

auto expression_node(const parsed_expression& text) -> std::optional<cpp2_ref> {
    const auto span = expression_span(text);
    return span ? lowering_detail::source_node(*span, node_kind::expression) : std::nullopt;
}

// The node of the capture `x$` whose expression is `captured`.
auto capture_node(const parsed_expression& captured) -> std::optional<cpp2_ref> {
    const auto span = expression_span(captured);
    if (!span) return std::nullopt;
    const auto dollar = source_span{span->end, {span->end.line, span->end.column + 1}};
    if (!lowering_detail::written_at(dollar, "$")) return std::nullopt;
    return lowering_detail::source_node({span->begin, dollar.end}, node_kind::capture);
}

// `if (flags && group.is_active() && !(condition) ) { group.report_violation(message); }`,
// with the last uses of the contract statement `source`, if any. A group that
// is not a name is evaluated once, after the flags, as `cpp2_group`. The check
// is in segments, each of which begins with a copy of the condition or with the
// report, for `append_on_line` to place on the contract's line. With `captured`,
// the report passes the location that its enclosing lambda captured
// (`CPP2_SOURCE_LOCATION_CAPTURE`) to a group that takes one.
auto render_contract_check(const statement::contract_form& form,
                           const lowering_options& expression_options,
                           const statement* source = nullptr, bool captured = false)
    -> std::vector<std::string> {
    // A function's contracts have no last uses.
    const auto options = [&](text_key::part which, std::size_t index = 0) {
        auto result = cpp1_expression_options{expression_options};
        result.last_uses = source == nullptr ? nullptr
            : last_uses_in(expression_options, statement_key(*source, which, index));
        return result;
    };
    // The check and the report are tagged with the contract.
    auto check_scope = lowering_detail::tag_scope{contract_node(form)};
    const auto& written_group = form.group.source();
    auto group = written_group.empty() || written_group == "_" || written_group == "default"
        ? std::string{"cpp2_default"} : written_group;
    auto bound_group = std::string{};
    static constexpr auto predefined = std::array<std::string_view, 5>{
        "cpp2_default", "bounds_safety", "null_safety", "type_safety", "testing"};
    // A predefined group's name, unless it names an object of the program, or
    // what a using-declaration of a name not declared here names: a namespace,
    // type or function of that name is not a group.
    const auto names_object = [&] {
        using kind = scope_model::entry_kind;
        const auto* scopes = expression_options.scopes;
        const auto* found = scopes->lookup(group, expression_options.point);
        if (found != nullptr) found = scopes->resolve(*found);
        return found != nullptr &&
            (found->kind == kind::object || found->kind == kind::parameter ||
             found->kind == kind::using_name ||
             found->kind == kind::statement_parameter ||
             (found->kind == kind::template_parameter && !found->type.empty()));
    };
    if (std::find(predefined.begin(), predefined.end(), group) != predefined.end() &&
        (written_group != group || expression_options.scopes == nullptr || !names_object())) {
        group = "cpp2::" + group;
    }
    else {
        // A group may be an expression, such as `pre<this>` or `assert<group*>`.
        constexpr auto name_characters = std::string_view{
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:"};
        const auto is_name = group.find_first_not_of(name_characters) == std::string::npos;
        auto group_options = cpp1_expression_options{expression_options};
        group_options.last_uses = nullptr;
        // The written group is positioned, so the facts bind its nodes.
        const auto text = form.group_expression();
        group = text.empty() ? render_cpp1_expression(group, group_options)
                             : render_cpp1_expression(text, group_options);
        // An operand of `.`: a name, or parenthesized.
        const auto parenthesized = [&] {
            if (group.front() != '(' || group.back() != ')') return false;
            auto depth = 0;
            for (auto index = std::size_t{0}; index + 1 < group.size(); ++index) {
                if (group[index] == '(') ++depth;
                else if (group[index] == ')' && --depth == 0) return false;
            }
            return true;
        };
        if (group.find_first_not_of(name_characters) != std::string::npos && !parenthesized()) {
            group = "(" + group + ")";
        }
        if (!is_name) {
            bound_group = group;
            group = "cpp2_group";
        }
    }
    // A flag that binds more loosely than `&&`, `a || b`, is parenthesized.
    auto condition = std::string{};
    for (auto index = std::size_t{0}; index < form.flags.size(); ++index) {
        const auto& tree = form.flags[index].tree();
        const auto& root = single_expression(tree);
        const auto loose = root.kind == expression_kind::conditional ||
            root.kind == expression_kind::assignment ||
            (root.kind == expression_kind::binary && root.children.size() > 1 &&
             tree.tokens[root.children.front().last].text == "||");
        const auto flag = render_cpp1_expression(form.flags[index],
                                                 options(text_key::part::flag, index));
        condition += (loose ? "(" + flag + ")" : flag) + " && ";
    }
    // A condition on a later line than its written contract keeps its line,
    // except in a constructor's member initializers.
    const auto condition_begin = form.condition.position_of(0);
    const auto breaks = !captured && condition_begin && form.begin.line != 0 &&
            form.begin.column < generated_column && condition_begin->column < generated_column &&
            condition_begin->line > form.begin.line
        ? std::string(condition_begin->line - form.begin.line, '\n') : std::string{};
    const auto checked = breaks +
        render_cpp1_expression(form.condition, options(text_key::part::condition));
    auto check = "if (" + (bound_group.empty() ? condition : std::string{}) + group +
        ".is_active() && !(" + checked + ") ) { ";
    if (!bound_group.empty()) {
        check = "{ auto&& cpp2_group = " + bound_group + "; " + check;
        if (!condition.empty()) {
            check = "if (" + condition.substr(0, condition.size() - 4) + ") " + check;
        }
    }
    check = check_scope.close(std::move(check));
    auto report_scope = lowering_detail::tag_scope{contract_node(form)};
    const auto message = form.message.empty() ? std::string{"\"\""}
        : "CPP2_CONTRACT_MSG(" + render_cpp1_expression(form.message,
              options(text_key::part::message)) + ")";
    auto report = (captured ? "cpp2::impl::report_violation_at(" + group + ", " + message +
                                  " CPP2_SOURCE_LOCATION_CAPTURED"
                            : group + ".report_violation(" + message) + "); }";
    if (!bound_group.empty()) report += " }";
    report = report_scope.close(std::move(report));
    // A constant evaluation cannot read the group, so it checks the condition
    // and fails to be a constant expression on a violation.
    if (!expression_options.constant_evaluable) return {check, report};
    return {lowering_detail::tag_scope{contract_node(form)}.close(
                "if (std::is_constant_evaluated()) { if (" + condition + "!(" + checked +
                ") ) { cpp2::contract_violation_in_constant_evaluation(); } } else "),
            check, report};
}

// Appends `segments` to `output`, which `anchor` describes, and begins each
// segment after the first on source line `line`, unless 0, with a line break
// and a `#line` where the text before it ends on another line.
auto append_on_line(line_anchor* anchor, line_text& output,
                    const std::vector<std::string>& segments, std::uint32_t line) -> void {
    for (auto index = std::size_t{0}; index < segments.size(); ++index) {
        if (index > 0 && line != 0 && anchor != nullptr && anchor->output == &output &&
            anchor->lines.at_end(output) != line) {
            output += "\n";
            output.begin_line(line);
        }
        output += segments[index];
    }
}

auto has_postconditions(const ir_declaration& declaration) -> bool {
    return std::any_of(declaration.contracts.begin(), declaration.contracts.end(),
        [](const auto& contract) { return contract.is_post && !contract.is_unevaluated(); });
}

auto add_mentioned_names(const expression_text& text, std::vector<std::string>& names) -> void {
    for (const auto& token : text.tokens) {
        if (token.kind == expression_token_kind::identifier) names.push_back(token.text);
        if (token.kind != expression_token_kind::string) continue;
        for (const auto& nested : interpolated_expressions(token.text)) {
            add_mentioned_names(parse_expression_text(nested, text.grammar), names);
        }
    }
}

// Adds the names that the texts of `statements` mention to `names`.
auto add_mentioned_names(const statement_list& statements, std::vector<std::string>& names)
    -> void {
    for (const auto& value : statements) {
        std::visit([&](const auto& form) {
            using form_type = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<form_type, statement::expression_form> ||
                          std::is_same_v<form_type, statement::declaration_form>) {
                add_mentioned_names(form.text.tree(), names);
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                add_mentioned_names(form.initializer.tree(), names);
            }
            else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    add_mentioned_names(parameter.initializer.tree(), names);
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                add_mentioned_names(form.condition.tree(), names);
            }
            else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                add_mentioned_names(form.condition.tree(), names);
                add_mentioned_names(form.next.tree(), names);
            }
            else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                add_mentioned_names(form.group.tree(), names);
                add_mentioned_names(form.condition.tree(), names);
                add_mentioned_names(form.message.tree(), names);
                for (const auto& flag : form.flags) add_mentioned_names(flag.tree(), names);
            }
        }, value->form);
        for_each_nested_list(*value, [&](const statement_list& nested) {
            add_mentioned_names(nested, names);
        });
    }
}

// The name that `return name;` or `return (name);` returns, or empty.
auto returned_name(const parsed_expression& text) -> std::string_view {
    const auto& tree = text.tree();
    const auto* value = whole_expression(tree);
    return value != nullptr && is_single_name(*value) &&
            tree.tokens[value->first].kind == expression_token_kind::identifier
        ? std::string_view{tree.tokens[value->first].text} : std::string_view{};
}

// For a returned text that lowering must check (`initialization_plan::value_returns`),
// a `static_assert` that its lowered `value` is not a reference, which the
// deduced return type would return; in a reference return, that `value` is
// not a prvalue, a temporary; otherwise empty. Its copy of `value` is on one
// line.
// The assertion is tagged with the returned `text`.
auto value_return_check(const lowering_options& options, const text_key& key,
                        const parsed_expression& text, const std::string& value) -> std::string {
    const auto copy = on_one_line(value);
    auto scope = lowering_detail::tag_scope{expression_node(text)};
    if (options.reference_return) {
        return scope.close("static_assert(std::is_reference_v<decltype((" + copy + "))>, \"" +
            std::string{forward_temporary_message} + "\");") + " " + lines_back(copy);
    }
    if (options.plan == nullptr || !options.plan->value_returns.contains(key)) return {};
    return scope.close("static_assert(!std::is_reference_v<decltype(" + copy + ")>, \"" +
        std::string{deduced_reference_message} + "\");") + " " + lines_back(copy);
}

// The guard that runs a function's postconditions on successful return.
auto postcondition_guard(const ir_declaration& declaration) -> std::string {
    return has_postconditions(declaration)
        ? "    cpp2::finally_presuccess cpp2_finally_presuccess;\n" : "";
}

// The name a capture declares: `..._0` for one of an unexpanded parameter
// pack, as `xs$...`, which is a pack itself.
auto capture_name(const auto& capture, const lowering_options& options) -> std::string {
    auto pack = false;
    if (options.scopes != nullptr) {
        for_each_mention(capture.expression.tree(), *options.scopes, [&](const mention& value) {
            const auto* entry = options.scopes->lookup(value.name(), options.point);
            pack = pack || (!value.expanded && !value.compile_time && entry != nullptr &&
                            entry->declared_parameter != nullptr &&
                            entry->declared_parameter->is_variadic);
        });
    }
    return (pack ? "..." : "") + capture.name;
}

// A precondition check, or a postcondition check registered to run on
// successful return, with its `$` captures taken where registered, in the
// segments of `render_contract_check`.
auto render_function_contract(const function_contract& contract,
                              const lowering_options& expression_options)
    -> std::vector<std::string> {
    auto check = render_contract_check(contract, expression_options);
    if (!contract.is_post) {
        check.front().insert(0, "    ");
        check.back() += "\n";
        return check;
    }
    // The registration is tagged with the contract.
    auto scope = lowering_detail::tag_scope{contract_node(contract)};
    auto captures = std::string{"&"};
    for (const auto& capture : contract.captures) {
        captures += ", " + lowering_detail::tag_scope{capture_node(capture.expression)}.close(
                               capture_name(capture, expression_options)) + " = " +
            render_cpp1_expression(capture.expression, expression_options);
    }
    check.front().insert(0, "    " + scope.close("cpp2_finally_presuccess.add([" + captures + "]{"));
    check.back() += lowering_detail::tag_scope{contract_node(contract)}.close(std::string{"} );"}) + "\n";
    return check;
}

// A function's evaluated preconditions (`post` false) or postconditions.
auto function_contracts(const ir_declaration& declaration, bool post) {
    auto result = std::vector<const function_contract*>{};
    for (const auto& contract : declaration.contracts) {
        if (!contract.is_unevaluated() && contract.is_post == post) {
            result.push_back(&contract);
        }
    }
    return result;
}

// Appends the checks of `declaration`'s evaluated preconditions (`post` false)
// or postconditions to `body`, each on the line of its `pre` or `post` (see
// `own_line`).
auto own_line(const ir_declaration& declaration, source_position position) -> std::uint32_t;
auto add_function_contracts(const ir_declaration& declaration, bool post, line_anchor& anchor,
                            line_text& body, const lowering_options& expression_options)
    -> void {
    for (const auto* contract : function_contracts(declaration, post)) {
        const auto line = own_line(declaration, contract->begin);
        if (line != 0) place_on_line(anchor, body, line);
        append_on_line(&anchor, body, render_function_contract(*contract, expression_options),
                       line);
    }
}

auto render_statement_text(const statement& statement, line_text& output, int depth,
                           lowering_options& expression_options,
                           const loop_context* loop) -> void;

auto render_statement(const statement& statement, line_text& output, int depth,
                      lowering_options& expression_options,
                      const loop_context* loop = nullptr) -> void {
    place_on_line(expression_options, output, statement);
    const auto loop_label = expression_options.loop_label;
    const auto in_jump_target = expression_options.in_jump_target;
    const auto* declared = statement.kind == statement_kind::declaration_statement
        ? &statement.as<statement::declaration_form>().declaration : nullptr;
    auto scope = lowering_detail::tag_scope{output, lowering_detail::source_node(statement.span,
        declared != nullptr && *declared && (*declared)->kind == declaration_kind::object
            ? node_kind::local : node_kind::statement)};
    render_statement_text(statement, output, depth, expression_options, loop);
    scope.close();
    // After a loop that a jump from it leaves, the enclosing loop is left or
    // continued as the jump's flag says.
    const auto* form = std::get_if<statement::loop_form>(&statement.form);
    if (form == nullptr || !in_jump_target) return;
    const auto indent = std::string(depth * 4, ' ');
    for (const auto& target : jumps_leaving(*form).targets) {
        const auto flag = jump_flag(target.label);
        if (target.label != loop_label) {
            output += indent + "if (" + flag + " != 0) { " + leave_loop(loop) + " }\n";
            continue;
        }
        output += indent;
        if (target.breaks) output += "if (" + flag + " == 1) { " + leave_loop(loop) + " }";
        if (target.breaks && target.continues) output += " ";
        if (target.continues) output += "if (" + flag + " == 2) continue;";
        output += "\n";
    }
}

// The hoisted statements of the `?` operators rendered so far, taken, as one
// line; see `try_hoisting`.
auto take_try_hoists(const cpp1_expression_options& options) -> line_text {
    return options.try_hoists == nullptr ? line_text{} : std::exchange(options.try_hoists->statements, {});
}

// A suffix naming the generated locals of `statement` uniquely.
auto generated_suffix(const statement& statement) -> std::string {
    return std::to_string(statement.span.begin.line) + "_" +
        std::to_string(statement.span.begin.column);
}

// Whether a condition holds a pattern test, which may bind no names, as in `v is T(_)`.
auto has_pattern_test(const expression& node) -> bool {
    return node.kind == expression_kind::pattern_test ||
        std::ranges::any_of(node.children, [](const expression& child) {
            return has_pattern_test(child);
        });
}

auto has_pattern_test(const parsed_expression& condition) -> bool {
    return !condition.empty() && has_pattern_test(condition.tree().root);
}

// Begins the text of `operand` of `condition`, indented by `indent`: after the
// operand before it, whose source line is `line`, when it is on that line too,
// else on a line of its own at its source line.
auto begin_condition_operand(const lowering_options& options, line_text& output,
                             const statement& statement, const parsed_expression& condition,
                             const cpp1_condition_operand& operand, std::uint32_t& line,
                             const std::string& indent) -> void {
    const auto begin = condition.position_of(operand.first);
    const auto operand_line = begin ? begin->line : 0;
    if (!output.ends_with_newline()) {
        if (operand_line == line) {
            output += " ";
            return;
        }
        output += "\n";
    }
    place_on_line(options, output, statement, operand_line);
    output += indent;
    line = operand_line;
}

// Whether `body` never completes normally: it ends with a jump, a `throw`, a
// call of a standard function that does not return, or a block, `try` or `if`
// whose every branch does.
auto leaves(const statement_list& body) -> bool {
    if (body.empty()) return false;
    const auto& last = *body.back();
    switch (last.kind) {
    case statement_kind::return_statement:
    case statement_kind::break_statement:
    case statement_kind::continue_statement:
        return true;
    case statement_kind::expression: {
        const auto& text = last.as<statement::expression_form>().text;
        if (text.empty()) return false;
        const auto& tree = text.tree();
        // A name that `std::` begins is no declaration of the program.
        return (!tree.tokens.empty() && tree.tokens.front().text == "throw") ||
            calls_no_return(tree, {}, [](std::string name) {
                return name.starts_with("std::") || name.starts_with("::std::")
                    ? std::optional{std::move(name)} : std::nullopt;
            });
    }
    case statement_kind::block:
    case statement_kind::try_statement:
    case statement_kind::unsafe_block: {
        const auto& block = last.as<statement::block_form>();
        return leaves(block.body) &&
            std::ranges::all_of(block.handlers, [](const auto& handler) { return leaves(handler.body); });
    }
    case statement_kind::if_statement: {
        const auto& branch = last.as<statement::if_form>();
        return leaves(branch.body) && leaves(branch.else_body);
    }
    default:
        return false;
    }
}

// An `if` whose condition binds: a nested
// `if` for each pattern test and each run of other operands, and with an
// `else`, a flag that the body sets. A body that `leaves` needs no flag: the
// `else` body follows the nested `if`s, so the Cpp1 compiler sees when both end.
auto render_bound_if(const statement& statement, const cpp1_expression_options& condition_options,
                     line_text& output, int depth, lowering_options& expression_options,
                     const loop_context* loop) -> void {
    const auto& form = statement.as<statement::if_form>();
    const auto indent = [](int level) { return std::string(level * 4, ' '); };
    const auto suffix = generated_suffix(statement);
    const auto flag = std::string{generated_name_prefix} + "matched_" + suffix;
    const auto operands = render_cpp1_condition(
        form.condition, condition_options,
        std::string{generated_name_prefix} + "subject_" + suffix + "_");
    const auto has_else = !form.else_body.empty();
    const auto flagged = has_else && !leaves(form.body);
    // An else-if continues the enclosing `} else ` line. The temporaries a
    // subject refers into live in the wrapping block.
    const auto wrap = has_else || form.is_else_if ||
        std::ranges::any_of(operands, [](const auto& operand) { return !operand.roots.empty(); });
    if (wrap) output += (form.is_else_if ? std::string{} : indent(depth)) + "{\n";
    const auto base = wrap ? depth + 1 : depth;
    if (flagged) output += indent(base) + "bool " + flag + " = false;\n";
    auto level = base;
    auto line = std::uint32_t{0};
    auto pending = std::string{};
    const cpp1_condition_operand* pending_first = nullptr;
    const auto flush = [&] {
        if (pending.empty()) return;
        begin_condition_operand(expression_options, output, statement, form.condition,
                                *pending_first, line, indent(level++));
        output += "if (" + pending + ") {";
        pending.clear();
    };
    for (const auto& operand : operands) {
        if (operand.subject.empty()) {
            if (pending.empty()) pending_first = &operand;
            pending += (pending.empty() ? "" : " && ") + operand.test;
            continue;
        }
        flush();
        const auto name = std::string{generated_name_prefix} + "subject_" + suffix + "_" +
            std::to_string(&operand - operands.data());
        begin_condition_operand(expression_options, output, statement, form.condition, operand,
                                line, indent(level++));
        output += operand.roots + "if (auto&& " + name + " = " + operand.subject + "; " +
            operand.test + ") {";
        if (!operand.guards.empty()) {
            ++level;
            for (const auto& guard : operand.guards) output += " if constexpr (" + guard + ")";
            output += " {";
        }
        output += " " + operand.bindings;
    }
    flush();
    output += "\n";
    if (flagged) output += indent(level) + flag + " = true;\n";
    auto then_options = expression_options;
    for (const auto& nested : form.body) {
        render_statement(*nested, output, level, then_options, loop);
    }
    while (level > base) output += indent(--level) + "}\n";
    if (has_else) {
        output += indent(base) + (flagged ? "if (!" + flag + ") {\n" : std::string{"{\n"});
        auto else_options = expression_options;
        for (const auto& nested : form.else_body) {
            const auto else_if = nested->is<statement::if_form>() &&
                nested->as<statement::if_form>().is_else_if;
            if (else_if) output += indent(base + 1);
            render_statement(*nested, output, base + 1, else_options, loop);
        }
        output += indent(base) + "}\n";
    }
    if (wrap) output += indent(depth) + "}\n";
}

// A `while` whose condition binds: a
// `for (;; next)` whose body tests each operand in turn, leaving the loop
// when one fails, and declares the bindings of each pattern test.
auto render_bound_while(const statement& statement,
                        const cpp1_expression_options& condition_options,
                        const std::string& next, line_text& output, int depth,
                        lowering_options& expression_options) -> void {
    const auto& form = statement.as<statement::loop_form>();
    const auto prefix = std::string{generated_name_prefix} + "subject_" +
        generated_suffix(statement) + "_";
    const auto operands = render_cpp1_condition(form.condition, condition_options, prefix);
    if (next.empty()) {
        output += std::string(depth * 4, ' ') + "while (true) {\n";
    }
    else {
        // The next clause is on its line.
        const auto begin = form.next.position_of(0);
        output += std::string(depth * 4, ' ') + "for (;;";
        output += continue_on_line(expression_options, output, statement,
                                   begin ? begin->line : 0)
            ? std::string((depth + 1) * 4, ' ') : std::string{" "};
        output += next + ") {\n";
    }
    auto level = depth + 1;
    const auto indent = [&] { return std::string(level * 4, ' '); };
    auto line = std::uint32_t{0};
    for (const auto& operand : operands) {
        begin_condition_operand(expression_options, output, statement, form.condition, operand,
                                line, indent());
        if (!operand.subject.empty()) {
            output += operand.roots + "auto&& " + prefix +
                std::to_string(&operand - operands.data()) +
                " = " + operand.subject + "; ";
        }
        output += "if (!(" + operand.test + ")) break;";
        if (!operand.guards.empty()) {
            for (const auto& guard : operand.guards) {
                output += " if constexpr (!(" + guard + ")) break; else";
            }
            output += " {";
            ++level;
        }
        if (!operand.bindings.empty()) output += " " + operand.bindings;
    }
    output += "\n";
    auto loop_options = expression_options;
    render_labeled_iteration(cpp1_label(form), form.body, output, level, loop_options);
    while (level > depth) {
        --level;
        output += indent() + "}\n";
    }
}

// A let-else declaration: the value held in a
// reference and tested on its line, the `else` block run unless it is a `T`,
// then `declared`, the names, as references to `value as T`, on the
// statement's line.
auto render_let_else(const statement& statement, const parsed_expression& initializer,
                     const statement_list& else_body, const std::string& declared,
                     const cpp1_expression_options& initializer_options, line_text& output,
                     int depth, lowering_options& expression_options,
                     const loop_context* loop) -> void {
    const auto indent = std::string(depth * 4, ' ');
    const auto name = std::string{generated_name_prefix} + "let_" + generated_suffix(statement);
    const auto parts = render_cpp1_let_else(initializer, initializer_options, name);
    output += indent;
    output.append(take_try_hoists(initializer_options));
    output += parts.roots + "auto&& " + name + " = " +
        breaks_before(statement, initializer) + parts.subject + "; if (!" + parts.test + ") {\n";
    auto else_options = expression_options;
    for (const auto& nested : else_body) {
        render_statement(*nested, output, depth + 1, else_options, loop);
    }
    output += indent + "}\n";
    place_on_line(expression_options, output, statement);
    output += indent + declared + " = " + parts.bindings + ";\n";
}

auto render_statement_text(const statement& statement, line_text& output, int depth,
                           lowering_options& expression_options,
                           const loop_context* loop) -> void {
    auto indent = std::string(depth * 4, ' ');
    if (expression_options.scopes != nullptr) {
        expression_options = options_at(expression_options, expression_options.scopes->at(statement));
    }
    const auto text_options_for = [&](text_key::part which) {
        return text_options(expression_options, statement_key(statement, which));
    };
    // `?` operands hoist statements before this one, on its line.
    auto begin = output.tail().size();
    switch (statement.kind) {
    case statement_kind::using_declaration: {
        const auto& name = statement.as<statement::using_form>().name;
        output += indent + render_using(name) + "\n";
        break;
    }
    case statement_kind::declaration_statement: {
        const auto& form = statement.as<statement::declaration_form>();
        if (form.declaration) {
            const auto& data = *form.declaration;
            if (data.kind == declaration_kind::namespace_node && data.is_alias) {
                output += indent + "namespace " + render_name(data.name) + " = " +
                    render_qualified_name(data.alias) +
                    ";\n";
                break;
            }
            if (data.kind == declaration_kind::type && data.is_alias) {
                output += indent +
                    render_template_parameters(data.template_parameters,
                                               expression_options.context) +
                    "using " + render_name(data.name) + " = " +
                    render_cpp1_type(with_declared_types(parse_dependent_type(data.alias,
                        expression_options.scopes, expression_options.point, {},
                        alias_type_options(expression_options)), expression_options),
                        expression_options.context) +
                    ";\n";
                break;
            }
            if (form.is_let_else) {
                render_let_else(statement, data.initializer, form.else_body,
                                "auto&& " + lowering_detail::tag_name(statement.span.begin, data.name,
                                                                      render_name(data.name)),
                                text_options_for(text_key::part::initializer), output, depth,
                                expression_options, loop);
                break;
            }
            // A local named `_` is never used.
            output += indent + (data.name == "_" ? std::string{"[[maybe_unused]] "} : std::string{}) +
                (data.is_static ? std::string{"static "} : std::string{}) +
                (data.is_alias ? std::string{"constexpr "} : std::string{});
            const auto name = lowering_detail::tag_name(statement.span.begin, data.name,
                render_object_name(data.name, statement.span.begin));
            const auto declared =
                with_declared_types(data.type, expression_options);
            const auto written = with_body_expressions(declared, expression_options);
            if (!data.is_alias && data.initializer.empty()) {
                const auto type = declared.is_wildcard() ? std::string{"auto"} :
                    render_cpp1_type(written, expression_options.context);
                output += "cpp2::impl::deferred_init<" + type + "> " + name;
            }
            else if (data.type.is_wildcard()) {
                output += render_deduced_type(data.type, expression_options.context) + " " + name;
            }
            else {
                output += render_cpp1_type_declaration(written, name, expression_options.context);
            }
            if (!data.is_alias && data.initializer.empty()) {
                expression_options.wrapped_parameters.push_back({
                    data.name,
                    declared.is_wildcard() ? "auto" : render_cpp1_type(written,
                                                                       expression_options.context),
                    false,
                    expression_options.scopes == nullptr ? nullptr
                        : expression_options.scopes->declared_by(statement)});
            }
            if (!data.initializer.empty()) {
                output += " " + breaks_before(statement, data.initializer) +
                    render_declared_initializer(data.initializer,
                                                data.type.is_wildcard() ? data.type : declared,
                                                text_options_for(text_key::part::initializer));
            }
            output += ";";
            if (const auto assertion = deduced_constraint_assertion(data.type, name,
                                                                    expression_options.context);
                !assertion.empty() && !data.initializer.empty()) {
                output += " " + assertion;
            }
            if (expression_options.plan != nullptr &&
                expression_options.plan->reference_results.contains(
                    statement_key(statement, text_key::part::initializer))) {
                // The call is rendered again, unevaluated, hoisting no `?`;
                // the assertion is tagged with it.
                auto call_options = text_options_for(text_key::part::initializer);
                call_options.try_hoists = nullptr;
                auto scope = lowering_detail::tag_scope{expression_node(data.initializer)};
                output += " " + scope.close("static_assert(std::is_reference_v<decltype(" +
                    render_cpp1_expression(data.initializer, call_options) + ")>, \"" +
                    std::string{forward_temporary_message} + "\");");
            }
            output += "\n";
        }
        else {
            output += indent + render_cpp1_expression(form.text,
                text_options_for(text_key::part::text)) + "\n";
        }
        break;
    }
    case statement_kind::destructuring_statement: {
        // `_` binds a generated name, unique by its source position.
        const auto& form = statement.as<statement::destructuring_form>();
        auto names = std::string{};
        auto unused = false;
        for (const auto& binding : form.bindings) {
            if (!names.empty()) names += ", ";
            if (binding.name == "_") {
                unused = true;
                names += std::string{generated_name_prefix} + "unused_" +
                    std::to_string(binding.span.begin.line) + "_" +
                    std::to_string(binding.span.begin.column);
            }
            else names += lowering_detail::tag_name(binding.span.begin, binding.name, render_name(binding.name));
        }
        if (form.is_let_else) {
            render_let_else(statement, form.initializer, form.else_body,
                            (unused ? "[[maybe_unused]] " : "") + std::string{"auto&& ["} +
                                names + "]",
                            text_options_for(text_key::part::initializer), output, depth,
                            expression_options, loop);
            break;
        }
        output += indent + (unused ? "[[maybe_unused]] " : "") + "auto [" + names + "] = " +
            render_cpp1_expression(form.initializer,
                                   text_options_for(text_key::part::initializer)) +
            ";\n";
        break;
    }
    case statement_kind::expression: {
        const auto& form = statement.as<statement::expression_form>();
        auto text = render_cpp1_expression(form.text,
            statement_text_options(expression_options, statement));
        if (!text.empty() && text.back() != ';') text += ';';
        output += indent + text + "\n";
        break;
    }
    case statement_kind::discard_statement: {
        auto options = text_options_for(text_key::part::text);
        options.discarded = true;
        output += indent + "static_cast<void>(" +
            breaks_before(statement, statement.as<statement::expression_form>().text) +
            render_cpp1_expression(statement.as<statement::expression_form>().text, options) +
            ");\n";
        break;
    }
    case statement_kind::block: {
        const auto& form = statement.as<statement::block_form>();
        output += indent + "{\n";
        auto block_options = expression_options;
        for (auto index = std::size_t{0}; index < form.parameters.size(); ++index) {
            const auto& parameter = form.parameters[index];
            // `(x: T = (args))` constructs a new object, which can deduce T's
            // template arguments; `cpp2::impl::in<T>` could not. A `move` or
            // `forward` one holds the new object, as a `copy` one does.
            const auto point = block_options.scopes == nullptr ? scope_point{}
                : block_options.scopes->at(parameter);
            auto value = parameter.value;
            value.type = with_body_expressions(
                with_declared_types(std::move(value.type), options_at(block_options, point)),
                options_at(block_options, point));
            const auto constructs = constructs_from_list(parameter);
            const auto declarator = constructs
                ? std::string{parameter_unused_prefix(value)} +
                    render_cpp1_type(value.type, expression_options.context) +
                    (value.passing == passing_style::in ? " const " : " ") +
                    render_parameter_name(value, 1)
                : render_range_parameter(value, expression_options.context);
            place_on_line(expression_options, output, statement, value.name_span.begin.line);
            // A deduced, constructed or `copy` parameter is an object declared
            // from its initializer; any other binds a reference or `in<T>`.
            auto initializer_options = text_options(options_at(block_options, point),
                statement_key(statement, text_key::part::parameter, index));
            // A parameter that binds a reference holds the temporaries its
            // value refers into, declared before it.
            auto roots = std::string{};
            if (!constructs && value.passing != passing_style::copy) {
                initializer_options.held_roots = &roots;
                initializer_options.held_roots_name = std::string{generated_name_prefix} +
                    "parameter_" + generated_suffix(statement) + "_" + std::to_string(index);
            }
            const auto deduced = !constructs && (value.type.is_wildcard() || is_typed_forward(value));
            auto initializer = deduced || constructs || value.passing == passing_style::copy
                ? render_declared_initializer(parameter.initializer,
                                              deduced ? type_id{} : value.type, initializer_options)
                : render_object_initializer(parameter.initializer, initializer_options);
            if (initializer.starts_with('=')) initializer.insert(0, " ");
            output += indent + "    " + roots + declarator + initializer + ";";
            if (const auto assertion = constructs
                    ? std::string{}
                    : statement_parameter_assertions(value, expression_options.context);
                !assertion.empty()) {
                output += " " + assertion;
            }
            output += "\n";
        }
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, block_options, loop);
        }
        output += indent + "}\n";
        break;
    }
    case statement_kind::unsafe_block: {
        // The body is rendered without the runtime checks the options enable.
        const auto& form = statement.as<statement::block_form>();
        output += indent + "{ // unsafe\n";
        auto block_options = expression_options;
        const auto unchecked = expression_options.lowering().unchecked();
        block_options.context = &unchecked;
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, block_options, loop);
        }
        output += indent + "}\n";
        break;
    }
    case statement_kind::defer_statement: {
        // A scope guard runs the body when the enclosing block exits.
        const auto& form = statement.as<statement::block_form>();
        output += indent + "auto " + std::string{generated_name_prefix} + "defer_" +
            std::to_string(statement.span.begin.line) + "_" +
            std::to_string(statement.span.begin.column) + " = cpp2::finally([&]{\n";
        auto body_options = expression_options;
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, body_options);
        }
        output += indent + "});\n";
        auto names = name_list{{}, expression_options.deferred_names};
        add_mentioned_names(form.body, names.names);
        expression_options.deferred_names = std::make_shared<const name_list>(std::move(names));
        break;
    }
    case statement_kind::try_statement: {
        const auto& form = statement.as<statement::block_form>();
        output += indent + "try {\n";
        auto try_options = expression_options;
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, try_options, loop);
        }
        output += indent + "}";
        for (const auto& handler : form.handlers) {
            auto caught = handler.caught;
            caught.type = with_body_expressions(
                with_declared_types(std::move(caught.type), expression_options),
                expression_options);
            output += (continue_on_line(expression_options, output, statement,
                                        handler.caught.name_span.begin.line)
                           ? indent + "catch (" : std::string{" catch ("}) +
                render_catch_parameter(caught, expression_options.context) + ") {\n";
            auto handler_options = expression_options;
            for (const auto& nested : handler.body) {
                render_statement(*nested, output, depth + 1, handler_options, loop);
            }
            output += indent + "}";
        }
        output += "\n";
        break;
    }
    case statement_kind::if_statement: {
        const auto& form = statement.as<statement::if_form>();
        if (has_pattern_test(form.condition)) {
            render_bound_if(statement, text_options_for(text_key::part::condition), output,
                            depth, expression_options, loop);
            break;
        }
        const auto condition = render_cpp1_expression(form.condition,
                                                      text_options_for(text_key::part::condition));
        auto compact = condition;
        std::erase_if(compact, [](char value) { return value == ' '; });
        // An else-if continues the enclosing `} else ` line. `if consteval` and
        // `if !consteval` take no parentheses, and their else is a compound
        // statement.
        const auto is_consteval = compact == "consteval" || compact == "!consteval";
        output += (form.is_else_if ? std::string{} : indent) + "if " +
            (form.is_constexpr ? "constexpr " : "") +
            (is_consteval ? compact
                          : "(" + breaks_before(statement, form.condition) + condition + ")") +
            " {\n";
        auto then_options = expression_options;
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, then_options, loop);
        }
        if (form.else_body.empty()) {
            output += indent + "}\n";
        }
        else {
            auto else_options = expression_options;
            const auto& first = *form.else_body.front();
            if (first.is<statement::if_form>() && first.as<statement::if_form>().is_else_if) {
                // After `if consteval`, the else-if begins the line after `} else {`.
                if (is_consteval) {
                    output += indent + "} else {\n";
                    place_on_line(expression_options, output, first);
                    output += indent + "    ";
                }
                else {
                    output += indent + "}";
                    output += continue_on_line(expression_options, output, first,
                                               first.span.begin.line)
                        ? indent + "else " : std::string{" else "};
                }
                render_statement(first, output, depth + is_consteval, else_options, loop);
                if (is_consteval) output += indent + "}\n";
            }
            else {
                output += indent + "} else {\n";
                for (const auto& nested : form.else_body) {
                    render_statement(*nested, output, depth + 1, else_options, loop);
                }
                output += indent + "}\n";
            }
        }
        break;
    }
    case statement_kind::while_statement: {
        const auto& form = statement.as<statement::loop_form>();
        const auto condition = render_cpp1_expression(form.condition,
                                                      text_options_for(text_key::part::condition));
        const auto next = next_expression(
            render_next_items(form.next, text_options_for(text_key::part::next)));
        auto loop_options = expression_options;
        if (has_pattern_test(form.condition)) {
            render_bound_while(statement, text_options_for(text_key::part::condition), next,
                               output, depth, expression_options);
        }
        else if (form.next.empty()) {
            output += indent + "while (" + breaks_before(statement, form.condition) +
                condition + ") {\n";
            render_labeled_iteration(cpp1_label(form), form.body, output, depth + 1, loop_options);
            output += indent + "}\n";
        }
        else {
            // The next clause follows the condition, on its line.
            const auto begin = form.next.position_of(0);
            output += indent + "for (; " + condition + ";";
            output += continue_on_line(expression_options, output, statement,
                                       begin ? begin->line : 0)
                ? indent + "    " : std::string{" "};
            output += next + ") {\n";
            render_labeled_iteration(cpp1_label(form), form.body, output, depth + 1, loop_options);
            output += indent + "}\n";
        }
        break;
    }
    case statement_kind::do_statement: {
        const auto& form = statement.as<statement::loop_form>();
        auto condition = render_cpp1_expression(form.condition,
                                                text_options_for(text_key::part::condition));
        const auto next = next_statements(
            render_next_items(form.next, text_options_for(text_key::part::next)));
        auto loop_options = expression_options;
        while (!condition.empty() && (condition.back() == ';' ||
               std::isspace(static_cast<unsigned char>(condition.back())))) {
            condition.pop_back();
        }
        // The next clause and the condition follow the `}`, on their lines.
        const auto continues = [&](const parsed_expression& part, std::string_view more = "") {
            const auto begin = part.position_of(0);
            return continue_on_line(expression_options, output, statement,
                                    begin ? begin->line : 0)
                ? indent + std::string{more} : std::string{" "};
        };
        output += indent + "do {\n";
        render_labeled_iteration(cpp1_label(form), form.body, output, depth + 1, loop_options);
        output += indent + "}";
        if (form.next.empty()) {
            output += continues(form.condition) + "while (" + condition + ");\n";
        }
        else {
            output += continues(form.next) + "while ([&]{ " + next + "return true; }() &&";
            output += continues(form.condition, "    ") + condition + ");\n";
        }
        break;
    }
    case statement_kind::for_statement: {
        const auto& form = statement.as<statement::loop_form>();
        const auto condition = render_range(form.condition,
                                            text_options_for(text_key::part::condition));
        const auto empty_guard = empty_pack_range_guard(form.condition, condition);
        auto range_parameter = form.range_parameter;
        if (range_parameter) {
            range_parameter->type = with_body_expressions(
                with_declared_types(std::move(range_parameter->type), expression_options),
                expression_options);
        }
        const auto parameter = range_parameter ? render_range_parameter(*range_parameter,
                                                                        expression_options.context)
                                               : std::string{"auto"};
        const auto assertion = form.range_parameter
            ? statement_parameter_assertions(*range_parameter,
                                             expression_options.context) : std::string{};
        const auto nested_indent = std::string((depth + 1) * 4, ' ');
        const auto parameter_line = form.range_parameter
            ? form.range_parameter->name_span.begin.line : std::uint32_t{0};
        const auto next_items = render_next_items(form.next,
                                                  text_options_for(text_key::part::next));
        auto loop_options = expression_options;
        if (!form.next.empty()) {
            auto loop = loop_context{};
            const auto leaving = jumps_leaving(form);
            if (body_breaks_loop(form.body, form.label) || leaving.breaks_loop ||
                !leaving.targets.empty()) {
                loop = loop_context{true,
                    "__cpp2_for_break_" + std::to_string(statement.span.begin.line)};
            }
            // The next clause is outside the parameter's scope, so the parameter
            // is declared in the body, from the element.
            const auto element = std::string{generated_name_prefix} + "element_" +
                generated_suffix(statement);
            if (!empty_guard.empty()) output += indent + empty_guard + "\n";
            output += indent + "for (auto&& " + element + " : " + condition + ") {\n";
            if (loop.wraps_next) {
                output += nested_indent + "bool " + loop.break_flag + " = false;\n";
            }
            output += nested_indent + "do {\n";
            const auto body_indent = std::string((depth + 2) * 4, ' ');
            place_on_line(expression_options, output, statement, parameter_line);
            output += body_indent + parameter + " = CPP2_FORWARD(" + element + ");" +
                (assertion.empty() ? "" : " " + assertion) + "\n";
            // A `continue`, also from a nested loop, leaves the `do` and runs
            // the next clause.
            render_labeled_iteration(cpp1_label(form), form.body, output, depth + 2,
                                     loop_options, loop.wraps_next ? &loop : nullptr);
            output += nested_indent + "} while (false);\n";
            if (loop.wraps_next) {
                output += nested_indent + "if (" + loop.break_flag + ") break;\n";
            }
            // The next clause follows the body, so its line goes back, with
            // its items on it.
            if (const auto begin = form.next.position_of(0)) {
                place_on_line(expression_options, output, statement, begin->line);
            }
            auto items = next_statements(next_items);
            items.pop_back();
            output += nested_indent + items + "\n";
            output += indent + "}\n";
            break;
        }
        if (!empty_guard.empty()) output += indent + empty_guard + "\n";
        output += indent + "for (" + parameter + " : " + condition + ") {\n";
        if (!assertion.empty()) {
            place_on_line(expression_options, output, statement, parameter_line);
            output += nested_indent + assertion + "\n";
        }
        render_labeled_iteration(cpp1_label(form), form.body, output, depth + 1, loop_options);
        output += indent + "}\n";
        break;
    }
    case statement_kind::break_statement:
    case statement_kind::continue_statement: {
        // A jump from a nested loop sets its target's flag and leaves this loop.
        const auto& jump = statement.as<statement::jump_form>();
        const auto breaks = statement.kind == statement_kind::break_statement;
        output += indent + (jump.crosses_loops
            ? jump_flag(cpp1_label(jump.label, jump.label_instance)) +
                (breaks ? " = 1; " : " = 2; ") + leave_loop(loop)
            : breaks ? leave_loop(loop) : std::string{"continue;"}) + "\n";
        break;
    }
    case statement_kind::contract_statement: {
        const auto& form = statement.as<statement::contract_form>();
        if (form.is_unevaluated()) break;
        auto check = render_contract_check(form, expression_options, &statement);
        check.front().insert(0, indent);
        check.back() += "\n";
        append_on_line(expression_options.anchor, output, check,
                       kept_line(expression_options, output, statement));
        break;
    }
    case statement_kind::return_statement: {
        // Postconditions are checked after the returned value is computed, and
        // before a returned name is moved into the result.
        const auto& text = statement.as<statement::expression_form>().text;
        const auto name = returned_name(text);
        // The statement begins on the line of the returned value.
        const auto breaks = breaks_before(statement, text);
        output += breaks;
        begin += breaks.size();
        output += indent +
            (statement.is_failure
                 ? std::string{expression_options.errors_skip_postconditions ? skip_postconditions : ""}
             : expression_options.run_postconditions && (text.empty() || !name.empty())
                 ? std::string{"cpp2_finally_presuccess.run(); "} : std::string{});
        const auto options = text_options_for(text_key::part::text);
        const auto returned = [&](const std::string& value) {
            return value_return_check(expression_options, statement_key(statement), text, value) +
                "return " + value + ";\n";
        };
        if (statement.is_failure) {
            output += "return cpp2::try_error" + render_cpp1_expression(text, options) + ";\n";
            break;
        }
        auto deferred_read = false;
        for (const auto* list = expression_options.deferred_names.get();
             list != nullptr && !name.empty() && !deferred_read; list = list->rest.get()) {
            deferred_read = std::ranges::find(list->names, name) != list->names.end();
        }
        const auto owned = expression_options.plan != nullptr &&
            expression_options.plan->value_returns.contains(statement_key(statement));
        const auto deferred_local = expression_options.wrapped_parameters.find(name) != nullptr;
        if (owned && (deferred_read || deferred_local)) {
            // The `decltype(auto)` result is a value: a copy, or the moved
            // value of a deferred local, which is an object.
            const auto value = render_cpp1_expression(text, options);
            output += (deferred_local ? std::string{}
                           : value_return_check(expression_options, statement_key(statement),
                                                text, value)) +
                "return std::remove_cvref_t<decltype(" + value + ")>(" + value + ");\n";
        }
        else if (deferred_read && !expression_options.forwarding_return) {
            // A copy, so that a defer neither sees the name moved from nor
            // changes the result.
            output += returned("std::as_const(" + render_cpp1_expression(text, options) + ")");
        }
        else if (is_list_expression(text) ||
                 (expression_options.braced_return_list && is_braced_initializer(text))) {
            output += "return " + render_returned_initializer(text, expression_options, options) +
                ";\n";
        }
        else if (!text.empty()) {
            output += returned(render_cpp1_expression(text, options));
        }
        else if (!expression_options.named_return_value.empty()) {
            output += "return " + expression_options.named_return_value + ";\n";
        }
        else {
            output += "return;\n";
        }
        break;
    }
    }
    if (auto hoisted = take_try_hoists(expression_options); !hoisted.empty()) {
        output.insert(begin + indent.size(), std::move(hoisted));
    }
}

auto render_statements(const std::vector<std::unique_ptr<statement>>& statements,
                       line_text& output, int depth, lowering_options& expression_options,
                       const loop_context* loop) -> void {
    for (const auto& statement : statements) {
        render_statement(*statement, output, depth, expression_options, loop);
    }
}

auto is_main_args_entry_point(const ir_declaration& declaration) -> bool {
    if (!declaration.is_entry_point || declaration.parameters.size() != 1) return false;
    return is_main_args_parameter(declaration.parameters.front());
}

auto is_assignment_operator(const ir_declaration& declaration) -> bool {
    return declaration.scope == declaration_scope::type_scope && is_assignment(declaration);
}

// A deduced parameter with a default, `y := 2`, `x: *_ = g&` or
// `y: const _ = 2`, deduces its type from an explicit template parameter whose
// default is the default argument's type below the written `*` and `const`,
// since Cpp1 deduces nothing from a default argument. A typed `forward`
// parameter's default is of its declared type, `forward s: std::string = "c"`.
auto has_defaulted_type(const declaration_signature& declaration,
                        const parameter& parsed_parameter) -> bool {
    if (parsed_parameter.default_value.empty() || parsed_parameter.is_variadic ||
        parsed_parameter.passing == passing_style::out) {
        return false;
    }
    return has_deduced_type(parsed_parameter.type) ||
        (parsed_parameter.passing == passing_style::forward &&
         !is_dependent_parameter_type(declaration, parsed_parameter.type));
}

// An `in`, `copy` or `inout` parameter `x: _ is C` deduces its value type, so
// it lowers to `C auto`, which Cpp1 orders by subsumption.
auto is_constrained_auto(const parameter& parsed_parameter) -> bool {
    const auto* constraint = parsed_parameter.type.constraint();
    // `A & B auto` is not Cpp1, so an operator constraint goes in a requires clause.
    return constraint != nullptr && !constraint->is_operator() &&
        (parsed_parameter.passing == passing_style::in ||
         parsed_parameter.passing == passing_style::in_ref ||
         parsed_parameter.passing == passing_style::copy ||
         parsed_parameter.passing == passing_style::inout);
}

// Whether a parameter needs an invented template parameter for its type: one
// with a defaulted type, a generic `out` one other than a pack, which takes the
// caller's `cpp2::impl::out<T>`, so that an explicit template argument gives
// `T`, and `x: _ is C` that is not `C auto`, an operator constraint or a
// `move` or `forward` one, since Cpp1 orders overloads by a constraint on a
// template parameter but not on `decltype(x)`.
auto needs_invented_type(const declaration_signature& declaration,
                         const parameter& parsed_parameter) -> bool {
    if (has_defaulted_type(declaration, parsed_parameter)) return true;
    if (parsed_parameter.passing == passing_style::out && !parsed_parameter.is_variadic &&
        !is_this_parameter(parsed_parameter) && has_deduced_type(parsed_parameter.type)) {
        return true;
    }
    return parsed_parameter.type.is_wildcard() && parsed_parameter.type.constraint() != nullptr &&
        !is_constrained_auto(parsed_parameter) && !parsed_parameter.is_variadic;
}

// Whether a parameter's type is an invented template parameter: one that
// needs it, and one that Cpp1 would declare with `auto` (`x: _`, `x: *_`,
// or a typed `forward` one) before one that needs it, since Cpp1 appends the
// template parameters of `auto` after the written ones, so that explicit
// template arguments are given in parameter order. A pack keeps `auto`.
auto has_invented_type(const declaration_signature& declaration,
                       const parameter& parsed_parameter) -> bool {
    if (needs_invented_type(declaration, parsed_parameter)) return true;
    const auto& parameters = declaration.parameters;
    if (parsed_parameter.is_variadic || is_this_parameter(parsed_parameter) ||
        is_that_parameter(parsed_parameter) ||
        !(has_deduced_type(parsed_parameter.type) ||
          (parsed_parameter.passing == passing_style::forward &&
           !has_deduced_type(parsed_parameter.type) &&
           !is_dependent_parameter_type(declaration, parsed_parameter.type))) ||
        parameters.empty() || &parsed_parameter < parameters.data() ||
        &parsed_parameter >= parameters.data() + parameters.size()) {
        return false;
    }
    return std::any_of(&parsed_parameter + 1, parameters.data() + parameters.size(),
        [&](const parameter& later) { return needs_invented_type(declaration, later); });
}

// Whether `parsed_parameter` is a deduced `move x: _` without an invented type,
// whose type `cpp2::not_lvalue_reference auto` binds only rvalues. GCC
// matches the atom of the concept on a placeholder across overloads, though
// not one on `decltype(x)`.
auto is_move_placeholder(const declaration_signature& declaration,
                         const parameter& parsed_parameter) -> bool {
    return parsed_parameter.passing == passing_style::move &&
        parsed_parameter.type.is_wildcard() && !is_this_parameter(parsed_parameter) &&
        !is_that_parameter(parsed_parameter) &&
        !has_invented_type(declaration, parsed_parameter);
}

// The invented template parameter of the parameter at `ordinal`. A function
// expression's also names the expression, since its lambda may be in a
// template that has one for a parameter of the same name.
auto invented_type_name(const declaration_signature& declaration,
                        const parameter& parsed_parameter, std::size_t ordinal) -> std::string {
    auto name = "__cpp2_type_" + render_parameter_name(parsed_parameter, ordinal);
    if (is_function_expression_name(declaration.name)) {
        name += declaration.name.substr(std::string_view{"__cpp2_function_expression"}.size());
    }
    return name;
}

// The type an invented template parameter's constraint checks: a `forward`
// parameter's deduces `T&` for an lvalue.
auto invented_type_subject(const declaration_signature& declaration,
                           const parameter& parsed_parameter, std::size_t ordinal) -> std::string {
    const auto name = invented_type_name(declaration, parsed_parameter, ordinal);
    return parsed_parameter.passing == passing_style::forward
        ? "std::remove_cvref_t<" + name + ">" : name;
}

// An explicit constructor called without arguments through a separate
// constructor that is not explicit, as a default constructor `(out this)` is,
// so its first parameter's default moves there.
auto has_zero_argument_constructor(const ir_declaration& declaration) -> bool {
    return declaration.has_zero_argument_constructor &&
        declaration.special_member == ir_declaration::special_member_kind::converting_constructor;
}

// An explicit constructor whose one parameter after `this` is a pack of
// deduced type is explicit only when given arguments,
// `template<typename... T> explicit(sizeof...(T) != 0) X(T&&... xs)`, so its
// pack names its template parameter, of this kind.
auto zero_argument_pack_kind(const ir_declaration& declaration, const lowering_context* context)
    -> std::optional<std::string> {
    if (!is_explicit_constructor(declaration) || declaration.parameters.size() != 2 ||
        !declaration.parameters[1].is_variadic ||
        declaration.parameters[1].passing == passing_style::out) {
        return std::nullopt;
    }
    const auto& pack = declaration.parameters[1];
    if (is_constrained_auto(pack)) return render_cpp1_type(*pack.type.constraint(), context);
    if (is_move_placeholder(declaration, pack)) return "cpp2::not_lvalue_reference";
    if (pack.type.is_wildcard() || is_typed_pack(declaration, pack)) return "typename";
    return std::nullopt;
}

// The template parameter pack that an explicit constructor's one parameter
// after `this`, a pack, expands, whose size is the number of arguments; empty
// for another constructor.
auto zero_argument_pack_size(const ir_declaration& declaration, const lowering_context* context)
    -> std::string {
    if (zero_argument_pack_kind(declaration, context)) {
        return invented_type_name(declaration, declaration.parameters[1], 2);
    }
    if (!is_explicit_constructor(declaration) || declaration.parameters.size() != 2 ||
        !declaration.parameters[1].is_variadic) {
        return {};
    }
    const auto& type = declaration.parameters[1].type;
    auto packs = declaration.enclosing_packs;
    for (const auto* parameters :
         {&declaration.template_parameters, &declaration.owner_template_parameters}) {
        for (const auto& parameter : *parameters) {
            if (parameter.is_variadic) packs.push_back(parameter.name);
        }
    }
    const auto found = std::ranges::find_if(packs, [&](const std::string& name) {
        return expands_name(type, name);
    });
    return found == packs.end() ? std::string{} : render_name(*found);
}

// With `keep_lines`, a parameter on a later source line of the declaration
// begins on it.
auto render_function_parameters(const ir_declaration& declaration, bool with_defaults,
                                const lowering_context* context,
                                const scope_model* scopes = nullptr, bool keep_lines = false)
    -> std::string {
    if (is_main_args_entry_point(declaration)) return "int const argc_, char** argv_";
    const auto is_special_member_that = [&](const parameter& value, std::size_t index) {
        return index == 1 && is_that_parameter(value) &&
            (declaration.special_member ==
                 ir_declaration::special_member_kind::copy_assignment ||
             declaration.special_member ==
                 ir_declaration::special_member_kind::move_assignment);
    };
    auto result = std::string{};
    auto first = true;
    auto line = declaration.span.begin.line;
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto& parsed_parameter = declaration.parameters[index];
        if (declaration.scope == declaration_scope::type_scope &&
            is_this_parameter(parsed_parameter)) {
            continue;
        }
        const auto begin = parsed_parameter.name_span.begin;
        const auto breaks = keep_lines && begin.line > line &&
            begin.line <= declaration.span.end.line && begin.column < generated_column
            ? begin.line - line : 0;
        if (!first) result += breaks == 0 ? ", " : ",";
        first = false;
        result += std::string(breaks, '\n');
        line += breaks;
        auto scope = lowering_detail::tag_scope{parameter_node(parsed_parameter)};
        result += scope.close([&]() -> std::string {
            // A typed pack deduces its elements, which a constraint converts.
            auto type = parsed_parameter.type.is_wildcard() ||
                    is_typed_pack(declaration, parsed_parameter)
                ? std::string{"auto"} : render_cpp1_type(parsed_parameter.type, context);
            if (has_invented_type(declaration, parsed_parameter)) {
                type = invented_type_name(declaration, parsed_parameter, index + 1);
                // `x: *_` is `T*`.
                if (!parsed_parameter.type.is_wildcard() && has_deduced_type(parsed_parameter.type)) {
                    auto invented = parsed_parameter.type;
                    invented.core() = parse_type(type);
                    type = render_cpp1_type(invented, context);
                }
            }
            else if (is_constrained_auto(parsed_parameter)) {
                type = render_cpp1_type(*parsed_parameter.type.constraint(), context) + " auto";
            }
            else if (is_move_placeholder(declaration, parsed_parameter)) {
                type = "cpp2::not_lvalue_reference auto";
            }
            if (is_special_member_that(parsed_parameter, index) ||
                (is_member_that(declaration, index) && !declaration.special_member_owner.empty())) {
                type = render_cpp1_type(declaration.special_member_owner, context);
            }
            const auto declarator = (parsed_parameter.is_variadic ? "..." : "") +
                render_parameter_name(parsed_parameter, index + 1);
            // A deduced default that is a function expression, `f := :(x) = x;`,
            // is a value of the template parameter's closure type, which a second
            // lambda would not have.
            const auto closure = !closure_default(parsed_parameter).empty() &&
                has_invented_type(declaration, parsed_parameter);
            const auto name = declarator +
                (with_defaults && !parsed_parameter.default_value.empty() &&
                 !is_assignment_operator(declaration) &&
                 !(index == 1 && has_zero_argument_constructor(declaration))
                    ? " = " + (closure
                          ? invented_type_name(declaration, parsed_parameter, index + 1) + "{}"
                          : default_breaks(parsed_parameter) + render_default_argument(parsed_parameter.default_value,
                                parsed_parameter.type, context, scopes,
                                scopes != nullptr && declaration.symbol != invalid_symbol
                                    ? scopes->inside(declaration.symbol) : scope_point{}))
                    : std::string{});
            // `that` may be unused, as in a type with no members; upstream marks it there.
            const auto prefix = is_special_member_that(parsed_parameter, index) ||
                    is_member_that(declaration, index)
                ? std::string{"[[maybe_unused]] "}
                : std::string{parameter_unused_prefix(parsed_parameter)};
            // A function type passed `in` or `copy` is passed by value; other
            // passing styles qualify it as one type name.
            if (parsed_parameter.type.core().is_function() &&
                !is_typed_pack(declaration, parsed_parameter)) {
                if (parsed_parameter.passing == passing_style::in ||
                    parsed_parameter.passing == passing_style::copy) {
                    return prefix +
                        render_cpp1_type_declaration(parsed_parameter.type, declarator, context) +
                        name.substr(declarator.size());
                }
                type = "std::type_identity_t<" + render_cpp1_type(parsed_parameter.type, context) + ">";
            }
            // A constructor's type naming its class's template parameter is deduced
            // by class template argument deduction. A pack of an enclosing class's
            // pack is `in` as a single parameter is, so an override that names
            // the elements has the same signature. A memberwise comparison takes
            // `const C&`, as Cpp1 requires.
            if (parsed_parameter.passing == passing_style::in &&
                !is_typed_pack(declaration, parsed_parameter) &&
                !has_deduced_type(parsed_parameter.type) &&
                !is_dependent_parameter_type(declaration, parsed_parameter.type) &&
                !mentions_template_parameter(declaration.owner_template_parameters,
                                             parsed_parameter.type) &&
                !names_enclosing_function_template_parameter(declaration, parsed_parameter.type) &&
                !is_member_that(declaration, index) && !is_defaulted_comparison(declaration)) {
                return prefix + "cpp2::impl::in<" + type + "> " + name;
            }
            if (parsed_parameter.passing == passing_style::out &&
                !has_deduced_type(parsed_parameter.type)) {
                return prefix + "cpp2::impl::out<" + type + "> " + name;
            }
            // A generic `out` parameter takes the caller's `cpp2::impl::out` by value,
            // of its invented type if it has one; outside a constructor, whose
            // member initializers may initialize it, the prolog copies it.
            if (parsed_parameter.passing == passing_style::out && !is_this_parameter(parsed_parameter)) {
                return prefix + (has_invented_type(declaration, parsed_parameter)
                                        ? "cpp2::impl::out<" + type + ">" : std::string{"auto"}) +
                    " " + name + (is_constructor(declaration) ? "" : "_");
            }
            auto qualifier = std::string_view{};
            switch (parsed_parameter.passing) {
            case passing_style::in: qualifier = " const&"; break;
            case passing_style::in_ref: qualifier = " const&"; break;
            case passing_style::inout:
            case passing_style::out: qualifier = "&"; break;
            case passing_style::move: qualifier = "&&"; break;
            case passing_style::forward:
                // A type naming a template parameter deduces, so it needs no constraint.
                if (!is_dependent_parameter_type(declaration, parsed_parameter.type) &&
                    !has_invented_type(declaration, parsed_parameter)) {
                    type = "auto";
                }
                qualifier = "&&";
                break;
            case passing_style::copy: break;
            }
            if (index == 1 && zero_argument_pack_kind(declaration, context)) {
                type = invented_type_name(declaration, parsed_parameter, index + 1);
            }
            return prefix + type + std::string{qualifier} + " " + name;
        }());
    }
    return result;
}

auto has_void_return(const ir_declaration& declaration) -> bool {
    const auto form = return_form_of(declaration);
    // `main: () = expr;` returns nothing, as `main: () = { expr; }` does.
    return form == return_form::implicit_void ||
        (form == return_form::implicit_deduced && declaration.is_entry_point) ||
        (form == return_form::declared && declaration.type.is_void());
}

// `::N::M::` and the inline namespace for a function of namespace `N::M`, so
// that neither a header's inline namespace nor one that a using-directive
// nominates makes the name ambiguous; empty in an anonymous namespace, which
// cannot be named.
auto named_return_qualifier(const ir_declaration& declaration, const lowering_context* context)
    -> std::string {
    const auto& lowering = context_or_default(context);
    if (lowering.program == nullptr || lowering.named_return_space.empty()) return {};
    const auto& program = *lowering.program;
    const auto* symbol = find_symbol(program, declaration.symbol);
    if (symbol == nullptr) return {};
    auto result = "::" + std::string{lowering.named_return_space} + "::";
    for (const auto* parent = find_symbol(program, symbol->parent); parent != nullptr;
         parent = find_symbol(program, parent->parent)) {
        if (parent->kind != declaration_kind::namespace_node || parent->name == "_") return {};
        result = "::" + parent->name + result;
    }
    return result;
}

auto function_return_type(const ir_declaration& declaration,
                          const lowering_context* context) -> std::string {
    const auto form = return_form_of(declaration);
    switch (form) {
    case return_form::deduced_forwarding: return "decltype(auto)";
    case return_form::deduced_forwarding_ref: return "auto&&";
    case return_form::deduced_value: return "auto";
    default: break;
    }
    // A `void` `main` is `int main` in Cpp1.
    if (declaration.is_entry_point && has_void_return(declaration)) return "int";
    switch (form) {
    case return_form::implicit_void:
    case return_form::implicit_deduced:
        if (is_assignment_operator(declaration) &&
            !declaration.special_member_owner.empty()) {
            return render_name(declaration.special_member_owner) + "&";
        }
        return form == return_form::implicit_void ? "void" : "decltype(auto)";
    case return_form::declared_forwarding: {
        // `-> forward const T` is const already.
        const auto receiver_is_const = declaration.scope == declaration_scope::type_scope &&
            has_receiver(declaration, passing_style::in) &&
            declaration.type.kind != type_kind::constant;
        // A reference to a function type, as to a function type parameter, is to
        // one type name.
        const auto type = declaration.type.core().is_function()
            ? "std::type_identity_t<" + render_cpp1_type(declaration.type, context) + ">"
            : render_cpp1_type(declaration.type, context);
        return type + (receiver_is_const ? " const&" : "&");
    }
    default: break;
    }
    // The named-return struct of a function template is a template too; a
    // function expression returns its single named value's type.
    const auto named = !declaration.named_returns.empty() &&
        !is_function_expression_name(declaration.name);
    const auto arguments = named ? render_template_arguments(declaration) : std::string{};
    const auto throws = named && !declaration.error_type.empty();
    // Qualified, since a header's function of the name has a struct of the
    // name in its own inline namespace.
    const auto space = named && declaration.scope == declaration_scope::namespace_scope
        ? named_return_qualifier(declaration, context) : std::string{};
    const auto returned = space +
        render_cpp1_type(throws ? named_return_type(declaration) : declaration.type, context) + arguments;
    return throws ? "std::expected<" + returned + ", " +
                        render_cpp1_type(declaration.error_type, context) + ">"
                  : returned;
}

// Whether the function's Cpp1 return type is `void`.
auto returns_cpp1_void(const ir_declaration& declaration, const lowering_context* context) -> bool {
    const auto discarded = lowering_detail::discarded_tags{};
    const auto type = function_return_type(declaration, context);
    return type == "void" || type.starts_with("std::void_t<");
}

auto function_prolog(const ir_declaration& declaration) -> std::string {
    auto result = is_main_args_entry_point(declaration)
        ? std::string{"auto const args = cpp2::make_args(argc_, argv_);"}
        : std::string{};
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto& parameter = declaration.parameters[index];
        if (parameter.passing != passing_style::out || !has_deduced_type(parameter.type) ||
            is_this_parameter(parameter) || is_constructor(declaration)) {
            continue;
        }
        const auto name = render_parameter_name(parameter, index + 1);
        if (!result.empty()) result += " ";
        result += "auto " + name + " = cpp2::impl::out(" + name + "_);";
    }
    return result;
}

// One typed, unnamed return value, as `-> T` or `-> forward T`.
auto has_typed_return(const ir_declaration& declaration) -> bool {
    const auto form = return_form_of(declaration);
    return declaration.named_returns.empty() && !has_void_return(declaration) &&
        (form == return_form::declared || form == return_form::declared_forwarding);
}

// An expression body that returns nothing, or a `throw` statement, is a statement.
auto uses_expression_statement_body(const ir_declaration& declaration) -> bool {
    const auto& tokens = declaration.body.tree().tokens;
    return has_void_return(declaration) || has_receiver(declaration, passing_style::out) ||
        declaration.special_member == ir_declaration::special_member_kind::destructor ||
        (!tokens.empty() && tokens.front().text == "throw");
}

auto parameter_forward_constraint(const ir_declaration& declaration,
                                  const parameter& parsed_parameter,
                                  std::size_t ordinal, const lowering_context* context)
    -> std::string {
    if (parsed_parameter.passing != passing_style::forward || parsed_parameter.is_variadic ||
        has_deduced_type(parsed_parameter.type) ||
        is_dependent_parameter_type(declaration, parsed_parameter.type)) {
        return {};
    }
    const auto name = render_parameter_name(parsed_parameter, ordinal);
    // The generated `@struct` constructor initializes its member with braces,
    // which do not narrow.
    if (declaration.is_generated) {
        return "requires { std::type_identity_t<" +
            render_cpp1_type(parsed_parameter.type, context) +
            ">{CPP2_FORWARD(" + name + ")}; }";
    }
    return "std::is_convertible_v<CPP2_TYPEOF(" + name + "), std::add_const_t<" +
        render_cpp1_type(parsed_parameter.type, context) + ">&>";
}

// `cpp2::not_lvalue_reference<T>` for a `move` parameter whose `&&` is a
// forwarding reference, as for `x: T` with `T` a type parameter of the
// function or an invented one, or `<decltype(xs)>` for a typed pack
// `xs...: X`, since a `move` parameter takes only rvalues. A concept, so it
// subsumes itself in another overload; GCC matches its atoms only for a
// named type.
auto parameter_move_constraint(const ir_declaration& declaration,
                               const parameter& parsed_parameter,
                               std::size_t ordinal, const lowering_context* context)
    -> std::string {
    if (parsed_parameter.passing != passing_style::move || is_this_parameter(parsed_parameter) ||
        is_that_parameter(parsed_parameter)) {
        return {};
    }
    const auto& type = parsed_parameter.type;
    if (is_move_placeholder(declaration, parsed_parameter)) return {};
    const auto type_parameter = type.kind == type_kind::name && type.components.size() == 1 &&
        !type.is_global && !type.components.front().has_arguments &&
        std::ranges::any_of(declaration.template_parameters, [&](const auto& value) {
            return value.name == type.components.front().identifier;
        });
    const auto invented = type.is_wildcard() && has_invented_type(declaration, parsed_parameter);
    if (!type_parameter && !type.is_wildcard() && !is_typed_pack(declaration, parsed_parameter)) {
        return {};
    }
    const auto check = "cpp2::not_lvalue_reference<" +
        (type_parameter ? render_cpp1_type(type, context)
         : invented     ? invented_type_name(declaration, parsed_parameter, ordinal)
                        : "decltype(" + render_parameter_name(parsed_parameter, ordinal) + ")") +
        ">";
    return parsed_parameter.is_variadic ? "(" + check + " && ...)" : check;
}

// `(std::is_convertible_v<CPP2_TYPEOF(x), std::add_const_t<T>&> && ...)` for a typed
// pack `x...: T`, which binds an argument of type `T` that cannot be copied or moved.
auto parameter_pack_constraint(const ir_declaration& declaration,
                               const parameter& parsed_parameter,
                               std::size_t ordinal, const lowering_context* context)
    -> std::string {
    if (!is_typed_pack(declaration, parsed_parameter)) return {};
    return "(std::is_convertible_v<CPP2_TYPEOF(" +
        render_parameter_name(parsed_parameter, ordinal) + "), std::add_const_t<" +
        render_cpp1_type(parsed_parameter.type, context) + ">&> && ...)";
}

// One condition of a `requires` clause; a compound one, `a && b` or `a || b`
// from an operator constraint, is parenthesized when joined with others.
struct constraint_condition final {
    std::string text;
    bool compound = false;
};

// The check of `constraint` on `subject`, folded over `&&` for a pack.
auto constraint_check(const type_id& constraint, const std::string& subject, bool variadic,
                      const lowering_context* context) -> constraint_condition {
    auto check = render_cpp1_constraint(constraint, subject, context);
    if (!variadic) return {std::move(check), constraint.is_operator()};
    return {"(" + (constraint.is_operator() ? "(" + check + ")" : check) + " && ...)", false};
}

// `C<CPP2_TYPEOF(x), args...>` for a `move` or `forward` parameter
// `x: _ is C<args...>`, folded over `&&` for a pack `xs...: _ is C`.
auto parameter_type_constraint(const ir_declaration& declaration,
                               const parameter& parsed_parameter,
                               std::size_t ordinal, const lowering_context* context)
    -> constraint_condition {
    const auto* constraint = parsed_parameter.type.constraint();
    if (constraint == nullptr || is_constrained_auto(parsed_parameter)) return {};
    // An invented type is the template parameter's. Another generic `out`
    // parameter, `x_` outside a constructor, is the caller's
    // `cpp2::impl::out<T>`, constraining `T`.
    const auto name = render_parameter_name(parsed_parameter, ordinal);
    const auto subject = has_invented_type(declaration, parsed_parameter)
        ? invented_type_subject(declaration, parsed_parameter, ordinal)
        : parsed_parameter.passing == passing_style::out && !is_this_parameter(parsed_parameter)
        ? "CPP2_TYPEOF(" + name + (is_constructor(declaration) ? "" : "_") + ".value())"
        : "CPP2_TYPEOF(" + name + ")";
    return constraint_check(*constraint, subject, parsed_parameter.is_variadic, context);
}

// The conditions of the template parameters `T: A & B` and `T: A | B` of
// `declaration`, whose unnamed parameters are named as `render_template_prefix` does.
auto template_parameter_conditions(const declaration_signature& declaration,
                                   const lowering_context* context)
    -> std::vector<constraint_condition> {
    const auto& parameters = declaration.template_parameters;
    const auto suffix = declaration.scope == declaration_scope::type_scope
        ? "_" + declaration.name : std::string{};
    auto conditions = std::vector<constraint_condition>{};
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        const auto& parameter = parameters[index];
        if (parameter.constraint.empty()) continue;
        auto name = render_name(parameter.name);
        if (name.empty()) name = "UnnamedTemplateParam" + std::to_string(index + 1) + suffix;
        conditions.push_back(constraint_check(parameter.constraint, name, parameter.is_variadic,
                                              context));
    }
    return conditions;
}

auto join_conditions(const std::vector<constraint_condition>& conditions) -> std::string {
    if (conditions.size() == 1) return conditions.front().text;
    auto result = std::string{};
    for (const auto& condition : conditions) {
        if (!result.empty()) result += " && ";
        result += condition.compound ? "(" + condition.text + ")" : condition.text;
    }
    return result;
}

auto function_constraint(
    const ir_declaration& declaration, const lowering_context* context, const scope_model* scopes,
    const wrapped_parameter_list& wrapped = {}) -> std::string {
    auto conditions = template_parameter_conditions(declaration, context);
    if (!declaration.requires_clause.empty()) {
        // The function's own `out` parameters come first.
        auto names = wrapped_parameter_list{};
        for (const auto& parameter : declaration.parameters) {
            if (parameter.passing == passing_style::out && !is_this_parameter(parameter) &&
                !parameter.type.is_wildcard()) {
                names.push_back({parameter.name, render_cpp1_type(parameter.type, context), true,
                                 nullptr});
            }
        }
        for (const auto& value : wrapped) names.push_back(value);
        conditions.push_back({render_requires_clause(declaration, context, scopes, names)});
    }
    // A parameter's constraints are tagged with the parameter.
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto& parsed_parameter = declaration.parameters[index];
        const auto tagged = [&](auto make) {
            auto scope = lowering_detail::tag_scope{parameter_node(parsed_parameter)};
            auto condition = constraint_condition{make()};
            condition.text = scope.close(std::move(condition.text));
            if (!condition.text.empty()) conditions.push_back(std::move(condition));
        };
        tagged([&] {
            return parameter_type_constraint(declaration, parsed_parameter, index + 1, context);
        });
        tagged([&] {
            return parameter_forward_constraint(declaration, parsed_parameter, index + 1, context);
        });
        tagged([&] {
            return parameter_move_constraint(declaration, parsed_parameter, index + 1, context);
        });
        tagged([&] {
            return parameter_pack_constraint(declaration, parsed_parameter, index + 1, context);
        });
    }
    // A converting constructor or assignment from `_`, or from a pack of `_`
    // given one argument, does not take over the copy and move of its own
    // type, nor of a type derived from it, which copies its base as in Cpp1;
    // an `out` one is no copy.
    if ((is_constructor(declaration) || is_assignment(declaration)) &&
        declaration.parameters.size() == 2 && declaration.parameters[1].type.is_wildcard() &&
        declaration.parameters[1].passing != passing_style::out &&
        !is_that_parameter(declaration.parameters[1])) {
        const auto name = render_parameter_name(declaration.parameters[1], 2);
        const auto own = "std::derived_from<std::remove_cvref_t<decltype(" + name + ")>, " +
            render_name(declaration.special_member_owner) + ">";
        conditions.push_back(declaration.parameters[1].is_variadic
            ? constraint_condition{"sizeof...(" + name + ") != 1 || (!" + own + " && ...)", true}
            : constraint_condition{"!" + own});
    }
    return join_conditions(conditions);
}

// The template parameters of `declaration`, with one for each defaulted
// parameter of deduced type. Default arguments belong only on the first declaration.
auto cpp1_template_parameters(const ir_declaration& declaration, const lowering_context* context,
                              const scope_model* scopes, bool with_defaults,
                              const enclosing_type* outside = nullptr)
    -> std::vector<cpp1_template_parameter> {
    const auto point = scopes != nullptr && declaration.symbol != invalid_symbol
        ? scopes->inside(declaration.symbol) : scope_point{};
    auto parameters = std::vector<cpp1_template_parameter>{};
    for (const auto& parameter : declaration.template_parameters) {
        parameters.push_back(render_template_parameter(parameter, context, scopes, point, outside));
    }
    if (declaration.kind == declaration_kind::function) {
        for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
            const auto& parameter = declaration.parameters[index];
            if (!has_invented_type(declaration, parameter)) continue;
            auto added = cpp1_template_parameter{};
            added.name = invented_type_name(declaration, parameter, index + 1);
            // A pointee's constraint, `x: *_ is C`, constrains it too; any
            // other constraint goes in the requires clause.
            const auto* pointee = parameter.type.is_wildcard() ? nullptr
                : parameter.type.core().constraint();
            added.kind = is_constrained_auto(parameter)
                ? render_cpp1_type(*parameter.type.constraint(), context)
                : pointee != nullptr ? render_cpp1_type(*pointee, context)
                : "typename";
            if (has_defaulted_type(declaration, parameter) &&
                !has_deduced_type(parameter.type)) {
                added.default_argument = render_cpp1_type(parameter.type, context);
            }
            else if (has_defaulted_type(declaration, parameter)) {
                auto type = "std::remove_cvref_t<decltype(" +
                    render_default_argument(parameter.default_value, parameter.type, context) +
                        ")>";
                // Each `*` takes the pointee, whose `const` the pattern gives.
                for (const auto* layer = &parameter.type; !layer->is_wildcard();
                     layer = &layer->children.front()) {
                    if (layer->kind == type_kind::pointer) {
                        type = "std::remove_cv_t<std::remove_pointer_t<" + type + ">>";
                    }
                }
                added.default_argument = std::move(type);
            }
            parameters.push_back(std::move(added));
        }
        if (const auto kind = zero_argument_pack_kind(declaration, context)) {
            parameters.push_back({*kind, std::nullopt,
                                  invented_type_name(declaration, declaration.parameters[1], 2),
                                  {}, true});
        }
    }
    if (!with_defaults) {
        for (auto& parameter : parameters) parameter.default_argument.clear();
    }
    return parameters;
}

}

auto render_template_prefix(const ir_declaration& declaration, const lowering_context* context,
                            const scope_model* scopes, bool with_defaults,
                            const enclosing_type* outside)
    -> std::string {
    return render_template_parameters(
        cpp1_template_parameters(declaration, context, scopes, with_defaults, outside),
        context, declaration.scope == declaration_scope::type_scope ? "_" + declaration.name : "");
}

namespace {

// Whether Cpp1 deduces `name` from `type`: not in a qualifier, as in
// `T::value_type`, nor in a `decltype`. An expression, as `void(T)` or `N`,
// is read as deducing what it names.
auto deduces_name(const type_id& type, std::string_view name) -> bool {
    const auto deduces = [&](const type_id& part) { return deduces_name(part, name); };
    switch (type.kind) {
    case type_kind::name:
        if (type.components.empty()) return false;
        if (type.components.size() == 1 && !type.is_global &&
            type.components.front().identifier == name) {
            return true;
        }
        return std::ranges::any_of(type.components.back().arguments, deduces);
    case type_kind::decltype_of:
        return false;
    case type_kind::expression:
    case type_kind::cpp1:
        return mentions_name(type, name);
    default:
        return std::ranges::any_of(type.children, deduces);
    }
}

// A constructor's typed `forward` parameter naming the type's template
// parameters is a constrained `auto&&`, from which class template argument
// deduction deduces nothing, so deduction guides, in the scope that declares
// the type, read it as `in`, and keep the type's template parameter defaults
// and the constructor's.
// A default argument may name the type's members, so there is one guide for
// each number of arguments instead, and none for a constructor whose
// parameter types name a member, nor for a type that a Cpp1 line declares a
// guide for, which would be ambiguous with them.
auto render_deduction_guides(const ir_declaration& type, const lowering_context* context,
                             const scope_model* scopes) -> std::string {
    if (type.template_parameters.empty() ||
        (context_or_default(context).guided_types != nullptr &&
         context_or_default(context).guided_types->contains(type.name))) {
        return {};
    }
    auto result = std::string{};
    // A guide for the same parameters, from another constructor, is left out.
    auto rendered = std::set<std::string>{};
    for (const auto& member : type.members) {
        if (member.special_member != ir_declaration::special_member_kind::converting_constructor) {
            continue;
        }
        auto guide = member;
        guide.owner_template_parameters = type.template_parameters;
        auto forwards = false;
        for (auto& parsed_parameter : guide.parameters) {
            if (parsed_parameter.passing != passing_style::forward ||
                has_deduced_type(parsed_parameter.type) ||
                !mentions_template_parameter(type.template_parameters, parsed_parameter.type)) {
                continue;
            }
            parsed_parameter.passing = passing_style::in;
            forwards = true;
        }
        // Outside the type, its members are not found.
        const auto names_member = [&](const parameter& parsed_parameter) {
            return !is_this_parameter(parsed_parameter) &&
                std::ranges::any_of(type.members, [&](const ir_declaration& other) {
                    return other.kind != declaration_kind::function &&
                        mentions_name(parsed_parameter.type, other.name);
                });
        };
        if (!forwards || std::ranges::any_of(guide.parameters, names_member)) continue;
        const auto all = guide.parameters;
        auto required = all.size();
        while (!all[required - 1].default_value.empty()) --required;
        const auto written_template_parameters = guide.template_parameters;
        for (auto count = required; count <= all.size(); ++count) {
            guide.parameters.assign(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(count));
            guide.template_parameters = written_template_parameters;
            // A parameter that is `auto` in the constructor, `y: _` or a typed pack
            // `xs...: int`, deduces a template parameter of the guide's own.
            auto placeholders = std::vector<std::size_t>{};
            for (std::size_t index = 0; index < guide.parameters.size(); ++index) {
                const auto& parsed_parameter = guide.parameters[index];
                if (!is_this_parameter(parsed_parameter) &&
                    ((has_deduced_type(parsed_parameter.type) &&
                      !has_invented_type(guide, parsed_parameter)) ||
                     is_typed_pack(guide, parsed_parameter))) {
                    placeholders.push_back(index);
                }
            }
            for (const auto index : placeholders) {
                auto& parsed_parameter = guide.parameters[index];
                auto invented = template_parameter{};
                invented.name = "__cpp2_guide_" + render_parameter_name(parsed_parameter, index + 1);
                invented.is_variadic = parsed_parameter.is_variadic;
                parsed_parameter.type = parse_type(invented.name);
                parsed_parameter.passing = passing_style::in;
                guide.template_parameters.push_back(std::move(invented));
            }
            auto parameters = cpp1_template_parameters(type, context, scopes, true);
            // The constructor's own template parameters keep their defaults,
            // unless one names a member, which is not found outside the type.
            auto own = cpp1_template_parameters(guide, context, scopes, true);
            // A guide that cannot deduce a template parameter without a
            // default could never be used, and Clang rejects it.
            const auto deduces = [&](std::string_view name, bool is_variadic, bool has_default) {
                return is_variadic || has_default ||
                    std::ranges::any_of(guide.parameters, [&](const parameter& parsed_parameter) {
                        return !is_this_parameter(parsed_parameter) &&
                            deduces_name(parsed_parameter.type, name);
                    });
            };
            auto own_deduced = true;
            for (std::size_t index = 0; index < own.size(); ++index) {
                const auto* written = index < guide.template_parameters.size()
                    ? &guide.template_parameters[index] : nullptr;
                if (written == nullptr || std::ranges::any_of(type.members,
                        [&](const ir_declaration& other) {
                            return mentions_name(written->default_type, other.name) ||
                                std::ranges::any_of(written->default_value.tree().tokens,
                                    [&](const auto& token) { return token.text == other.name; });
                        })) {
                    own[index].default_argument.clear();
                }
                if (written != nullptr) {
                    own_deduced = own_deduced && deduces(written->name, written->is_variadic,
                                                         !own[index].default_argument.empty());
                }
                parameters.push_back(std::move(own[index]));
            }
            const auto owner_deduced = std::ranges::all_of(type.template_parameters,
                [&](const template_parameter& value) {
                    return deduces(value.name, value.is_variadic, value.has_default());
                });
            if (!owner_deduced || !own_deduced) continue;
            auto unnamed = guide;
            for (auto& parsed_parameter : unnamed.parameters) {
                if (!is_this_parameter(parsed_parameter)) parsed_parameter.name.clear();
            }
            const auto prefix = render_template_parameters(parameters,
                context, type.scope == declaration_scope::type_scope ? "_" + type.name : "");
            if (!rendered.insert(prefix +
                                 render_function_parameters(unnamed, false, context)).second) {
                continue;
            }
            result += "\n" + prefix + (is_explicit_constructor(member) && count > 1 ? "explicit " : "") +
                render_name(type.name) + "(" + render_function_parameters(guide, false, context) +
                ") -> " + render_name(type.name) + render_template_arguments(type) + ";";
        }
    }
    return result;
}

}

namespace {

// The source line of `declaration`'s written requires clause, on which each
// copy of its constraint is, or 0.
auto requires_line(const ir_declaration& declaration) -> std::uint32_t {
    const auto begin = declaration.requires_clause.position_of(0);
    return begin && begin->column < generated_column ? begin->line : 0;
}

}

auto render_constraint(const ir_declaration& declaration, const lowering_context* context,
                       const scope_model* scopes) -> std::string {
    auto conditions = template_parameter_conditions(declaration, context);
    if (!declaration.requires_clause.empty()) {
        conditions.push_back({render_requires_clause(declaration, context, scopes)});
    }
    if (conditions.empty()) return {};
    return on_copied_line(requires_line(declaration),
                          "requires (" + join_conditions(conditions) + ")") + " ";
}

auto render_function_constraint(
    const ir_declaration& declaration, const lowering_context* context, const scope_model* scopes,
    const wrapped_parameter_list& wrapped) -> std::string {
    const auto conditions = function_constraint(declaration, context, scopes, wrapped);
    if (conditions.empty()) return {};
    return " " + on_copied_line(requires_line(declaration), "requires (" + conditions + ")");
}

namespace {

// `with_defaults` includes default arguments, which belong only on the first
// declaration of a function.
auto this_specifier(const ir_declaration& declaration) -> virtual_specifier {
    const auto* this_parameter = receiver(declaration);
    return this_parameter == nullptr ? virtual_specifier::none : this_parameter->this_specifier;
}

auto virtual_prefix(const ir_declaration& declaration) -> std::string {
    return this_specifier(declaration) == virtual_specifier::virtual_function ? "virtual " : "";
}

// A virtual function without a body is pure.
auto is_pure_virtual(const ir_declaration& declaration) -> bool {
    const auto specifier = this_specifier(declaration);
    return (specifier == virtual_specifier::virtual_function ||
            specifier == virtual_specifier::override_function) &&
        declaration.body.empty() && !declaration.function_statements;
}

// A written virtual destructor without a body is pure, and defined after the
// type, since every derived destructor calls it; a generated one is empty.
auto is_pure_virtual_destructor(const ir_declaration& declaration) -> bool {
    return declaration.special_member == ir_declaration::special_member_kind::destructor &&
        !declaration.is_generated && is_pure_virtual(declaration);
}

// A member `operator==` or `operator<=>` without a body, other than a pure
// virtual one, is defaulted.
auto is_defaulted_comparison(const ir_declaration& declaration) -> bool {
    return declaration.scope == declaration_scope::type_scope &&
        (declaration.name == "operator==" || declaration.name == "operator<=>") &&
        declaration.body.empty() && !declaration.function_statements &&
        !is_pure_virtual(declaration);
}

// Whether `declaration` is a copy or move function that a metafunction
// generates memberwise, which `= default` is, constexpr where it can be.
auto is_defaulted_value_set(const ir_declaration& declaration) -> bool {
    using kind = ir_declaration::special_member_kind;
    return declaration.is_generated && declaration.cpp1_body.empty() &&
        declaration.body.empty() && declaration.contracts.empty() &&
        (!declaration.function_statements ||
         declaration.function_statements->statements.empty()) &&
        declaration.parameters.size() == 2 && is_that_parameter(declaration.parameters[1]) &&
        (declaration.special_member == kind::copy_constructor ||
         declaration.special_member == kind::move_constructor ||
         declaration.special_member == kind::copy_assignment ||
         declaration.special_member == kind::move_assignment);
}

}

auto nodiscard_prefix(const ir_declaration& declaration, const lowering_context* context)
    -> std::string {
    static const auto exempt = std::set<std::string_view>{
        "operator+=", "operator-=", "operator*=", "operator/=", "operator%=",
        "operator&=", "operator|=", "operator^=", "operator<<=", "operator>>=",
        "operator++", "operator--", "operator<<", "operator>>"};
    const auto form = return_form_of(declaration);
    if (form == return_form::implicit_void || form == return_form::implicit_deduced ||
        declaration.special_member != ir_declaration::special_member_kind::none ||
        exempt.contains(declaration.name) ||
        is_function_expression_name(declaration.name) ||
        returns_cpp1_void(declaration, context)) {
        return {};
    }
    return "[[nodiscard]] ";
}

// An operator of a type without a `this` parameter, which Cpp1 takes only as a
// non-member.
auto is_friend_operator(const ir_declaration& declaration) -> bool {
    static const auto members_only = std::set<std::string_view>{
        "operator=", "operator()", "operator[]", "operator->", "operator new",
        "operator new[]", "operator delete", "operator delete[]"};
    return declaration.kind == declaration_kind::function &&
        declaration.scope == declaration_scope::type_scope &&
        declaration.name.starts_with("operator") && declaration.name.size() > 8 &&
        declaration.name[8] != '_' &&
        std::isalnum(static_cast<unsigned char>(declaration.name[8])) == 0 &&
        receiver(declaration) == nullptr &&
        declaration.special_member == ir_declaration::special_member_kind::none &&
        !declaration.is_static_function && !members_only.contains(declaration.name);
}

// A copy or move constructor's parameter `that` after `type`, tagged with
// the `that` it was made for.
auto special_that(const ir_declaration& declaration, std::string type) -> std::string {
    const auto* that = declaration.parameters.size() > 1 && declaration.parameters[1].name == "that"
        ? &declaration.parameters[1] : nullptr;
    if (that == nullptr) return type + "that";
    auto scope = lowering_detail::tag_scope{parameter_node(*that)};
    return scope.close(type + lowering_detail::tag_name(that->name_span.begin, "that", "that"));
}

auto render_function_signature(const ir_declaration& declaration, bool with_defaults,
                               const lowering_context* context, std::string_view qualifier,
                               const scope_model* scopes) -> std::string {
    const auto in_class = qualifier.empty();
    const auto owner = std::string{qualifier} + render_name(declaration.special_member_owner);
    const auto declared_noexcept = std::string{declaration.is_noexcept ? " noexcept" : ""};
    if (declaration.special_member ==
        ir_declaration::special_member_kind::user_default_constructor) {
        // `explicit` would keep `{}` from copy-list-initializing a value.
        return owner + "()" + declared_noexcept;
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::defaulted_default_constructor) {
        return render_name(declaration.special_member_owner) + "() = default";
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::copy_constructor) {
        return owner + "(" + special_that(declaration, "[[maybe_unused]] " +
            render_name(declaration.special_member_owner) + " const& ") + ")" + declared_noexcept;
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::move_constructor) {
        // One generated from a `throws` copy may throw.
        return owner + "(" + special_that(declaration, "[[maybe_unused]] " +
            render_name(declaration.special_member_owner) + "&& ") + ")" +
            (declaration.throws ? "" : " noexcept");
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::destructor) {
        const auto owner_name = render_name(declaration.special_member_owner);
        if (!in_class) return std::string{qualifier} + "~" + owner_name + "() noexcept";
        const auto specifier = this_specifier(declaration);
        return virtual_prefix(declaration) + "~" + owner_name + "() noexcept" +
            (specifier == virtual_specifier::override_function ? " override"
             : specifier == virtual_specifier::final_function ? " final" : "");
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::converting_constructor) {
        const auto pack = zero_argument_pack_size(declaration, context);
        const auto specifier = !in_class || !is_explicit_constructor(declaration) ? std::string{}
            : !pack.empty() ? "explicit(sizeof...(" + pack + ") != 0) "
            : std::string{"explicit "};
        return specifier + owner + "(" +
            render_function_parameters(declaration, with_defaults, context, scopes, true) + ")" +
            declared_noexcept;
    }
    auto result = "auto " + std::string{qualifier} + declared_name(declaration) + "(" +
        render_function_parameters(declaration, with_defaults, context, scopes, true) + ")";
    // As upstream, a move assignment and `swap(this, that)` are implicitly noexcept.
    const auto is_noexcept = declaration.is_noexcept ||
        (declaration.special_member ==
             ir_declaration::special_member_kind::move_assignment && !declaration.throws) ||
        (declaration.name == "swap" && declaration.parameters.size() == 2 &&
         is_this_parameter(declaration.parameters[0]) && declaration.parameters[1].name == "that");
    const auto specifier = this_specifier(declaration);
    if (const auto* this_parameter = receiver(declaration);
        this_parameter != nullptr && specifier != virtual_specifier::none) {
        // Virtual functions have no ref-qualifier, so they can override Cpp1 functions.
        if (this_parameter->passing == passing_style::in ||
            this_parameter->passing == passing_style::in_ref) {
            result += " const";
        }
    }
    else if (this_parameter != nullptr && !is_assignment_operator(declaration) &&
        declaration.scope == declaration_scope::type_scope) {
        switch (this_parameter->passing) {
        case passing_style::in: result += " const&"; break;
        case passing_style::in_ref: result += " const&"; break;
        case passing_style::inout: result += "&"; break;
        case passing_style::out: result += "&"; break;
        case passing_style::move: result += "&&"; break;
        case passing_style::forward: result += "&&"; break;
        case passing_style::copy: break;
        }
    }
    if (is_noexcept) result += " noexcept";
    result += " -> " + function_return_type(declaration, context);
    if (!in_class) return result;
    if (specifier == virtual_specifier::override_function) result += " override";
    if (specifier == virtual_specifier::final_function) result += " final";
    return virtual_prefix(declaration) + result;
}

auto postfix_counterpart(const ir_declaration& declaration) -> std::optional<ir_declaration> {
    if (declaration.kind != declaration_kind::function || declaration.omits_postfix ||
        (declaration.name != "operator++" && declaration.name != "operator--") ||
        declaration.parameters.size() != 1) {
        return std::nullopt;
    }
    auto result = declaration;
    result.parameters.push_back({passing_style::copy, parse_type("int"), "_"});
    if (result.deduction == return_deduction::by_forwarding_typed) result.deduction = return_deduction::none;
    else if (result.deduction != return_deduction::none) result.deduction = return_deduction::by_value;
    result.is_noexcept = false;
    result.contracts.clear();
    result.function_statements.reset();
    result.body = {};
    result.cpp1_body.clear();
    result.alias = {};
    // A template of an operand `CPP2_T` that is `X` and can be copied, for an
    // operand type `X` that may not be copyable.
    if (declaration.postfix_if_copyable) {
        auto parameter = template_parameter{};
        parameter.name = "CPP2_T";
        result.requires_clause = parsed_expression{"std::same_as<CPP2_T, " +
            result.parameters.front().type.text + "> && std::copy_constructible<CPP2_T>", declaration.body.tree().grammar};
        result.template_parameters = {std::move(parameter)};
        result.parameters.front().type = parse_type("CPP2_T");
        if (result.type.text == declaration.parameters.front().type.text) {
            result.type = parse_type("CPP2_T");
        }
    }
    return result;
}

auto render_postfix_signature(const ir_declaration& postfix, const lowering_context* context,
                              const scope_model* scopes,
                              std::string_view qualifier, bool is_inline)
    -> std::string {
    return render_template_prefix(postfix, context, scopes) + (is_inline ? "inline " : "") +
        (postfix.is_constexpr ? "constexpr " : "") +
        render_function_signature(postfix, false, context, qualifier) +
        render_function_constraint(postfix, context, scopes);
}

auto declaration_node(const ir_declaration& declaration) -> std::optional<cpp2_ref> {
    if (declaration.made_for) return lowering_detail::source_node(*declaration.made_for, node_kind::generated);
    if (!declaration.is_generated && declaration.span.begin.column < generated_column) {
        return lowering_detail::source_node(declaration.span, node_kind::declaration);
    }
    // A member a metafunction parsed, which ends at a generated position, and
    // the members nested in it are tagged with the declaration it was
    // generated for.
    auto span = declaration.span;
    if (span.end.column >= generated_column) {
        const auto origin = lowering_detail::generated_origin(span.begin);
        if (!origin) return std::nullopt;
        span = *origin;
    }
    return lowering_detail::source_node(span, node_kind::generated);
}

auto generated_node(const ir_declaration& declaration) -> std::optional<cpp2_ref> {
    auto node = declaration_node(declaration);
    if (node) node->kind = node_kind::generated;
    return node;
}

auto declared_name(const ir_declaration& declaration) -> std::string {
    auto name = render_name(declaration.name);
    if (declaration.is_generated) return name;
    return lowering_detail::tag_name(declaration.span.begin, declaration.name, std::move(name));
}

auto render_function_declaration(const ir_declaration& declaration, const lowering_context* context,
                                 const scope_model* scopes, std::string_view space) -> std::string {
    const auto postfix = postfix_counterpart(declaration);
    return tagged_declaration(declaration, [&] { return render_named_return_struct(declaration, context, false, {}, space) +
        render_template_prefix(declaration, context, scopes) +
        nodiscard_prefix(declaration, context) +
        (declaration.is_constexpr || !declaration.alias.empty() ? "constexpr " : "") +
        render_function_signature(declaration, true, context, {}, scopes) +
        render_function_constraint(declaration, context, scopes) + ";" +
        (postfix ? "\n" + render_postfix_signature(*postfix, context, scopes) + ";"
                 : std::string{}); });
}

namespace {

auto postfix_operand(const ir_declaration& postfix) -> std::string {
    return is_this_parameter(postfix.parameters.front())
        ? std::string{"*this"} : render_parameter_name(postfix.parameters.front(), 1);
}

// The constructor without arguments of `has_zero_argument_constructor`, defined
// in the class: `V() : V(3) {}`, with the constructor's written template
// parameters and constraint. A typed `forward` parameter's default is of its type.
auto render_zero_argument_constructor(const ir_declaration& declaration,
                                      const lowering_context* context,
                                      const scope_model* scopes) -> std::string {
    const auto& first = declaration.parameters[1];
    auto argument = render_default_argument(first.default_value, first.type, context, scopes,
        scopes != nullptr && declaration.symbol != invalid_symbol
            ? scopes->inside(declaration.symbol) : scope_point{});
    if (has_defaulted_type(declaration, first) && !has_deduced_type(first.type)) {
        argument = "static_cast<" + render_cpp1_type(first.type, context) + ">(" + argument + ")";
    }
    auto head = declaration;
    head.parameters.resize(1);
    const auto owner = render_name(declaration.special_member_owner);
    return render_template_prefix(head, context, scopes, true) +
        render_constraint(head, context, scopes) +
        (declaration.is_constexpr ? "constexpr " : "") + owner + "() : " + owner + "(" +
        argument + ") {}";
}

}

auto is_named_return_struct_defined_after(const ir_declaration& function,
                                          const enclosing_type* types,
                                          const lowering_context* context) -> bool {
    if (function.kind != declaration_kind::function || function.named_returns.size() < 2) {
        return false;
    }
    if (context == nullptr || context->bindings == nullptr || context->declarations == nullptr) {
        return false;
    }
    // The declarations the named return types name, and the types the type
    // aliases among them hold.
    auto held = std::vector<const ir_declaration*>{};
    auto seen = std::set<const ir_declaration*>{};
    for (const auto& binding : context->bindings->of(function.symbol)) {
        const auto at = binding.name->span.begin;
        const auto in_return = std::ranges::any_of(function.named_returns, [&](const auto& named) {
            const auto& span = named.value.type.span;
            return std::pair{span.begin.line, span.begin.column} <= std::pair{at.line, at.column} &&
                std::pair{at.line, at.column} < std::pair{span.end.line, span.end.column};
        });
        const auto* target = in_return ? bound_declaration(binding, *context) : nullptr;
        if (target == nullptr) continue;
        held.push_back(target);
        if (target->kind == declaration_kind::type && !target->alias.empty()) {
            add_alias_held(*target, *context, held, seen);
        }
    }
    for (; types != nullptr; types = types->outer) {
        if (std::ranges::find(held, types->type) != held.end()) return true;
        for (const auto* nested : nested_types_defined_after(*types->type, context)) {
            if (std::ranges::find(held, nested) != held.end()) return true;
        }
    }
    return false;
}

auto render_named_return_struct(const ir_declaration& declaration, const lowering_context* context,
                                bool declared_only,
                                std::string_view qualifier, std::string_view space,
                                const enclosing_type* outside) -> std::string {
    if (declaration.named_returns.empty()) return {};
    // A function template's struct takes its template parameters.
    auto parameters = std::vector<cpp1_template_parameter>{};
    for (const auto& parameter : declaration.template_parameters) {
        parameters.push_back(render_template_parameter(parameter, context, nullptr, {}, outside));
        parameters.back().default_argument.clear();
    }
    const auto head = render_template_parameters(parameters,
        context, declaration.scope == declaration_scope::type_scope ? "_" + declaration.name : "");
    auto result = std::string{};
    // Each type, and member, is tagged with its named return.
    if (declaration.named_returns.size() == 1) {
        auto scope = lowering_detail::tag_scope{parameter_node(declaration.named_returns.front().value)};
        result = head + "using " + named_return_type(declaration).text + " = " +
            scope.close(render_cpp1_type(declaration.named_returns.front().value.type, context)) +
            "; ";
    }
    else {
        result = head + "struct " + std::string{qualifier} + named_return_type(declaration).text;
        if (declared_only) return result + "; ";
        result += " {";
        // The values' types, for `cpp2::impl::owner` (see `owned_data_list`).
        auto types = std::string{};
        auto listed = context != nullptr && context->experiments.enabled("owning-last-use");
        for (const auto& named : declaration.named_returns) {
            auto scope = lowering_detail::tag_scope{parameter_node(named.value)};
            const auto name = lowering_detail::tag_name(named.value.name_span.begin,
                named.value.name, render_name(named.value.name));
            result += " " + scope.close(render_cpp1_type_declaration(named.value.type, name,
                                                                     context) + ";");
            types += (types.empty() ? "decltype(" : ", decltype(") + name + ")";
            listed = listed || named.value.type.kind != type_kind::fundamental;
        }
        if (listed) result += " using __cpp2_data = cpp2::impl::data_of<" + types + ">;";
        result += " }; ";
    }
    if (space.empty() || declaration.scope == declaration_scope::type_scope) return result;
    return "inline namespace " + std::string{space} + " { " + result + "} ";
}

namespace {

// `{ std::move(a.value()), std::move(b) }`; deferred values are unwrapped. A
// single value returns as itself: `a`, or `std::move(a.value())` if deferred.
// With `copy` (in a function with a defer, which may read them), the values
// are copied rather than moved. The several values of a function declared
// `throws(E)` initialize the struct in its `std::expected`.
auto render_named_return_value(const ir_declaration& declaration, bool copy,
                               const lowering_context* context) -> std::string {
    const auto value = [&](const initialized_parameter& named) {
        const auto name = lowering_detail::tag_name(named.value.name_span.begin, named.value.name,
                                                    render_name(named.value.name));
        if (copy) {
            return named.initializer.empty() ? name + ".value()" : "std::as_const(" + name + ")";
        }
        return "std::move(" + name + (named.initializer.empty() ? ".value())" : ")");
    };
    if (declaration.named_returns.size() == 1) {
        const auto& named = declaration.named_returns.front();
        return named.initializer.empty() || copy ? value(named)
            : lowering_detail::tag_name(named.value.name_span.begin, named.value.name,
                                        render_name(named.value.name));
    }
    const auto open = declaration.error_type.empty()
        ? std::string{"{ "} : function_return_type(declaration, context) + "{ std::in_place, ";
    auto result = open;
    for (const auto& named : declaration.named_returns) {
        if (result.size() > open.size()) result += ", ";
        result += value(named);
    }
    return result + " }";
}

// Whether a member initializer sets a pack of bases, `this: Ts...`.
auto is_base_pack(const ir_declaration::member_initializer& base) -> bool {
    return base.is_base && base.member.ends_with("...");
}

// The base type of a member initializer, `Ts` for a pack of bases. Its member
// templates of a dependent scope take `template`, but not `typename`.
auto render_base_type(const ir_declaration::member_initializer& base,
                      const cpp1_expression_options& options) -> std::string {
    auto type = parse_dependent_type(
        is_base_pack(base) ? base.member.substr(0, base.member.size() - 3) : base.member,
        options.scopes, options.point);
    type.is_dependent = false;
    type.has_type_marker = false;
    return render_cpp1_type(type, options.context);
}

// The name that `source`, the statement `member = value;` that a member
// initializer replaces, assigns, and where it is written.
auto initializer_target(const statement* source)
    -> std::optional<std::pair<std::string, source_position>> {
    if (source == nullptr || source->kind != statement_kind::expression) return std::nullopt;
    const auto& text = source->as<statement::expression_form>().text.tree();
    const auto equals = std::ranges::find(text.tokens, "=", &expression_token::text);
    if (equals == text.tokens.end() || equals == text.tokens.begin() ||
        (equals - 1)->kind != expression_token_kind::identifier) {
        return std::nullopt;
    }
    // The member's name, or the base's qualified name.
    auto name = std::string{};
    for (auto token = text.tokens.begin(); token != equals; ++token) {
        if (token->kind != expression_token_kind::identifier && token->text != "::") return std::nullopt;
        name += (token == text.tokens.begin() ? std::string{} : token->leading) + token->text;
    }
    const auto at = text.position_of(0);
    if (!at) return std::nullopt;
    return std::pair{std::move(name), *at};
}

// The value of a member initializer, placed where `source`, the statement
// `member = value;` it replaces, if any, writes it; for a pack of bases,
// `Ts... = ts...;` gives the pattern `ts`.
auto initializer_value(const ir_declaration::member_initializer& base,
                       expression_grammar grammar, const statement* source = nullptr)
    -> parsed_expression {
    auto value = is_base_pack(base) && base.value.ends_with("...")
        ? base.value.substr(0, base.value.size() - 3) : base.value;
    auto begin = std::optional<source_position>{};
    if (source != nullptr && source->kind == statement_kind::expression) {
        const auto& text = source->as<statement::expression_form>().text.tree();
        const auto equals = std::ranges::find(text.tokens, "=", &expression_token::text);
        if (equals != text.tokens.end() && equals + 1 != text.tokens.end() &&
            value.starts_with((equals + 1)->text)) {
            begin = text.position_of(static_cast<std::size_t>(equals + 1 - text.tokens.begin()));
        }
    }
    return parsed_expression{std::move(value), grammar, begin};
}

// Whether a base's value is `that` or `(that)`, a copy or move from `that`.
auto is_that_value(std::string_view value) -> bool {
    return value == "that" || value == "(that)";
}

// A base copied or moved from `that` is cast so the base's own copy or move
// is chosen over any converting constructor or assignment. A leading
// `Base = that;` moves at the last use of `that`.
auto render_base_from_that(const ir_declaration::member_initializer& base,
                           const cpp1_expression_options& options) -> std::string {
    const auto moves = base.move_that ||
        (base.source && render_cpp1_expression(base.value, options)
                            .find("cpp2::move(that)") != std::string::npos);
    return "static_cast<" + render_base_type(base, options) + (moves ? "&&" : " const&") + ">(that)";
}

// An expression statement's text as in a function body, without its semicolon.
auto render_statement_text(const statement& value, const lowering_options& options)
    -> std::string {
    const auto& text = value.as<statement::expression_form>().text;
    auto rendered =
        render_cpp1_expression(text, statement_text_options(options, value));
    while (!rendered.empty() && (rendered.back() == ';' || rendered.back() == ' ')) {
        rendered.pop_back();
    }
    return rendered;
}

// The last uses in the value of the `member = value;` statement `source`:
// those after the `=`.
auto initializer_last_uses(const statement* source, const lowering_options& options)
    -> std::vector<last_use> {
    if (source == nullptr || options.plan == nullptr) return {};
    const auto& text = source->as<statement::expression_form>().text;
    const auto* uses = last_uses_in(options, statement_key(*source));
    if (uses == nullptr) return {};
    const auto& tokens = text.tree().tokens;
    const auto equals = std::find_if(tokens.begin(), tokens.end(),
                                     [](const auto& token) { return token.text == "="; });
    const auto offset = static_cast<std::size_t>(equals - tokens.begin()) + 1;
    auto result = std::vector<last_use>{};
    for (auto use : *uses) {
        if (use.path.empty() || use.path.front() < offset) continue;
        use.path.front() -= offset;
        result.push_back(std::move(use));
    }
    return result;
}

// Rendered text in pieces, each with the source line it begins on, or 0 to
// continue the line before it.
using line_pieces = std::vector<std::pair<std::uint32_t, std::string>>;

auto joined_text(const line_pieces& pieces) -> std::string {
    auto result = std::string{};
    for (const auto& piece : pieces) result += piece.second;
    return result;
}

// Appends `pieces` to `output`, which `anchor` describes, beginning each piece
// that has a line on it where the text before it ends on another line, without
// the spaces that end that text, and indenting each piece that begins an output
// line by `indent`.
auto append_pieces(line_anchor& anchor, line_text& output, const line_pieces& pieces,
                   std::string_view indent) -> void {
    for (const auto& [line, text] : pieces) {
        if (line != 0 && anchor.lines.at_end(output) != line) {
            if (!output.ends_with_newline()) {
                auto& tail = output.tail();
                tail.erase(std::min(tail.find_last_not_of(' ') + 1, tail.size()));
                anchor.lines.counted = std::min(anchor.lines.counted, tail.size());
                output += "\n";
            }
            place_on_line(anchor, output, line);
        }
        if (output.ends_with_newline() && !text.empty()) output += indent;
        output += text;
    }
}

// The source line of `position` in `declaration`. A generated position, at a
// generated column or where a generated declaration begins, is on the line of
// a generated declaration and on none (0) in a written one. A member generated
// from a written one, as the assignment from `(out this, x)`, shares its
// statements and their lines.
auto own_line(const ir_declaration& declaration, source_position position) -> std::uint32_t {
    const auto generated = position.column >= generated_column ||
        (declaration.is_generated && position.line == declaration.span.begin.line &&
         position.column == declaration.span.begin.column);
    if (!generated) return position.line;
    return declaration.is_generated ? declaration.span.begin.line : 0;
}

// The source line of the statement `source` of `declaration`, or 0 for none
// or a generated one.
auto statement_line(const ir_declaration& declaration, const statement* source)
    -> std::uint32_t {
    return source == nullptr ? 0 : own_line(declaration, source->span.begin);
}

// The source line of the value of the `member = value;` statement `source` of
// `declaration`, or 0 for none or a generated one.
auto value_line(const ir_declaration& declaration, const statement* source) -> std::uint32_t {
    if (statement_line(declaration, source) == 0) return 0;
    const auto& text = source->as<statement::expression_form>().text;
    const auto& tokens = text.tree().tokens;
    const auto equals = std::find_if(tokens.begin(), tokens.end(),
                                     [](const auto& token) { return token.text == "="; });
    const auto begin = equals == tokens.end() ? std::nullopt
        : text.position_of(static_cast<std::size_t>(equals - tokens.begin()) + 1);
    return begin ? begin->line : source->span.begin.line;
}

// A constructor's precondition checks as one expression, or empty: each check
// is a lambda on the line of its `pre`, which captures the location where it
// is created, so a violation reports the constructor and that line.
auto precondition_expression(const ir_declaration& declaration,
                             const lowering_options& expression_options) -> line_pieces {
    auto checks = line_pieces{};
    for (const auto* contract : function_contracts(declaration, false)) {
        const auto line = own_line(declaration, contract->begin);
        auto prefix = std::string{checks.empty() ? "" : ", "} +
            "[& CPP2_SOURCE_LOCATION_CAPTURE]{ ";
        for (auto& segment : render_contract_check(*contract, expression_options, nullptr, true)) {
            checks.emplace_back(line, prefix + segment);
            prefix.clear();
        }
        checks.emplace_back(line, " }()");
    }
    return checks;
}

// Whether an initializer's value begins with a pack expansion, `xs...` or
// `(f(xs)..., 1)`, which evaluates its first value once for each element, or
// with a list, `((a, b), c)` or `((), c)`, which is no value to join to.
auto begins_without_value(const parsed_expression& value) -> bool {
    const auto& tree = value.tree();
    const auto& root = single_expression(tree);
    const auto list = is_expression_list(value) && !root.children.empty();
    const auto& first = list ? root.children.front() : root;
    return (first.last > first.first && tree.tokens[first.last - 1].text == "...") ||
        (list && first.kind == expression_kind::group && is_list_group(tree.tokens, first));
}

// The lines of the pieces that set a function's members, which begins on
// `current`: a piece that copies a member's declared initializer is on its
// line, and the next piece with no line of its own resumes the line before it,
// as does what follows the pieces, which `end` adds.
struct copied_lines final {
    std::uint32_t current = 0;
    std::uint32_t resumed = 0;

    // The line of a piece on `line`, 0 to continue, that copies one from
    // `copied`, 0 for none.
    auto next(std::uint32_t line, std::uint32_t copied) -> std::uint32_t {
        if (copied != 0) {
            if (resumed == 0) resumed = current;
            line = copied;
        }
        else if (line != 0) resumed = 0;
        else line = std::exchange(resumed, 0);
        if (line != 0) current = line;
        return line;
    }

    // An empty piece that resumes the line before a copy the pieces end with,
    // so that the function does not end on an earlier line than it begins.
    auto end(line_pieces& pieces) -> void {
        if (resumed != 0) pieces.emplace_back(std::exchange(resumed, 0), "");
    }
};

struct rendered_member_initializers final {
    // `: a{x}, b{y}`, each on the line of the statement it replaces or the
    // initializer it copies, as `copied_lines` places it.
    line_pieces pieces;
    // The `out` parameter initializations no value follows, for the body.
    line_pieces remaining;
    // Whether the precondition checks were placed before the first value.
    bool checked = false;
};

// The precondition checks `checks`, then the `out` parameter initializations,
// precede the first value an initializer evaluates, joined to its first
// element by the comma operator; with `after_bases`, the checks precede the
// first data member's.
auto render_member_initializers(const ir_declaration& declaration,
                                lowering_options expression_options,
                                const line_pieces& checks = {},
                                bool after_bases = false) -> rendered_member_initializers {
    auto output = rendered_member_initializers{};
    if (declaration.member_initializers.empty()) return output;
    auto& pieces = output.pieces;
    auto first = true;
    auto out_initializations = line_pieces{};
    const auto sources = initializer_sources{declaration};
    auto lines = copied_lines{declaration.span.begin.line};
    for (const auto& initializer : declaration.member_initializers) {
        const auto* source = sources.find(initializer);
        // A member's initializer is on the line of its value.
        const auto line = lines.next(initializer.member.empty()
                                         ? statement_line(declaration, source)
                                         : value_line(declaration, source),
                                     initializer.line);
        if (initializer.member.empty()) {
            out_initializations.emplace_back(
                line, render_statement_text(*source, expression_options) + ", ");
            continue;
        }
        pieces.emplace_back(line, first ? ": " : ", ");
        auto& result = pieces.back().second;
        first = false;
        const auto uses = initializer_last_uses(source, expression_options);
        auto options = expression_options;
        if (source != nullptr) options.last_uses = &uses;
        // A pack of bases is initialized as `Ts{ts}...`.
        const auto value = initializer_value(initializer, grammar_of(expression_options.lowering().experiments), source);
        const auto target = initializer_target(source);
        const auto name = lowering_detail::tag_name(target ? target->second : source_position{},
            target ? std::string_view{target->first} : std::string_view{},
            initializer.is_base ? render_base_type(initializer, expression_options)
                                : render_name(initializer.member));
        const auto expansion = is_base_pack(initializer) ? "..." : "";
        const auto from_that = initializer.is_base && is_that_value(initializer.value);
        const auto checks_here = !output.checked && !checks.empty() &&
            !(after_bases && initializer.is_base);
        auto prefix = checks_here ? checks : line_pieces{};
        if (!prefix.empty()) prefix.emplace_back(0, ", ");
        prefix.insert(prefix.end(), out_initializations.begin(), out_initializations.end());
        // A helper base, an aggregate, is given its member constructed as
        // `m{value}` would be, `H{T{value}}`, which may call an explicit
        // constructor and take a list.
        const auto held = from_that || !initializer.is_base || initializer.type.empty()
            ? std::string{}
            : braced_value_type(initializer.type, options.scopes, options.point,
                                expression_options.context);
        // A data member or a helper base's member initialized from one value
        // that may already have its type, which `M{x}` could take as an
        // initializer_list's element, is direct-initialized: a copy or move
        // from `that` as `m(that.m)`, any other value as
        // `m(cpp2::impl::braced<M>(x))`. So is a base copied or moved from
        // `that`, `B(static_cast<B const&>(that))`; a base set from another
        // value keeps `B{x}`, since an abstract `B` cannot be a `braced` result.
        const auto held_type = !initializer.is_base || !initializer.type.empty()
            ? initializer.type
            : parse_type(is_base_pack(initializer)
                             ? initializer.member.substr(0, initializer.member.size() - 3)
                             : initializer.member);
        const auto copies_that = from_that || (!initializer.is_base && !initializer.source &&
            (initializer.value == "that." + render_name(initializer.member) ||
             initializer.value == "cpp2::move(that)." + render_name(initializer.member)));
        // So is a member whose type may be a reference, which
        // `cpp2::impl::braced` rejects binding a temporary that it would outlive.
        const auto direct = (!initializer.is_base || !initializer.type.empty() || from_that) &&
            !held_type.empty() && !is_list_initializer(value) &&
            (initializes_through_braced(held_type, value, options) ||
             (!initializer.is_base && !value.empty() &&
              may_be_reference_type(held_type, options.scopes, options.point)));
        const auto open = !direct ? "{" + (held.empty() ? "" : held + "{")
            : !held.empty()
            ? "{cpp2::impl::braced<" + render_cpp1_type(held_type, expression_options.context) +
                ">("
            : copies_that ? std::string{"("}
            : "(cpp2::impl::braced<" + render_cpp1_type(held_type, expression_options.context) +
                ">(";
        const auto close = std::string{!direct ? (held.empty() ? "}" : "}}")
                                       : !held.empty() ? ")}" : copies_that ? ")" : "))"};
        // A pack of bases, or a value that begins with an expansion, may
        // evaluate its first value any number of times, and a list cannot
        // be joined to, so the prefix precedes a later value or the body.
        if (!prefix.empty() && !is_base_pack(initializer) &&
            (from_that || (!is_empty_initializer(value.source()) &&
                           !begins_without_value(value)))) {
            auto items = from_that ? std::vector{render_base_from_that(initializer, options)}
                : is_expression_list(value) ? render_cpp1_expression_items(value, options)
                : std::vector{render_cpp1_expression(value, options)};
            result += name + open + "(";
            pieces.insert(pieces.end(), prefix.begin(), prefix.end());
            auto rest = std::string{};
            for (auto index = std::size_t{0}; index < items.size(); ++index) {
                rest += (index == 0 ? "" : ", ") + items[index] + (index == 0 ? ")" : "");
            }
            pieces.emplace_back(line, rest + close + expansion);
            output.checked = output.checked || checks_here;
            out_initializations.clear();
            continue;
        }
        if (direct) {
            result += name + open +
                (from_that ? render_base_from_that(initializer, options)
                           : render_initializer(value, options).text) +
                close + expansion;
            continue;
        }
        result += from_that
            ? name + "{" + render_base_from_that(initializer, options) + "}"
            : !held.empty()
            ? name + "{" + held + render_object_initializer(value, options) + "}"
            : initializer.is_base || is_braced_initializer(value)
            ? name + render_object_initializer(value, options)
            : name + "{" + render_cpp1_expression(value, options) + "}";
        result += expansion;
    }
    lines.end(pieces);
    if (!out_initializations.empty()) {
        auto& last = out_initializations.back().second;
        last.resize(last.size() - 2);
        output.remaining = std::move(out_initializations);
    }
    return output;
}

}

auto render_lazy_declarator(const type_id& type, std::string_view name,
                            const lowering_context* context) -> std::string {
    return "cpp2::lazy<" + render_cpp1_type(type, context) + "> " + std::string{name};
}

namespace {

auto render_lazy_initializer(const type_id& type, const parsed_expression& initializer,
                             const cpp1_expression_options& expression_options) -> std::string {
    return "{[]{ return " + render_typed_initializer(initializer, type,
        value_initialized_type(type, expression_options.context), expression_options) + "; }}";
}

}

auto is_deferred_object(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::object && declaration.alias.empty() &&
        declaration.cpp1_text.empty() && declaration.template_parameters.empty() &&
        !declaration.type.is_wildcard() &&
        (declaration.scope == declaration_scope::file ||
         declaration.scope == declaration_scope::namespace_scope);
}

namespace {

// Whether a definition is `inline` where definitions are: a function defined outside its
// class, other than `main`, or an object at namespace scope that is not
// already `inline constexpr`.
auto is_inline_in_header(const ir_declaration& declaration, member_mode mode,
                         std::string_view lambda_head) -> bool {
    const auto at_namespace_scope = declaration.scope == declaration_scope::file ||
        declaration.scope == declaration_scope::namespace_scope;
    if (declaration.kind == declaration_kind::object) {
        return at_namespace_scope && declaration.alias.empty();
    }
    return declaration.kind == declaration_kind::function && lambda_head.empty() &&
        !is_function_expression_name(declaration.name) &&
        (mode == member_mode::definition ||
         (mode == member_mode::inline_body && at_namespace_scope)) &&
        !declaration.is_entry_point;
}

}

auto is_defined_out_of_line(const ir_declaration& declaration, const lowering_options& options)
    -> bool {
    using kind = ir_declaration::special_member_kind;
    return declaration.kind == declaration_kind::function &&
        declaration.scope == declaration_scope::type_scope && declaration.cpp1_text.empty() &&
        declaration.alias.empty() && !is_friend_operator(declaration) &&
        (options.members_in_constrained_class == nullptr ||
         !options.members_in_constrained_class->contains(&declaration)) &&
        ((!declaration.is_constexpr &&
          (options.deduced_members_in_class == nullptr ||
           !options.deduced_members_in_class->contains(&declaration))) ||
         (options.members_defined_late != nullptr &&
                                       options.members_defined_late->contains(&declaration)) ||
         (options.aliases_defined_early != nullptr &&
          options.aliases_defined_early->contains(&declaration))) &&
        declaration.special_member != kind::defaulted_default_constructor &&
        declaration.special_member != kind::deleted_copy_constructor &&
        declaration.special_member != kind::deleted_copy_assignment &&
        !is_defaulted_value_set(declaration) &&
        (!is_pure_virtual(declaration) || is_pure_virtual_destructor(declaration)) &&
        !is_defaulted_comparison(declaration);
}

namespace {

// A nested type of `type`, other than an alias.
auto is_nested_type(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::type && member.alias.empty();
}

// A data member of a type, other than a base.
auto is_data_member(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::object && member.alias.empty() && member.name != "this";
}

// The public alias `__cpp2_data` that lists the types of a type's data
// members, held types and bases, through which `cpp2::owns_data` tells
// whether it owns its data: when one is not a fundamental type, or with
// experiment `owning-last-use`, which takes a type not listed to refer.
auto owned_data_list(const ir_declaration& type, const lowering_context* context) -> std::string {
    auto listed = context != nullptr && context->experiments.enabled("owning-last-use");
    auto types = std::string{};
    const auto add = [&](std::string text, bool fundamental) {
        types += (types.empty() ? "" : ", ") + std::move(text);
        listed = listed || !fundamental;
    };
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::object && member.name == "this") {
            // A qualified base may be dependent, which a template argument
            // names with `typename`; only a `::` outside brackets qualifies it.
            auto base = render_cpp1_base_type(member.type, context);
            auto depth = 0;
            auto qualified = false;
            for (std::size_t i = 0; i + 1 < base.size() && !qualified; ++i) {
                if (base[i] == '<' || base[i] == '(') ++depth;
                else if (base[i] == '>' || base[i] == ')') --depth;
                else qualified = depth == 0 && base[i] == ':' && base[i + 1] == ':';
            }
            if (qualified && !base.starts_with("decltype")) base.insert(0, "typename ");
            add(std::move(base), false);
        }
        else if (is_data_member(member) && !member.is_lazy) {
            add("decltype(" + declared_name(member) + ")",
                member.type.kind == type_kind::fundamental);
        }
    }
    for (const auto& held : type.held_types) add(render_cpp1_type(held, context), false);
    return listed ? "public: using __cpp2_data = cpp2::impl::data_of<" + types + ">; " : "";
}

// Decides by its bindings whether a type-scope object alias is declared
// `static const` in its type and defined after all type definitions, as
// upstream, rather than defined in the class. Its outermost type, and each
// type in it, is incomplete in the class: so is one whose declared type names
// such a type, also through type aliases. So is a typed one whose value, also
// in the body of a function expression it holds, names a member function of
// such a type, which the class cannot evaluate before it is complete, or such
// a type, other than as the operand of `sizeof` or `alignof` of a nested type
// complete in the class, or names another alias that is out of line: one of
// its type, one of a nested type not defined in the class, or one of an
// enclosing type that names the nested type enclosing it there, which is then
// defined after it, or an alias of another type in the outermost one. A
// deduced alias, which stays in the class, is decided too: whether its value
// names one of these. `decided` holds the aliases decided or being decided.
class alias_decider final {
public:
    alias_decider(alias_decisions& decided, const lowering_context& context)
        : decided_{decided}, context_{context}, index_{*context.declarations},
          bindings_{*context.bindings} {}

    auto decide(const ir_declaration& member) -> nested_call<bool>;

private:
    // Whether `target` is a type in `outer`, or a type alias that names one.
    auto names_type_in(const ir_declaration& target, const ir_declaration& outer,
                       std::set<const ir_declaration*>& seen) const -> bool;
    // Whether the type `scope`, `type` or a type in it, is complete in
    // `type`: each type from it to `type` is defined in its enclosing type.
    auto complete_in(const ir_declaration& scope, const ir_declaration& type) -> bool;
    // Whether `binding` names the operand of `sizeof` or `alignof` in the value
    // of `member`, as `sizeof(inner)`.
    auto in_size_operand(const ir_declaration& member, const declaration_binding& binding) const
        -> bool;
    // Whether the value of `constant`, through the constants it names, names
    // `nested` or a declaration in it.
    auto reaches(const ir_declaration& constant, const ir_declaration& nested) -> nested_call<bool>;

    alias_decisions& decided_;
    const lowering_context& context_;
    const declaration_index& index_;
    const declaration_bindings& bindings_;
    std::map<const ir_declaration*, std::vector<const ir_declaration*>> after_;
    std::map<std::pair<const ir_declaration*, const ir_declaration*>, bool> reached_;
};

auto alias_decider::names_type_in(const ir_declaration& target, const ir_declaration& outer,
                                  std::set<const ir_declaration*>& seen) const -> bool {
    if (target.kind != declaration_kind::type || !seen.insert(&target).second) return false;
    if (target.alias.empty()) return index_.within(target, outer);
    return std::ranges::any_of(bindings_.of(target.symbol), [&](const declaration_binding& binding) {
        const auto* named = bound_declaration(binding, context_);
        return named != nullptr && names_type_in(*named, outer, seen);
    });
}

auto alias_decider::complete_in(const ir_declaration& scope, const ir_declaration& type) -> bool {
    for (const auto* at = &scope; at != &type;) {
        const auto* parent = index_.parent(*at);
        if (parent == nullptr) return false;
        auto found = after_.find(parent);
        if (found == after_.end()) {
            found = after_.emplace(parent, nested_types_after(*parent, context_, nullptr)).first;
        }
        if (std::ranges::find(found->second, at) != found->second.end()) return false;
        at = parent;
    }
    return true;
}

auto alias_decider::in_size_operand(const ir_declaration& member,
                                    const declaration_binding& binding) const -> bool {
    if (!member.alias.begin()) return false;
    const auto value = member.alias;
    const auto& tokens = value.tree().tokens;
    const auto at = binding.name->span.begin;
    for (std::size_t index = 2; index + 1 < tokens.size(); ++index) {
        const auto position = value.position_of(index);
        if (!position || position->line != at.line || position->column != at.column) continue;
        auto end = index + 1;
        while (end + 1 < tokens.size() && tokens[end].text == "::") end += 2;
        return tokens[index - 1].text == "(" && end < tokens.size() && tokens[end].text == ")" &&
            (tokens[index - 2].text == "sizeof" || tokens[index - 2].text == "alignof");
    }
    return false;
}

auto alias_decider::reaches(const ir_declaration& constant, const ir_declaration& nested)
    -> nested_call<bool> {
    const auto key = std::pair{&constant, &nested};
    if (const auto found = reached_.find(key); found != reached_.end()) co_return found->second;
    reached_.emplace(key, false);
    auto result = false;
    for (const auto& binding : bindings_.of(constant.symbol)) {
        const auto* target = bound_declaration(binding, context_);
        if (target == nullptr) continue;
        if (index_.within(*target, nested)) {
            result = true;
            break;
        }
        if (target->kind != declaration_kind::object || target->alias.empty()) continue;
        const auto named = co_await reaches(*target, nested);
        if (named) {
            result = true;
            break;
        }
    }
    reached_[key] = result;
    co_return result;
}

auto alias_decider::decide(const ir_declaration& member) -> nested_call<bool> {
    if (member.kind != declaration_kind::object || member.alias.empty()) co_return false;
    if (const auto found = decided_.find(&member); found != decided_.end()) {
        co_return found->second.value_or(false);
    }
    const auto* type = index_.parent(member);
    if (type == nullptr || !is_nested_type(*type)) co_return false;
    // The outermost type, which is incomplete in it, as are the types in it.
    const auto* outer = type;
    for (const auto* at = index_.parent(*type); at != nullptr && is_nested_type(*at);
         at = index_.parent(*at)) {
        outer = at;
    }
    for (const auto& binding : bindings_.of(member.symbol)) {
        if (binding.piece != binding_piece::type) continue;
        const auto* target = bound_declaration(binding, context_);
        auto seen = std::set<const ir_declaration*>{};
        if (target != nullptr && names_type_in(*target, *outer, seen)) {
            decided_[&member] = true;
            co_return true;
        }
    }
    decided_.emplace(&member, std::nullopt);
    auto result = false;
    // The name that a qualifier qualifies, which precedes it.
    const declaration_binding* named = nullptr;
    for (const auto& binding : bindings_.of(member.symbol)) {
        if (result) break;
        if (binding.piece != binding_piece::value) continue;
        const auto qualifier = binding.name->use == name_use::qualifier;
        if (!qualifier) named = &binding;
        const auto* target = bound_declaration(binding, context_);
        if (target == nullptr) continue;
        if (qualifier) {
            // A qualifier of a constant or a type is decided by what it qualifies.
            const auto& span = binding.name->span;
            const auto* qualified = named != nullptr ? bound_declaration(*named, context_) : nullptr;
            if (qualified != nullptr &&
                ((qualified->kind == declaration_kind::object && !qualified->alias.empty()) ||
                 is_nested_type(*qualified)) &&
                std::pair{named->name->span.begin.line, named->name->span.begin.column} <=
                    std::pair{span.begin.line, span.begin.column} &&
                std::pair{span.end.line, span.end.column} <=
                    std::pair{named->name->span.end.line, named->name->span.end.column}) {
                continue;
            }
            result = target->kind == declaration_kind::type && index_.within(*target, *outer);
            continue;
        }
        if (target->kind == declaration_kind::type && !target->alias.empty()) {
            auto seen = std::set<const ir_declaration*>{};
            result = names_type_in(*target, *outer, seen);
            continue;
        }
        if (!index_.within(*target, *outer)) continue;
        if (target->kind == declaration_kind::function) {
            result = true;
            continue;
        }
        if (target->kind == declaration_kind::type) {
            result = target == type || !complete_in(*target, *type) ||
                !in_size_operand(member, binding);
            continue;
        }
        if (target->kind != declaration_kind::object || target->alias.empty()) continue;
        const auto* owner = index_.parent(*target);
        if (owner == type) {
            result = co_await decide(*target);
        }
        else if (index_.within(*owner, *type)) {
            result = !complete_in(*owner, *type);
            if (!result) result = co_await decide(*target);
        }
        else if (index_.within(*type, *owner)) {
            // A constant of an enclosing type, defined in it before the type
            // that encloses `member` there, unless it names that type.
            const auto* nested = type;
            while (index_.parent(*nested) != owner) nested = index_.parent(*nested);
            result = co_await decide(*target);
            if (!result && complete_in(*nested, *owner)) result = co_await reaches(*target, *nested);
        }
        else {
            result = true;
        }
    }
    decided_[&member] = result;
    co_return result;
}

}

program_aliases::program_aliases(const ir_program& program, lowering_context& context) {
    if (context.bindings != nullptr && context.declarations != nullptr) {
        auto decider = alias_decider{decided_, context};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            run_nested(decider.decide(value));
        });
    }
    context.alias_decisions = &decided_;
}

auto is_alias_defined_out_of_line(const ir_declaration& member, const lowering_context* context)
    -> bool {
    if (member.type.is_wildcard()) return false;
    const auto& lowering = context_or_default(context);
    if (const auto* decisions = lowering.alias_decisions) {
        if (const auto found = decisions->find(&member); found != decisions->end()) {
            return found->second.value_or(false);
        }
    }
    if (lowering.bindings == nullptr || lowering.declarations == nullptr) return false;
    auto decided = alias_decisions{};
    return run_nested(alias_decider{decided, lowering}.decide(member));
}

namespace {

// The first components of the names in `type` not qualified by `::`, which
// `qualify_name` replaces.
auto add_first_components(const type_id& type, std::set<std::string, std::less<>>& names)
    -> void {
    for (const auto& component : type.components) {
        for (const auto& argument : component.arguments) add_first_components(argument, names);
    }
    if (type.kind == type_kind::name && !type.is_global && !type.components.empty()) {
        names.insert(type.components.front().identifier);
    }
    for (const auto& child : type.children) add_first_components(child, names);
}

// Calls `use(owner, binding, target, named)` for each binding in the
// declaration of `member`, a member of `type`, and of the declarations
// nested in it (a nested type's members, at any depth), an alias's value
// included: `owner` has it, `target` is the declaration it names and
// `named` the member of `type` that is or holds `target`, null if none.
// The member of `type` that is or holds `value`; null if none.
auto member_of(const ir_declaration& type, const ir_declaration* value, const declaration_index& index)
    -> const ir_declaration* {
    for (; value != nullptr; value = index.parent(*value)) {
        if (index.parent(*value) == &type) return value;
    }
    return nullptr;
}

auto for_each_member_binding(const ir_declaration& type, const ir_declaration& member,
                             const lowering_context& context, const auto& use) -> void {
    if (context.bindings == nullptr || context.declarations == nullptr) return;
    const auto declares = [](const ir_declaration& owner, const declaration_binding& binding) {
        const auto value = binding.piece == binding_piece::value && !owner.alias.empty();
        switch (owner.kind) {
        case declaration_kind::function:
            return binding.piece == binding_piece::template_head ||
                binding.piece == binding_piece::signature;
        case declaration_kind::object:
            return binding.piece == binding_piece::type || value;
        case declaration_kind::type:
            return binding.piece == binding_piece::template_head || value;
        default:
            return false;
        }
    };
    const auto visit = [&](const auto& self, const ir_declaration& owner) -> void {
        for (const auto& binding : context.bindings->of(owner.symbol)) {
            if (!declares(owner, binding)) continue;
            const auto* target = bound_declaration(binding, context);
            use(owner, binding, target, member_of(type, target, *context.declarations));
        }
        if (owner.kind != declaration_kind::type || !owner.alias.empty()) return;
        for (const auto& inner : owner.members) self(self, inner);
    };
    visit(visit, member);
}

// The members of `type` that the in-class declaration of its member
// `member` needs before it, by the bindings of its declaration and of the
// declarations in it (a nested type's members, at any depth): each in-class
// type alias or `==` constant it names, each nested type whose template head
// names a nested type, and, for a constant, each member function its value
// names (the constructors generated under the type's name when it names the
// type); then each nested type it needs complete or that its template head
// or a constant's value names, also through the types the type aliases it so
// names hold. Each group is in order of name, then of declaration.
auto class_member_needs(const ir_declaration& type, const ir_declaration& member,
                        const lowering_context& context) -> std::vector<const ir_declaration*> {
    auto needs = std::vector<const ir_declaration*>{};
    auto complete_needs = std::vector<const ir_declaration*>{};
    const auto is_constant = [](const ir_declaration& value) {
        return value.kind == declaration_kind::object && !value.alias.empty();
    };
    const auto is_type_alias = [](const ir_declaration& value) {
        return value.kind == declaration_kind::type && !value.alias.empty();
    };
    const auto is_class_alias = [&](const ir_declaration& value) {
        return (is_constant(value) || is_type_alias(value)) &&
            !is_alias_defined_out_of_line(value, &context);
    };
    // Whether the template head of `nested` names another nested type.
    const auto head_names_nested = [&](const ir_declaration& nested) {
        return std::ranges::any_of(context.bindings->of(nested.symbol), [&](const auto& binding) {
            const auto* named =
                member_of(type, bound_declaration(binding, context), *context.declarations);
            return binding.piece == binding_piece::template_head && named != nullptr &&
                named != &nested && is_nested_type(*named);
        });
    };
    const auto add_nested = [&](const ir_declaration* value) {
        if (value != nullptr && value != &member && is_nested_type(*value)) {
            complete_needs.push_back(value);
        }
    };
    // Whether `at` is in a template parameter's default of `member`.
    const auto in_default = [&](source_position at) {
        const auto within = [&](const source_span& span) {
            return std::pair{span.begin.line, span.begin.column} <= std::pair{at.line, at.column} &&
                std::pair{at.line, at.column} < std::pair{span.end.line, span.end.column};
        };
        return std::ranges::none_of(member.template_parameters, [&](const template_parameter& value) {
            return within(value.type.span) || within(value.constraint.span);
        });
    };
    // Whether a named return of `member`, held by its result struct, holds
    // `binding`; a qualified name, through its qualifier.
    const auto in_named_return = [&](const declaration_binding& binding) {
        const auto at = binding.name->span.begin;
        if (member.kind != declaration_kind::function || member.named_returns.size() < 2 ||
            (binding.name->use != name_use::qualifier &&
             binding.name->name.find("::") != std::string::npos)) {
            return false;
        }
        return std::ranges::any_of(member.named_returns, [&](const auto& named) {
            const auto& span = named.value.type.span;
            return std::pair{span.begin.line, span.begin.column} <= std::pair{at.line, at.column} &&
                std::pair{at.line, at.column} < std::pair{span.end.line, span.end.column};
        });
    };
    for_each_member_binding(type, member, context,
        [&](const ir_declaration& owner, const declaration_binding& binding,
            const ir_declaration*, const ir_declaration* named) {
            const auto& name = binding.name->name;
            if (&owner == &member && is_constant(member) &&
                std::string_view{name}.substr(0, name.find("::")) == type.name) {
                for (const auto& function : type.members) {
                    if (function.kind == declaration_kind::function && function.name == type.name) {
                        needs.push_back(&function);
                    }
                }
            }
            if (named == nullptr || named == &member) return;
            const auto complete = (&owner == &member &&
                                   ((binding.piece == binding_piece::template_head &&
                                     (member.kind == declaration_kind::type ||
                                      in_default(binding.name->span.begin))) ||
                                    is_constant(member) || in_named_return(binding))) ||
                (&owner != &member && is_class_alias(owner) && is_constant(owner) &&
                 binding.piece == binding_piece::value) ||
                // An alias's value defined out of line needs nothing complete
                // in the class.
                (binding.need != binding_need::declared && owner.kind != declaration_kind::function &&
                 (binding.piece != binding_piece::value || &owner == &member ||
                  !is_alias_defined_out_of_line(owner, &context)));
            if (is_class_alias(*named)) needs.push_back(named);
            if (is_nested_type(*named) && head_names_nested(*named)) needs.push_back(named);
            if (is_nested_type(*named) && complete) add_nested(named);
            if (is_type_alias(*named) && complete) {
                auto held = std::vector<const ir_declaration*>{};
                auto seen = std::set<const ir_declaration*>{};
                add_alias_held(*named, context, held, seen);
                for (const auto* inner : held) add_nested(member_of(type, inner, *context.declarations));
            }
            if (named->kind == declaration_kind::function && &owner == &member && is_constant(member)) {
                needs.push_back(named);
            }
            // A declaration, or a nested type's, that names a member function,
            // with its overloads, or, other than a data member's, a data
            // member follows it.
            if (named->kind == declaration_kind::function ||
                (is_data_member(*named) && !is_data_member(member))) {
                for (const auto& other : type.members) {
                    if (other.kind == named->kind && other.name == named->name && &other != &member) {
                        needs.push_back(&other);
                    }
                }
            }
        });
    const auto by_name = [](const ir_declaration* left, const ir_declaration* right) {
        return std::pair{std::string_view{left->name}, left} < std::pair{std::string_view{right->name}, right};
    };
    std::ranges::sort(needs, by_name);
    std::ranges::sort(complete_needs, by_name);
    needs.insert(needs.end(), complete_needs.begin(), complete_needs.end());
    return needs;
}

// The members of `type` in order, but each alias defined out of line after
// the members its bindings name (by type and value) that are nested types or
// aliases defined out of line, whose own aliases it may use; a nested type
// follows those its aliases name.
auto out_of_line_order(const ir_declaration& type, const lowering_context* context)
    -> std::vector<const ir_declaration*> {
    const auto& lowering = context_or_default(context);
    auto ordered = std::set<const ir_declaration*>{};
    for (const auto& member : type.members) {
        if (is_nested_type(member) || is_alias_defined_out_of_line(member, context)) {
            ordered.insert(&member);
        }
    }
    auto result = std::vector<const ir_declaration*>{};
    auto placed = std::set<const ir_declaration*>{};
    const auto needs_of = [&](const ir_declaration* member) {
        auto needs = std::vector<const ir_declaration*>{};
        if (lowering.bindings == nullptr || lowering.declarations == nullptr) {
            return std::optional{std::move(needs)};
        }
        const auto& index = *lowering.declarations;
        const auto add_named = [&](const ir_declaration& alias) {
            for (const auto& binding : lowering.bindings->of(alias.symbol)) {
                if (binding.piece != binding_piece::type && binding.piece != binding_piece::value) {
                    continue;
                }
                // The member of `type` that holds what it names.
                for (const auto* at = bound_declaration(binding, lowering); at != nullptr;
                     at = index.parent(*at)) {
                    const auto* parent = index.parent(*at);
                    if (parent != &type) continue;
                    if (ordered.contains(at)) needs.push_back(at);
                    break;
                }
            }
        };
        const auto add_nested = [&](const auto& inner, const ir_declaration& nested) -> void {
            for (const auto& value : nested.members) {
                if (is_nested_type(value)) inner(inner, value);
                else if (is_alias_defined_out_of_line(value, context)) add_named(value);
            }
        };
        if (is_nested_type(*member)) add_nested(add_nested, *member);
        else if (ordered.contains(member)) add_named(*member);
        return std::optional{std::move(needs)};
    };
    for (const auto& member : type.members) {
        visit_needs_first(&member,
            [&](const ir_declaration* value) { return placed.insert(value).second; }, needs_of,
            [&](const ir_declaration* value) { result.push_back(value); });
    }
    return result;
}

}

auto render_nested_types_defined_after(const ir_declaration& type, lowering_options options,
                                       member_mode mode, line_text& result,
                                       std::string heads, std::string qualifier)
    -> void {
    heads += render_template_prefix(type, options.context, options.scopes, false,
                                    options.enclosing_types) +
        render_constraint(type, options.context, options.scopes);
    qualifier += render_name(type.name) + render_template_arguments(type) + "::";
    const auto enclosing = enclosing_type{&type, options.enclosing_types};
    options.enclosing_types = &enclosing;
    const auto* late = options.nested_types_defined_late;
    for (const auto* member : nested_types_defined_after(type, options.context, late)) {
        if (late != nullptr && late->contains(member)) continue;
        result += "\n";
        result.begin_line(member->span.begin.line);
        result += heads;
        result.append(render_declaration(*member, options, mode, qualifier));
    }
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::type && member.alias.empty() &&
            (late == nullptr || !late->contains(&member))) {
            render_nested_types_defined_after(member, options, mode, result, heads, qualifier);
        }
    }
}

auto render_nested_type_defined_late(const ir_declaration& type, const ir_declaration& member,
                                     lowering_options options) -> line_text {
    const auto heads = render_template_prefix(type, options.context, options.scopes, false) +
        render_constraint(type, options.context, options.scopes);
    const auto qualifier = render_name(type.name) + render_template_arguments(type) + "::";
    const auto enclosing = enclosing_type{&type, options.enclosing_types};
    options.enclosing_types = &enclosing;
    auto result = line_text{heads};
    result.append(render_declaration(member, options, member_mode::declaration, qualifier));
    render_nested_types_defined_after(member, options, member_mode::declaration, result, heads,
                                      qualifier);
    return result;
}

auto render_named_return_structs_defined_after(const ir_declaration& type,
                                               const lowering_options& options, line_text& result,
                                               std::string heads, std::string qualifier,
                                               const enclosing_type* outer) -> void {
    heads += render_template_prefix(type, options.context, options.scopes, false, outer) +
        render_constraint(type, options.context, options.scopes);
    qualifier += render_name(type.name) + render_template_arguments(type) + "::";
    const auto enclosing = enclosing_type{&type, outer};
    for (const auto& member : type.members) {
        if (is_named_return_struct_defined_after(member, &enclosing, options.context)) {
            result += "\n";
            result.begin_line(member.span.begin.line);
            auto text = render_named_return_struct(member, options.context, false, qualifier, {},
                                                   &enclosing);
            text.pop_back();
            result += heads + text;
        }
        else if (member.kind == declaration_kind::type && member.alias.empty()) {
            render_named_return_structs_defined_after(member, options, result, heads, qualifier,
                                                      &enclosing);
        }
    }
}

namespace {

// `type` with each bare `name`, which in a class template names its own
// specialization, as `specialization`.
auto with_template_arguments(type_id type, std::string_view name, const type_id& specialization)
    -> type_id {
    if (type.kind == type_kind::name && type.components.size() == 1 && !type.is_global &&
        type.components.front().identifier == name && !type.components.front().has_arguments) {
        return specialization;
    }
    for (auto& child : type.children) child = with_template_arguments(child, name, specialization);
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) {
            argument = with_template_arguments(argument, name, specialization);
        }
    }
    return type;
}

// In `definition` mode, `qualifier` names the member's type, as in `X::`.
auto render_declaration_without_postfix(const ir_declaration& declaration,
                                        lowering_options expression_options,
                                        member_mode mode = member_mode::inline_body,
                                        std::string_view qualifier = {}) -> line_text {
    if (!declaration.cpp1_text.empty()) return declaration.cpp1_text;
    const auto* scopes = expression_options.scopes;
    auto provided = lowering_context{};
    if (!declaration.this_object.empty()) {
        provided = context_or_default(expression_options.context);
        provided.this_object = declaration.this_object;
        expression_options.context = &provided;
    }
    const auto* context = expression_options.context;
    const auto lambda_head = std::exchange(expression_options.lambda_head, {});
    if (declaration.kind == declaration_kind::function && mode != member_mode::inline_body &&
        !is_defined_out_of_line(declaration, expression_options)) {
        mode = member_mode::inline_body;
    }
    const auto inline_prefix = std::string{
        std::exchange(expression_options.inline_definitions, false) &&
        is_inline_in_header(declaration, mode, lambda_head) ? "inline " : ""};
    if (expression_options.scopes != nullptr) {
        expression_options = options_at(expression_options,
                                        expression_options.scopes->inside(declaration.symbol));
    }
    // A function expression is a Cpp1 lambda, constexpr whenever it can be,
    // so a constant evaluation may also check its contracts.
    if (declaration.kind == declaration_kind::function) {
        expression_options.constant_evaluable = declaration.is_constexpr || !lambda_head.empty();
    }
    // Members of a type are declared or defined in its mode.
    const auto members_mode = mode == member_mode::declaration ? mode : member_mode::inline_body;
    if (expression_options.plan != nullptr) {
        expression_options.that_last_uses =
            expression_options.plan->that_last_uses_in(declaration.symbol);
    }
    switch (declaration.special_member) {
    case ir_declaration::special_member_kind::default_constructor:
        if (mode == member_mode::definition) {
            return inline_prefix + std::string{qualifier} +
                render_name(declaration.special_member_owner) + "() {}";
        }
        return render_name(declaration.special_member_owner) +
            (mode == member_mode::declaration ? "();" : "() {}");
    case ir_declaration::special_member_kind::defaulted_default_constructor:
        // Bases set to `()` are initialized by `= default`, which keeps the
        // constructor constexpr where it can be.
        if (std::any_of(declaration.member_initializers.begin(),
                        declaration.member_initializers.end(), [](const auto& initializer) {
                            return !initializer.is_base || !initializer.type.empty() ||
                                !is_empty_initializer(initializer.value);
                        })) {
            auto result = line_text{render_name(declaration.special_member_owner) + "() "};
            auto anchor = line_anchor{&result, {declaration.span.begin.line},
                                      declaration.span.begin, declaration.is_generated};
            append_pieces(anchor, result,
                          render_member_initializers(declaration, expression_options).pieces, "    ");
            result += " { }";
            return result;
        }
        return render_name(declaration.special_member_owner) + "() = default;";
    case ir_declaration::special_member_kind::copy_constructor:
    case ir_declaration::special_member_kind::move_constructor:
    case ir_declaration::special_member_kind::copy_assignment:
    case ir_declaration::special_member_kind::move_assignment:
        if (is_defaulted_value_set(declaration)) {
            return render_function_signature(declaration, false, context) + " = default;";
        }
        break;
    case ir_declaration::special_member_kind::user_default_constructor:
    case ir_declaration::special_member_kind::converting_constructor:
    case ir_declaration::special_member_kind::converting_assignment:
        break;
    case ir_declaration::special_member_kind::destructor: {
        auto result = inline_prefix + (declaration.is_constexpr ? "constexpr " : "") +
            render_function_signature(declaration, false,
                context, mode == member_mode::definition ? qualifier : std::string_view{});
        if (mode == member_mode::declaration) {
            return result + (is_pure_virtual_destructor(declaration) ? " = 0;" : ";");
        }
        if (!declaration.cpp1_body.empty()) return result + " " + declaration.cpp1_body;
        const auto contracts = !declaration.contracts.empty();
        if (!declaration.function_statements && !contracts) {
            if (declaration.body.empty()) return result + " { }";
        }
        auto body = line_text{result + (contracts || declaration.function_statements
                                             ? " {\n" : " { ")};
        auto anchor = line_anchor{&body, {declaration.span.begin.line}, declaration.span.begin, declaration.is_generated};
        body += postcondition_guard(declaration);
        add_function_contracts(declaration, false, anchor, body, expression_options);
        add_function_contracts(declaration, true, anchor, body, expression_options);
        if (declaration.function_statements) {
            auto statement_options = expression_options;
            statement_options.anchor = &anchor;
            render_statements(declaration.function_statements->statements, body, 1,
                              statement_options);
        }
        else if (!declaration.body.empty()) {
            auto body_options = expression_options;
            if (body_options.plan != nullptr) {
                body_options.last_uses = body_options.plan->last_uses_in(
                    {declaration.symbol, text_key::part::body});
            }
            const auto expression = render_cpp1_expression(declaration.body, body_options);
            body += contracts ? "    " + expression + ";\n" : expression + "; ";
        }
        body += "}";
        return body;
    }
    case ir_declaration::special_member_kind::deleted_copy_constructor:
        return render_name(declaration.special_member_owner) + "(" +
            render_name(declaration.special_member_owner) +
            " const&) = delete;";
    case ir_declaration::special_member_kind::deleted_copy_assignment:
        return "auto operator=(" + render_name(declaration.special_member_owner) +
            " const&) -> void = delete;";
    case ir_declaration::special_member_kind::none:
        break;
    }
    auto expression_options_with_out = expression_options;
    expression_options_with_out.errors_skip_postconditions =
        !declaration.error_type.empty() && has_postconditions(declaration);
    for (const auto& parameter : declaration.parameters) {
        if (parameter.passing == passing_style::out && !is_this_parameter(parameter)) {
            expression_options_with_out.wrapped_parameters.push_back({parameter.name,
                parameter.type.is_wildcard() ? std::string{}
                                             : render_cpp1_type(parameter.type, context),
                true,
                expression_options.scopes == nullptr ? nullptr
                    : expression_options.scopes->parameter_of(declaration.symbol, parameter.name)});
        }
    }
    if (declaration.kind == declaration_kind::using_declaration) {
        // A nested type of a dependent base, `using B<T>::Inner;`, is a
        // `typename`, and a nested type template, which Cpp1 cannot name this
        // way, an alias template of it. A pack `using Ts::f...;` expands.
        const auto expansion = declaration.using_pack ? std::string{"..."} : std::string{};
        if (const auto* scopes = expression_options.scopes;
            scopes != nullptr && declaration.scope == declaration_scope::type_scope &&
            parse_dependent_type(declaration.using_name, scopes, expression_options.point)
                .is_dependent) {
            const auto* found = scopes->lookup(declaration.using_name, expression_options.point);
            if (found != nullptr) found = scopes->resolve(*found);
            if (found != nullptr && found->kind == scope_model::entry_kind::type &&
                !found->is_template) {
                return "using typename " + render_qualified_name(declaration.using_name) +
                    expansion + ";";
            }
            if (found != nullptr && found->kind == scope_model::entry_kind::type &&
                !declaration.using_pack && !scopes->has_value_template_parameter(*found)) {
                const auto separator = declaration.using_name.rfind("::");
                const auto arguments = std::string{generated_name_prefix} + "arguments";
                return "template<typename... " + arguments + "> using " +
                    render_name(declaration.using_name.substr(separator + 2)) + " = typename " +
                    render_qualified_name(declaration.using_name.substr(0, separator)) +
                    "::template " + render_name(declaration.using_name.substr(separator + 2)) +
                    "<" + arguments + "...>;";
            }
        }
        auto result = render_using(declaration.using_name);
        result.insert(result.size() - 1, expansion);
        // `using B::operator=;` in a type inherits B's constructors too, `using B::B;`.
        if (constexpr auto assignment = std::string_view{"::operator="};
            declaration.scope == declaration_scope::type_scope &&
            declaration.using_name.ends_with(assignment)) {
            const auto base = std::string_view{declaration.using_name}.substr(
                0, declaration.using_name.size() - assignment.size());
            auto end = base.size();
            for (auto depth = 0; end > 0 && (depth > 0 || base[end - 1] == '>'); --end) {
                if (base[end - 1] == '>') ++depth;
                else if (base[end - 1] == '<') --depth;
            }
            const auto separator = base.rfind("::", end);
            const auto start = separator == std::string_view::npos ? 0 : separator + 2;
            result += " using " + render_qualified_name(base) + "::" +
                render_name(base.substr(start, end - start)) + expansion + ";";
        }
        return result;
    }
    if (!declaration.alias.empty()) {
        if (declaration.kind == declaration_kind::namespace_node) {
            return "namespace " + declared_name(declaration) + " = " +
                render_qualified_name(declaration.alias.source()) + ";";
        }
        if (declaration.kind == declaration_kind::type) {
            // An alias has no scope of its own, so its template parameters are passed.
            auto parameters = std::vector<std::string>{};
            for (const auto& parameter : declaration.template_parameters) {
                parameters.push_back(parameter.name);
            }
            return render_template_prefix(declaration, context, scopes) +
                render_constraint(declaration, context, scopes) +
                "using " + declared_name(declaration) + " = " +
                render_cpp1_type(with_declared_types(
                    parse_dependent_type(declaration.alias.source(), expression_options.scopes,
                                         expression_options.point, std::move(parameters),
                                         alias_type_options(expression_options),
                                         alias_span(declaration)),
                    expression_options), context) +
                ";";
        }
    }
    switch (declaration.kind) {
    case declaration_kind::function: {
        // Members are defined where they are declared.
        const auto is_member = declaration.scope == declaration_scope::type_scope;
        // Members and lambdas have no separate first declaration to carry defaults.
        const auto with_defaults = (is_member && mode != member_mode::definition) ||
            is_function_expression_name(declaration.name) || expression_options.first_declaration;
        const auto definition_qualifier =
            mode == member_mode::definition ? qualifier : std::string_view{};
        // An operator without a `this` parameter is a friend defined in its type;
        // another member function without one is static.
        const auto is_friend = is_member && is_friend_operator(declaration);
        const auto is_static = mode != member_mode::definition && !is_friend &&
            (declaration.is_static_function ||
             (is_member && receiver(declaration) == nullptr &&
              declaration.special_member == ir_declaration::special_member_kind::none));
        auto result = !lambda_head.empty() ? lambda_head
            : render_template_prefix(declaration, context, scopes, with_defaults,
                                     mode == member_mode::definition
                                         ? expression_options.enclosing_types : nullptr) +
                nodiscard_prefix(declaration, context) +
                inline_prefix + (is_static ? "static " : "") + (is_friend ? "friend " : "") +
                (declaration.is_constexpr ? "constexpr " : "") +
                render_function_signature(declaration, with_defaults, context, definition_qualifier,
                                          scopes);
        if (lambda_head.empty()) result += render_function_constraint(declaration, context, scopes);
        result += " ";
        if (declaration.scope == declaration_scope::type_scope && mode != member_mode::definition) {
            result = render_named_return_struct(declaration, context,
                                                is_named_return_struct_defined_after(
                declaration, expression_options.enclosing_types, context)) + result;
        }
        if (mode == member_mode::declaration) {
            result.back() = ';';
            return result;
        }
        // A constructor checks its preconditions before its member initializers
        // evaluate anything, or, when one names the object, after the bases;
        // an assignment checks them before it assigns the members.
        const auto initialization = render_member_initializers(declaration,
            expression_options_with_out,
            is_constructor(declaration)
                ? precondition_expression(declaration, expression_options_with_out)
                : line_pieces{},
            is_constructor(declaration) && expression_options_with_out.scopes != nullptr &&
                precondition_names_object(declaration, *expression_options_with_out.scopes,
                                          expression_options_with_out.point));
        const auto member_initializers = joined_text(initialization.pieces);
        const auto checks_before_assignments = !declaration.that_assignments.empty();
        // Each on the line of the statement it replaces or the initializer it
        // copies, as `copied_lines` places it; the first on the declaration's.
        auto that_assignment_lines = line_pieces{};
        const auto sources = initializer_sources{declaration};
        auto lines = copied_lines{declaration.span.begin.line};
        for (const auto& assignment : declaration.that_assignments) {
            const auto* source = sources.find(assignment);
            const auto text = initializer_value(assignment, grammar_of(expression_options_with_out.lowering().experiments), source);
            that_assignment_lines.emplace_back(
                lines.next(source != nullptr ? statement_line(declaration, source)
                               : that_assignment_lines.empty() ? declaration.span.begin.line : 0,
                           assignment.line),
                "");
            auto& that_assignments = that_assignment_lines.back().second;
            const auto uses = initializer_last_uses(source, expression_options);
            auto options = expression_options;
            if (source != nullptr) options.last_uses = &uses;
            // A member that a parameter's name hides is set through `this`, as
            // the constructor's member initializer sets it.
            const auto hidden = !assignment.is_base &&
                std::ranges::any_of(declaration.parameters, [&](const parameter& value) {
                    return value.name == assignment.member;
                });
            const auto target = (hidden ? "this->" : "") + render_name(assignment.member);
            // A list `()` or `(a, b)` sets a member or base as a constructor's
            // `m{a, b}` does, as `M{a, b}`, which may call an explicit
            // constructor; an `M` that is no fundamental type is set as
            // `cpp2::impl::assigned_type<M>{a, b}`, so one without a move
            // assignment, as a `std::atomic`, is set to its `value_type{a, b}`.
            const auto is_list = is_list_initializer(text);
            if (is_list && !assignment.is_base && !assignment.type.empty()) {
                auto member_options = expression_options_with_out;
                if (source != nullptr) member_options.last_uses = &uses;
                const auto& type = assignment.type;
                that_assignments += target + " = " +
                    (type.kind == type_kind::fundamental
                         ? value_initialized_type(type, context)
                         : "cpp2::impl::assigned_type<" + render_cpp1_type(type, context) + ">") +
                    render_object_initializer(text, member_options) + "; ";
                continue;
            }
            const auto copies_that =
                assignment.value == "that." + render_name(assignment.member) ||
                assignment.value == "cpp2::move(that)." + render_name(assignment.member);
            const auto assigns_braced = !assignment.is_base && !assignment.type.empty() &&
                !copies_that && assignment.type.kind != type_kind::fundamental &&
                (source == nullptr || is_braced_initializer(text));
            // A leading `out` parameter assignment, or member assignment `m = x;`
            // other than from a grouped `(x)`, is rendered as in the body.
            if (source != nullptr && !assignment.is_base && !assigns_braced && !hidden) {
                that_assignments +=
                    render_statement_text(*source, expression_options_with_out) + "; ";
                continue;
            }
            // A member set from one value, `(x)` by a leading statement or `x`
            // or `(x)` by its default initializer, as a constructor initializes it, is
            // set as `m = x` when it is assignable from `x`, else as `m = M{x}`;
            // a fundamental `m` is assignable.
            if (assigns_braced) {
                if (source != nullptr) {
                    options = expression_options_with_out;
                    options.last_uses = &uses;
                }
                // A grouped list `((a, b))` is one braced element, `m = M{{a, b}}`.
                if (const auto one = render_initializer(text, options); !one.single) {
                    that_assignments += target + " = " +
                        value_initialized_type(assignment.type, context) + one.text + "; ";
                    continue;
                }
                const auto braced = render_object_initializer(text, options);
                that_assignments += "cpp2::impl::assign_braced(" + target +
                    ", " + braced.substr(1, braced.size() - 2) + "); ";
                continue;
            }
            if (source != nullptr && hidden) {
                options = expression_options_with_out;
                options.last_uses = &uses;
            }
            // A base set from one value, as a member by `assign_braced`, is
            // assigned it when it is assignable from it, else `B{x}`.
            const auto one = assignment.is_base && !is_list &&
                    (source == nullptr || is_braced_initializer(text))
                ? render_initializer(text, options) : rendered_initializer{};
            const auto value = assignment.is_base && is_that_value(assignment.value)
                ? render_base_from_that(assignment, options)
                : !assignment.is_base || (!is_list && one.text.empty())
                ? render_cpp1_expression(text, options)
                : is_list ? render_base_type(assignment, options) +
                    render_object_initializer(text, options)
                : one.single ? "cpp2::impl::assign_operand<" +
                    render_base_type(assignment, options) + ">(" + one.text + ")"
                : render_base_type(assignment, options) + one.text;
            const auto call = render_base_type(assignment, options) + "::operator=(" + value + ")";
            // A pack of bases is assigned by a fold, `(Ts::operator=(ts), ...)`.
            that_assignments += is_base_pack(assignment) ? "(" + call + ", ...); "
                : assignment.is_base ? call + "; "
                : target + " = " + value + "; ";
        }
        lines.end(that_assignment_lines);
        const auto that_assignments = joined_text(that_assignment_lines);
        expression_options_with_out.forwarding_return =
            declaration.deduction == return_deduction::by_forwarding ||
            declaration.deduction == return_deduction::by_forwarding_ref ||
            declaration.deduction == return_deduction::by_forwarding_typed;
        expression_options_with_out.reference_return =
            declaration.deduction == return_deduction::by_forwarding_ref ||
            declaration.deduction == return_deduction::by_forwarding_typed;
        // A reference return binds what `(x)` groups, rather than initializing a `T`.
        expression_options_with_out.braced_return_list =
            has_typed_return(declaration) && !expression_options_with_out.reference_return;
        if (expression_options_with_out.braced_return_list &&
            return_form_of(declaration) == return_form::declared) {
            // Copies of the declared type, which returns may name.
            const auto discarded = lowering_detail::discarded_tags{};
            expression_options_with_out.braced_return_type =
                braced_value_type(declaration.type, expression_options_with_out.scopes,
                                  expression_options_with_out.point, context);
            expression_options_with_out.grouped_return_type =
                grouped_value_type(declaration.type, expression_options_with_out.scopes,
                                   expression_options_with_out.point,
                                   context, declaration.template_parameters);
            if (!declaration.type.core().is_wildcard()) {
                expression_options_with_out.declared_return_type = &declaration.type;
            }
        }
        if (declaration.function_statements) {
            auto body = line_text{result};
            auto anchor = line_anchor{&body, {declaration.span.begin.line},
                                      declaration.span.begin, declaration.is_generated};
            append_pieces(anchor, body, initialization.pieces, "    ");
            body += " {\n";
            if (const auto prolog = function_prolog(declaration); !prolog.empty()) {
                body += "    " + prolog + "\n";
            }
            const auto& statements = declaration.function_statements->statements;
            // The guard is declared first, or under experiment `defer` after the
            // named return values and before any defer, so that its destructor
            // checks the postconditions after the defers have run, on every exit
            // path, while the named return values exist. An assignment, which has
            // no named return values, takes the captures before it assigns the members.
            const auto defers = ir_detail::has_defer(statements);
            if (!defers || checks_before_assignments) body += postcondition_guard(declaration);
            if (checks_before_assignments) {
                add_function_contracts(declaration, false, anchor, body, expression_options_with_out);
                add_function_contracts(declaration, true, anchor, body, expression_options_with_out);
                if (!that_assignments.empty()) {
                    append_pieces(anchor, body, that_assignment_lines, "    ");
                    body += "\n";
                }
            }
            // The preconditions precede the named return values, whose
            // initializers they guard, and the postconditions follow them.
            const auto add_contracts = [&](bool post) {
                add_function_contracts(declaration, post, anchor, body, expression_options_with_out);
            };
            const auto contracts = [&] {
                if (!initialization.remaining.empty()) {
                    append_pieces(anchor, body, initialization.remaining, "    ");
                    body += ";\n";
                }
                if (checks_before_assignments) return;
                if (defers) body += postcondition_guard(declaration);
                add_contracts(true);
            };
            if (!declaration.named_returns.empty()) {
                expression_options_with_out.named_return_value =
                    render_named_return_value(declaration, defers, context);
            }
            // An assignment operator's `return;` returns the assigned object.
            if (is_assignment_operator(declaration)) {
                expression_options_with_out.named_return_value = "*this";
            }
            expression_options_with_out.run_postconditions =
                has_postconditions(declaration) && !defers;
            if (defers) {
                auto names = name_list{};
                for (const auto* contract : function_contracts(declaration, true)) {
                    add_mentioned_names(contract->group.tree(), names.names);
                    add_mentioned_names(contract->condition.tree(), names.names);
                    add_mentioned_names(contract->message.tree(), names.names);
                    for (const auto& flag : contract->flags) add_mentioned_names(flag.tree(), names.names);
                }
                expression_options_with_out.deferred_names =
                    std::make_shared<const name_list>(std::move(names));
            }
            auto postconditions = declaration.initializer_statements;
            while (postconditions < statements.size() &&
                   statements[postconditions]->is<statement::declaration_form>() &&
                   statements[postconditions]->as<statement::declaration_form>().declaration &&
                   statements[postconditions]->as<statement::declaration_form>().declaration->is_named_return) {
                ++postconditions;
            }
            // The named return values, the contract checks and the statements
            // keep their lines.
            expression_options_with_out.anchor = &anchor;
            if (!initialization.checked && !checks_before_assignments) add_contracts(false);
            for (auto index = declaration.initializer_statements; index < statements.size();
                 ++index) {
                if (index == postconditions) contracts();
                render_statement(*statements[index], body, 1, expression_options_with_out);
            }
            if (postconditions >= statements.size()) contracts();
            expression_options_with_out.anchor = nullptr;
            if (is_assignment_operator(declaration)) body += "    return *this;\n";
            if (!declaration.named_returns.empty() &&
                (statements.empty() ||
                 statements.back()->kind != statement_kind::return_statement)) {
                body += "    " + std::string{expression_options_with_out.run_postconditions
                    ? "cpp2_finally_presuccess.run(); " : ""} +
                    "return " + expression_options_with_out.named_return_value + ";\n";
            }
            body += "}";
            return body;
        }
        else if (!declaration.cpp1_body.empty()) {
            auto body = declaration.cpp1_body;
            if (is_assignment_operator(declaration)) {
                body.pop_back();
                body += "return *this; }";
            }
            result += member_initializers + " " + body;
        }
        else if (!declaration.body.empty()) {
            const auto prolog = function_prolog(declaration);
            auto prefix = line_text{prolog.empty() ? std::string{} : prolog + " "};
            // The line of the signature's end.
            const auto header = result + member_initializers;
            const auto end = declaration.span.begin.line +
                static_cast<std::uint32_t>(std::count(header.begin(), header.end(), '\n'));
            if (!declaration.contracts.empty()) {
                // The prefix follows the `{ ` on that line.
                prefix = line_text{"\n" + postcondition_guard(declaration)};
                auto anchor = line_anchor{&prefix, {end}, declaration.span.begin,
                                          declaration.is_generated};
                if (!initialization.checked) {
                    add_function_contracts(declaration, false, anchor, prefix,
                                           expression_options_with_out);
                }
                add_function_contracts(declaration, true, anchor, prefix,
                                       expression_options_with_out);
                const auto begin = declaration.body.position_of(0);
                const auto line = begin ? own_line(declaration, *begin)
                    : declaration.is_generated ? declaration.span.begin.line : 0;
                if (line != 0) place_on_line(anchor, prefix, line);
                prefix += "    " + prolog + (prolog.empty() ? "" : " ");
            }
            // A body on a later line than the signature's end begins on its line.
            else if (const auto begin = declaration.body.position_of(0);
                     !declaration.is_generated && begin && begin->column < generated_column) {
                if (begin->line > end) {
                    prefix = line_text{std::string(begin->line - end, '\n') + "    " +
                                       std::string{prefix.pieces().front().text}};
                }
            }
            auto body_options = expression_options_with_out;
            if (body_options.plan != nullptr) {
                body_options.last_uses = body_options.plan->last_uses_in(
                    {declaration.symbol, text_key::part::body});
            }
            // `= _ = value;` discards the value and returns nothing.
            const auto& tokens = declaration.body.tree().tokens;
            const auto is_discard = tokens.size() > 2 && tokens[0].text == "_" &&
                tokens[1].text == "=";
            // The analyses read a discarded value as the text after `=`.
            auto discarded_options = body_options;
            discarded_options.discarded = true;
            const auto body = is_discard
                ? "static_cast<void>(" + render_cpp1_expression(
                      std::string_view{declaration.body.source()}.substr(
                          declaration.body.source().find('=') + 1),
                      discarded_options) + ")"
                : uses_expression_statement_body(declaration) ||
                        is_assignment_operator(declaration)
                ? render_cpp1_expression(declaration.body, body_options)
                : is_list_expression(declaration.body) ||
                    (body_options.braced_return_list && is_braced_initializer(declaration.body))
                ? render_returned_initializer(declaration.body, body_options, body_options)
                : render_cpp1_expression(declaration.body, body_options);
            auto output = line_text{result + member_initializers + "{ "};
            output.append(std::move(prefix));
            if (is_assignment_operator(declaration)) output += that_assignments;
            output.append(take_try_hoists(body_options));
            if (is_assignment_operator(declaration)) {
                output += body + "; return *this; }";
            }
            else if (uses_expression_statement_body(declaration)) {
                output += body + "; }";
            }
            else {
                output += value_return_check(body_options, {declaration.symbol, text_key::part::body},
                                       declaration.body, body) +
                    (has_postconditions(declaration) && !returned_name(declaration.body).empty()
                        ? "cpp2_finally_presuccess.run(); " : "") +
                    "return " + body + "; }";
            }
            return output;
        }
        else if (is_pure_virtual(declaration)) {
            result += "= 0;";
        }
        else if (is_defaulted_comparison(declaration)) {
            result += "= default;";
        }
        else {
            result += member_initializers + (is_assignment_operator(declaration)
                ? " { " + that_assignments + "return *this; }" : " { }");
        }
        return result;
    }
    case declaration_kind::namespace_node: {
        auto result = line_text{namespace_head(declaration.name) + " {"};
        for (const auto& member : declaration.members) {
            result += "\n";
            result.append(render_declaration(member, expression_options));
        }
        result += "\n}";
        return result;
    }
    case declaration_kind::concept_declaration:
        return render_template_prefix(declaration, context, scopes) +
            render_constraint(declaration, context, scopes) +
            "concept " + declared_name(declaration) + " = " +
            render_cpp1_expression(declaration.body, nonlocal_options(expression_options)) + ";";
    case declaration_kind::type: {
        const auto declared_earlier = std::exchange(expression_options.declared_earlier, false);
        const auto enclosing_scope = enclosing_type{&declaration, expression_options.enclosing_types};
        expression_options.enclosing_types = &enclosing_scope;
        const auto access_name = [](access_kind access, bool data_member) -> std::string_view {
            switch (access) {
            case access_kind::public_access: return "public";
            case access_kind::protected_access: return "protected";
            case access_kind::private_access: return "private";
            case access_kind::default_access: return data_member ? "private" : "public";
            }
            return data_member ? "private" : "public";
        };
        auto fields = line_text{};
        auto bases = std::string{};
        auto helpers = std::string{};
        auto current_access = std::string_view{"public"};
        // Separates a member so it begins on its source line: with newlines if
        // that is still ahead, else with a `#line` if it is behind or after the
        // previous member's line. A written member on the line the output is on
        // shares it; a generated one, made by a metafunction or with the type's
        // span, begins a new line on its source line, with a `#line` back to it,
        // except that a generated data member on that line shares it. The type begins after
        // its base helpers, one per line.
        auto lines = lowering_detail::line_counter{declaration.span.begin.line +
            static_cast<std::uint32_t>(std::count_if(
                declaration.members.begin(), declaration.members.end(),
                [](const ir_declaration& member) { return !member.base_helper.empty(); }))};
        auto member_line = declaration.span.begin.line;
        const auto is_generated = [&](const ir_declaration& member) {
            return declaration.is_generated || member.is_generated ||
                (member.span.begin.line == declaration.span.begin.line &&
                 member.span.begin.column == declaration.span.begin.column);
        };
        // The line of a written member's text at `begin` that the type's head copies, or 0.
        const auto copied_line = [&](const ir_declaration& member,
                                     std::optional<source_position> begin) -> std::uint32_t {
            return begin && begin->column < generated_column && !is_generated(member)
                ? begin->line : 0;
        };
        const auto separate = [&](const ir_declaration& member, std::string_view same_line) {
            const auto line = lines.at_end(fields);
            const auto target = member.span.begin.line;
            const auto previous = std::exchange(member_line, std::max(member_line, target));
            const auto generated = is_generated(member);
            if (target > line) {
                fields += std::string(target - line, '\n');
            }
            else if (target < line || target > previous || (generated && same_line != " ")) {
                fields += "\n";
                fields.begin_line(target);
            }
            else {
                fields += target == line && !generated ? std::string_view{" "} : same_line;
            }
        };
        // The members each member's in-class declaration needs before it
        // (`class_member_needs`), each after the later ones it needs. A data
        // member needed brings the data members before it, which keep their
        // order; it is not needed while one of those is being placed.
        auto order = std::vector<const ir_declaration*>{};
        auto placed = std::set<const ir_declaration*>{};
        auto emitted = std::set<const ir_declaration*>{};
        const auto needs_of = [&](const ir_declaration* placing) {
            auto needs = std::vector<const ir_declaration*>{};
            if (context == nullptr) return std::optional{needs};
            for (const auto* need : class_member_needs(declaration, *placing, *context)) {
                if (!is_data_member(*need)) {
                    needs.push_back(need);
                    continue;
                }
                auto before = std::vector<const ir_declaration*>{};
                for (const auto& other : declaration.members) {
                    if (is_data_member(other) && !emitted.contains(&other)) {
                        if (placed.contains(&other)) {
                            before.clear();
                            break;
                        }
                        before.push_back(&other);
                    }
                    if (&other == need) break;
                }
                needs.insert(needs.end(), before.begin(), before.end());
            }
            return std::optional{needs};
        };
        for (const auto& member : declaration.members) {
            visit_needs_first(&member,
                [&](const ir_declaration* value) { return placed.insert(value).second; }, needs_of,
                [&](const ir_declaration* value) {
                    order.push_back(value);
                    emitted.insert(value);
                });
        }
        // A nested type that an earlier member's declaration names, or the
        // helper base of one of its own data members, which precedes it, is
        // declared first, with its template parameter defaults.
        const auto helper_names = [&](const ir_declaration& type) {
            return context != nullptr && std::ranges::any_of(type.members, [&](const ir_declaration& member) {
                return !member.base_helper.empty() &&
                    std::ranges::any_of(context->bindings->of(member.symbol), [&](const auto& binding) {
                        return bound_declaration(binding, *context) == &type;
                    });
            });
        };
        // The members that the declarations of the members placed so far name.
        auto earlier_names = std::set<const ir_declaration*>{};
        auto declared_first = std::set<const ir_declaration*>{};
        for (const auto* member : order) {
            if (member->kind == declaration_kind::type && member->alias.empty() &&
                (earlier_names.contains(member) || helper_names(*member))) {
                declared_first.insert(member);
                const auto member_access = access_name(member->access, false);
                if (member_access != current_access) {
                    fields += std::string{member_access} + ": ";
                    current_access = member_access;
                }
                fields += render_template_prefix(*member, context, scopes) +
                    render_constraint(*member, context, scopes) + "struct " +
                    declared_name(*member) + "; ";
            }
            if (context != nullptr) {
                for_each_member_binding(declaration, *member, *context,
                    [&](const ir_declaration&, const declaration_binding&, const ir_declaration*,
                        const ir_declaration* named) {
                        if (named != nullptr && named != member) earlier_names.insert(named);
                    });
            }
        }
        const auto defined_after =
            nested_types_defined_after(declaration, context,
                                       expression_options.nested_types_defined_late);
        const auto has_constructor = std::any_of(declaration.members.begin(),
            declaration.members.end(), [](const auto& member) { return is_constructor(member); });
        for (const auto* placed_member : order) {
            const auto& member = *placed_member;
            const auto is_defined_after = std::ranges::find(defined_after, &member) !=
                defined_after.end();
            if (is_defined_after && declared_first.contains(&member)) continue;
            if (member.kind == declaration_kind::object && member.name == "this") {
                bases += (bases.empty() ? " " : "") +
                    on_copied_line(copied_line(member, member.span.begin),
                                   (bases.empty() ? ": public " : ", public ") +
                                       render_cpp1_base_type(member.type, context));
                continue;
            }
            // A helper base compares as its member does, where the type has
            // defaulted comparisons. Each constructor of the type gives the
            // helper its member's default initializer, which may name the
            // type's members; without one, Cpp1's default constructor uses
            // the helper's own.
            if (!member.base_helper.empty()) {
                const auto compared = std::ranges::any_of(declaration.members, is_defaulted_comparison);
                const auto arguments = member.base_helper.find('<');
                const auto helper = std::string_view{member.base_helper}.substr(0, arguments);
                // Outside a template its bare name names no specialization.
                const auto type = arguments == std::string::npos ? member.type
                    : with_template_arguments(member.type, declaration.name,
                          parse_type(declaration.name + member.base_helper.substr(arguments)));
                helpers += render_template_prefix(declaration, context, scopes, false) + "struct " +
                    std::string{helper} + " { " +
                    render_cpp1_type_declaration(type, declared_name(member), context) +
                    (member.body.empty() || has_constructor ? "" : " " +
                        on_copied_line(copied_line(member, member.body.position_of(0)),
                            render_declared_initializer(member.body, type, expression_options))) +
                    (compared ? "; auto operator<=>(" + std::string{helper} +
                                    " const&) const = default; };\n"
                              : "; };\n");
                bases += (bases.empty() ? " : public " : ", public ") + member.base_helper;
            }
            const auto member_rendered = member.special_member !=
                ir_declaration::special_member_kind::none
                ? render_declaration(member, expression_options, members_mode) : line_text{};
            const auto member_access = access_name(member.access,
                member.kind == declaration_kind::object && member.alias.empty());
            // Each member begins on its line, after an access label when it changes.
            auto label = std::string{};
            if (member_access != current_access) {
                label = std::string{member_access} + ": ";
                current_access = member_access;
            }
            // Separates the member, which begins with `label`; a data member on
            // the source line of the previous one shares its line.
            const auto separator = [&] {
                separate(member, member.kind == declaration_kind::object ? " " : "\n");
                return label;
            };
            if (!member_rendered.empty()) {
                fields += separator();
                fields.append(member_rendered);
            }
            else if (member.kind == declaration_kind::function ||
                member.kind == declaration_kind::type ||
                member.kind == declaration_kind::concept_declaration ||
                member.kind == declaration_kind::namespace_node ||
                member.kind == declaration_kind::using_declaration) {
                fields += separator();
                if (is_defined_after) {
                    fields += render_template_prefix(member, context, scopes) +
                        render_constraint(member, context, scopes) +
                        "struct " + declared_name(member) + ";" +
                        render_deduction_guides(member, context, scopes);
                }
                else if (declared_first.contains(&member)) {
                    auto definition_options = expression_options;
                    definition_options.declared_earlier = true;
                    fields.append(render_declaration(member, definition_options, members_mode));
                }
                else {
                    fields.append(render_declaration(member, expression_options, members_mode));
                }
            }
            else if (!member.base_helper.empty()) {
                fields += " " + label + "using " + member.base_helper + "::" + declared_name(member) + ";";
            }
            else if (member.is_lazy) {
                fields += separator() + "static " +
                    render_lazy_declarator(member.type, declared_name(member), context) + ";";
            }
            else if (is_alias_defined_out_of_line(member, context)) {
                fields += separator() + render_template_prefix(member, context, scopes) +
                    render_constraint(member, context, scopes) + "static const " +
                    render_cpp1_type_declaration(member.type, declared_name(member), context) +
                        ";";
            }
            else if (!member.alias.empty()) {
                fields += separator() + render_template_prefix(member, context, scopes) +
                    render_constraint(member, context, scopes) + "static constexpr " +
                    (member.type.is_wildcard()
                        ? std::string{"auto "} + declared_name(member)
                        : render_cpp1_type_declaration(member.type, declared_name(member),
                                                       context)) +
                    " " + breaks_before(member, member.alias.begin()) +
                    render_declared_initializer(written_alias(member), member.type,
                        nonlocal_options(scopes == nullptr ? expression_options
                            : options_at(expression_options, scopes->inside(member.symbol)))) +
                    ";";
            }
            else {
                fields += separator();
                fields += tagged_declaration(member, [&] {
                    auto text = member.type.is_wildcard()
                        ? std::string{"auto "} + declared_name(member)
                        : render_cpp1_type_declaration(member.type, declared_name(member), context);
                    if (!member.body.empty() && !default_holds_incomplete(member, scopes,
                            expression_options.enclosing_types, expression_options.defined_ahead_of,
                            expression_options.types_defined_late)) {
                        text += " " + breaks_before(member, member.body.position_of(0)) +
                            render_member_initializer(member.body, member.type, expression_options);
                    }
                    return text + ";";
                });
            }
        }
        // A nested type defined after its enclosing type names it qualified,
        // without its template parameter defaults.
        auto result = line_text{helpers +
            render_template_prefix(declaration, context, scopes,
                                   declaration.is_type_member && !declared_earlier &&
                                       qualifier.empty(),
                                   qualifier.empty() ? nullptr : enclosing_scope.outer) +
            render_constraint(declaration, context, scopes) + "struct " + std::string{qualifier} +
            declared_name(declaration) + (declaration.is_final ? " final" : "") + bases + " {"};
        result.append(std::move(fields));
        result += "\n" + owned_data_list(declaration, context) + "};";
        if (qualifier.empty()) result += render_deduction_guides(declaration, context, scopes);
        return result;
    }
    case declaration_kind::object:
        if (declaration.scope != declaration_scope::function_scope &&
            declaration.scope != declaration_scope::type_scope) {
            expression_options.nonlocal = true;
        }
        if (!declaration.alias.empty()) {
            const auto storage = declaration.scope == declaration_scope::function_scope
                ? std::string{"constexpr "}
                : std::string{"inline constexpr "};
            const auto name = declared_name(declaration);
            // The value is list-initialized, as an object's is, so a typed one
            // may call an explicit constructor and a list is never a comma.
            auto result = render_template_prefix(declaration, context, scopes) +
                render_constraint(declaration, context, scopes) + storage +
                    (declaration.type.is_wildcard()
                    ? render_deduced_type(declaration.type, context) + " " + name
                    : render_cpp1_type_declaration(declaration.type, name, context)) +
                " " + breaks_before(declaration, declaration.alias.begin()) +
                render_declared_initializer(written_alias(declaration), declaration.type,
                                            expression_options) + ";";
            if (const auto assertion =
                    deduced_constraint_assertion(declaration.type, name, context);
                !assertion.empty()) {
                result += " " + assertion;
            }
            return result;
        }
    {
        const auto name = declared_name(declaration);
        if (declaration.is_lazy) {
            return render_template_prefix(declaration, context, scopes) +
                render_constraint(declaration, context, scopes) +
                inline_prefix + render_lazy_declarator(declaration.type, name, context) +
                render_lazy_initializer(declaration.type, declaration.body, expression_options) +
                ";";
        }
        auto result = render_template_prefix(declaration, context, scopes) +
            render_constraint(declaration, context, scopes) +
            inline_prefix + (declaration.type.is_wildcard()
                ? render_deduced_type(declaration.type, context) + " " + name
                : render_cpp1_type_declaration(declaration.type, name, context)) +
            (declaration.body.empty() ? ";" : " " +
             breaks_before(declaration, declaration.body.position_of(0)) +
             render_declared_initializer(declaration.body, declaration.type, expression_options) +
             ";");
        if (const auto assertion = deduced_constraint_assertion(declaration.type, name, context);
            !assertion.empty()) {
            result += " " + assertion;
        }
        return result;
    }
    case declaration_kind::using_declaration:
        break;
    }
    return declared_name(declaration);
}

}

auto render_out_of_line_members(
    const ir_declaration& type, lowering_options expression_options,
    std::vector<line_chunk>& result, bool early, std::string heads,
    std::string qualifier,
    std::vector<std::pair<const ir_declaration*, std::string>> enclosing) -> void {
    const auto in_template = !heads.empty();
    const auto* scopes = expression_options.scopes;
    const auto* context = expression_options.context;
    // A member of a type in an anonymous namespace is `inline`, as it is when
    // defined in its class, so one the program does not use is not reported.
    if (scopes != nullptr && scopes->in_anonymous_namespace(scopes->outside(type.symbol))) {
        expression_options.inline_definitions = true;
    }
    heads += render_template_prefix(type, context, scopes, false,
                                    expression_options.enclosing_types) +
        render_constraint(type, context, scopes);
    const auto enclosing_scope = enclosing_type{&type, expression_options.enclosing_types};
    expression_options.enclosing_types = &enclosing_scope;
    const auto outer = qualifier;
    qualifier += render_name(type.name) + render_template_arguments(type) + "::";
    for (const auto* entry : out_of_line_order(type, context)) {
        const auto& member = *entry;
        const auto defined_early = expression_options.aliases_defined_early != nullptr &&
            expression_options.aliases_defined_early->contains(&member);
        if (member.kind == declaration_kind::type && member.alias.empty()) {
            enclosing.emplace_back(&type, qualifier);
            render_out_of_line_members(member, expression_options, result, early, heads,
                                       qualifier, enclosing);
            enclosing.pop_back();
        }
        else if (early != defined_early) {
            continue;
        }
        else if (is_defined_out_of_line(member, expression_options)) {
            result.push_back({member.span.begin.line,
                render_declaration(member, expression_options, member_mode::definition,
                                   qualifier, heads), member.span.end.line, &member});
        }
        else if (member.is_lazy || is_alias_defined_out_of_line(member, context)) {
            // The type's name is qualified, with its template arguments,
            // outside the type, as are the names of its nested types and type
            // aliases and those of the enclosing types.
            auto alias_type = member.type;
            if (!outer.empty() || !type.template_parameters.empty()) {
                qualify_name(alias_type, type.name,
                             parse_type(qualifier.substr(0, qualifier.size() - 2)), in_template);
            }
            // Only the names the type holds are qualified, so the cost is not
            // the count of nested types for each member.
            auto names = std::set<std::string, std::less<>>{};
            add_first_components(alias_type, names);
            const auto qualify_nested = [&](const ir_declaration& nested,
                                            const std::string& scope, bool dependent) {
                if (nested.kind != declaration_kind::type || !names.contains(nested.name)) return;
                qualify_name(alias_type, nested.name, parse_type(scope + nested.name), dependent);
                names.clear();
                add_first_components(alias_type, names);
            };
            for (const auto& nested : type.members) {
                qualify_nested(nested, qualifier, in_template || !type.template_parameters.empty());
            }
            for (auto scope = enclosing.rbegin(); scope != enclosing.rend(); ++scope) {
                for (const auto& nested : scope->first->members) {
                    qualify_nested(nested, scope->second, in_template);
                }
            }
            // The value's names are found where the member is declared.
            const auto member_options = scopes == nullptr ? expression_options
                : options_at(expression_options, scopes->inside(member.symbol));
            if (member.is_lazy) {
                result.push_back({member.span.begin.line, tagged_declaration(member, [&] {
                    return heads + "inline " +
                        render_lazy_declarator(alias_type, qualifier + declared_name(member),
                                               context) +
                        render_lazy_initializer(alias_type, member.body,
                                                nonlocal_options(member_options)) + ";";
                }), member.span.end.line, &member});
                continue;
            }
            result.push_back({member.span.begin.line, tagged_declaration(member, [&] {
                const auto declarator = render_cpp1_type_declaration(
                    alias_type, qualifier + declared_name(member), context);
                return heads + render_template_prefix(member, context, scopes, true, &enclosing_scope) +
                    render_constraint(member, context, scopes) + "inline constexpr " +
                    declarator + " " + breaks_before(member, member.alias.begin()) +
                    render_declared_initializer(written_alias(member), alias_type,
                                                nonlocal_options(member_options)) +
                    ";";
            }), member.span.end.line, &member});
        }
    }
}

auto render_declaration_text(const ir_declaration& declaration,
                             lowering_options expression_options, member_mode mode,
                             std::string_view qualifier, std::string_view heads) -> line_text;

auto render_declaration(const ir_declaration& declaration,
                        lowering_options expression_options, member_mode mode,
                        std::string_view qualifier, std::string_view heads) -> line_text {
    return tagged_declaration(declaration, [&] {
        return render_declaration_text(declaration, std::move(expression_options), mode,
                                       qualifier, heads);
    });
}

auto render_declaration_text(const ir_declaration& declaration,
                             lowering_options expression_options, member_mode mode,
                             std::string_view qualifier, std::string_view heads) -> line_text {
    const auto* scopes = expression_options.scopes;
    if (declaration.kind == declaration_kind::function && mode != member_mode::inline_body &&
        !is_defined_out_of_line(declaration, expression_options)) {
        mode = member_mode::inline_body;
    }
    const auto is_inline = expression_options.inline_definitions &&
        is_inline_in_header(declaration, mode, expression_options.lambda_head);
    // An out-of-line definition repeats the template heads of its enclosing types.
    auto result = line_text{mode == member_mode::definition ? std::string{heads} : std::string{}};
    result.append(
        render_declaration_without_postfix(declaration, expression_options, mode, qualifier));
    // Each statement takes the hoists of its `?` operands, and `?` appears nowhere else.
    assert(expression_options.try_hoists == nullptr ||
           expression_options.try_hoists->statements.empty());
    // On the constructor's last line, where its default argument's `__LINE__` stays.
    if (mode != member_mode::definition && has_zero_argument_constructor(declaration)) {
        result += " " + render_zero_argument_constructor(declaration, expression_options.context,
                                                          scopes);
    }
    if (const auto postfix = postfix_counterpart(declaration)) {
        if (mode == member_mode::declaration) {
            result += "\n" +
                render_postfix_signature(*postfix, expression_options.context, scopes) + ";";
            return result;
        }
        if (mode == member_mode::definition) {
            result += "\n\n" + std::string{heads} +
                render_postfix_signature(*postfix, expression_options.context, scopes, qualifier,
                                         is_inline);
        }
        else {
            result += "\n" + render_postfix_signature(*postfix, expression_options.context, scopes,
                                                      {}, is_inline);
        }
        // One whose prefix form returns nothing applies it.
        const auto apply = postfix->name.substr(8) + postfix_operand(*postfix) + ";";
        result += returns_cpp1_void(*postfix, expression_options.context)
            ? " { " + apply + " }"
            : " { auto ret = " + postfix_operand(*postfix) + "; " + apply + " return ret; }";
    }
    return result;
}


// `options` with the out parameters and deferred locals that the names in
// `text` find at its point, which are read through `.value()`.
auto with_wrapped_names(lowering_options options, const parsed_expression& text)
    -> lowering_options {
    if (options.scopes == nullptr || !options.point.valid()) return options;
    for (const auto& token : text.tree().tokens) {
        if (token.kind != expression_token_kind::identifier) continue;
        const auto* found = options.scopes->lookup(token.text, options.point);
        if (found == nullptr) continue;
        const auto* parameter = found->declared_parameter;
        const auto* statement = found->declaring_statement;
        const auto* local = statement != nullptr &&
                statement->is<statement::declaration_form>()
            ? &statement->as<statement::declaration_form>().declaration : nullptr;
        const auto out = found->kind == scope_model::entry_kind::parameter &&
            parameter != nullptr && parameter->passing == passing_style::out &&
            !is_this_parameter(*parameter);
        const auto deferred = local != nullptr && *local && !(*local)->is_alias &&
            (*local)->initializer.empty();
        if (!out && !deferred) continue;
        auto type = found->type.is_wildcard() ? std::string{out ? "" : "auto"}
                                              : render_cpp1_type(found->type, options.context);
        options.wrapped_parameters.push_back({token.text, std::move(type), out, found});
    }
    return options;
}

auto render_function_expression(const ir_declaration& declaration,
                                const function_expression& expression,
                                lowering_options expression_options,
                                bool capture_this) -> line_text {
    // The head is tagged with the declaration, as its body is.
    auto scope = lowering_detail::tag_scope{declaration_node(declaration)};
    // Captures are evaluated where the expression appears.
    const auto captures_options = expression_options.scopes == nullptr ? expression_options
        : options_at(expression_options, expression_options.scopes->outside(declaration.symbol));
    auto head = std::string{capture_this ? "[this" : "["};
    for (auto index = std::size_t{0}; index < expression.captures.size(); ++index) {
        const auto& capture = expression.captures[index];
        if (head.size() > 1) head += ", ";
        // A capture of a pack that the body does not expand is one element of
        // an expansion around the function expression.
        head += lowering_detail::tag_scope{capture_node(capture.expression)}.close(
                    capture.expanded ? capture_name(capture, captures_options) : capture.name);
        head += " = " +
            render_cpp1_expression(capture.expression,
            text_options(with_wrapped_names(captures_options, capture.expression),
                         {declaration.symbol, text_key::part::capture,
                          static_cast<std::uint32_t>(index)}));
    }
    head += "]";
    // A lambda is implicitly constexpr, as upstream.
    if (const auto parameters = cpp1_template_parameters(declaration, expression_options.context,
                                                         expression_options.scopes, true);
        !parameters.empty()) {
        head += render_template_parameter_list(parameters, expression_options.context);
    }
    // A `decltype(x)` in the signature or `requires` clause of a deferred local
    // or `out` parameter outside the lambda is its declared type.
    auto signature = declaration;
    for (auto& parameter : signature.parameters) {
        parameter.type = with_declared_types(std::move(parameter.type), captures_options);
    }
    signature.type = with_declared_types(std::move(signature.type), captures_options);
    head += "(" +
        render_function_parameters(signature, true, expression_options.context,
                                   expression_options.scopes, true) + ")";
    // A call operator that may change a capture is `mutable`; a `==` function
    // expression's stays const.
    if (!expression.captures.empty() && !declaration.is_constexpr &&
        (expression_options.plan == nullptr ||
         !expression_options.plan->unchanged_captures.contains(declaration.symbol))) {
        head += " mutable";
    }
    if (declaration.is_noexcept) head += " noexcept";
    expression_options.nonlocal = false;
    expression_options.lambda_head = head + " -> " +
        function_return_type(signature, expression_options.context) +
        render_function_constraint(signature, expression_options.context, expression_options.scopes,
            with_wrapped_names(captures_options, declaration.requires_clause).wrapped_parameters);
    return scope.close(render_declaration_text(declaration, std::move(expression_options),
                                               member_mode::inline_body, {}, {}));
}


function_expressions::function_expressions(const ir_program& input,
                                           const std::vector<const ir_declaration*>& lambdas,
                                           const scope_model& scopes, const name_table& names,
                                           const std::vector<const token*>& identifiers,
                                           const std::vector<const token*>& source_tokens,
                                           const lowering_options& options)
    : input_{input}, scopes_{scopes}, names_{names}, source_tokens_{source_tokens},
      options_{options} {
    const auto at = [](source_position value) { return std::pair{value.line, value.column}; };
    for (const auto* lambda : lambdas) {
        auto& names = source_names_[lambda->name];
        const auto add = [&](const std::string& text) {
            for (std::size_t begin = 0; begin < text.size();) {
                const auto end = std::min(text.find("::", begin), text.size());
                names.emplace(text.substr(begin, end - begin));
                begin = end + 2;
            }
        };
        auto first = std::lower_bound(identifiers.begin(), identifiers.end(),
            at(lambda->span.begin),
            [&](const auto* value, const auto& position) { return at(value->span.begin) < position; });
        for (; first != identifiers.end() && at((*first)->span.begin) <= at(lambda->span.end);
             ++first) {
            add((*first)->text);
        }
        const auto* expression = find_function_expression(input.function_expressions, lambda->name);
        if (expression == nullptr) continue;
        for (const auto& capture : expression->captures) {
            for (const auto& value : capture.expression.tree().tokens) {
                if (value.kind == expression_token_kind::identifier) add(value.text);
            }
        }
    }
    const auto encloses = [&](const ir_declaration& outer, const ir_declaration& inner) {
        return &outer != &inner && at(outer.span.begin) <= at(inner.span.begin) &&
            at(inner.span.end) <= at(outer.span.end);
    };
    auto functions = std::vector<const ir_declaration*>{lambdas};
    const auto collect_functions = [&](const auto& self, const ir_declaration& declaration) -> void {
        if (declaration.kind == declaration_kind::function && !declaration.is_generated) {
            functions.push_back(&declaration);
        }
        for (const auto& member : declaration.members) self(self, member);
    };
    for (const auto& declaration : ir_detail::emitted_declarations{input}) {
        collect_functions(collect_functions, declaration);
    }
    // Spans nest, so a sweep in source order keeps on `open` the functions
    // whose spans may enclose the next one, innermost last.
    std::ranges::stable_sort(functions, [&](const auto* left, const auto* right) {
        return at(left->span.begin) != at(right->span.begin)
            ? at(left->span.begin) < at(right->span.begin)
            : at(right->span.end) < at(left->span.end);
    });
    auto open = std::vector<const ir_declaration*>{};
    for (const auto* candidate : functions) {
        while (!open.empty() && at(open.back()->span.end) < at(candidate->span.begin)) {
            open.pop_back();
        }
        if (is_function_expression_name(candidate->name)) {
            const auto outer = std::find_if(open.rbegin(), open.rend(),
                [&](const auto* value) { return encloses(*value, *candidate); });
            innermost_enclosing_.emplace(candidate, outer == open.rend() ? nullptr : *outer);
        }
        open.push_back(candidate);
    }
    for (const auto* lambda : lambdas) lambdas_named_.emplace(lambda->name, lambda);
    for (const auto& expression : input.function_expressions) {
        const auto declaration = lambdas_named_.find(expression.name);
        if (expression.captures.empty() && declaration != lambdas_named_.end() &&
            !captures_this(*declaration->second)) {
            capture_free_.insert(expression.name);
        }
    }
    unsafe_blocks_ = ir_detail::unsafe_spans(ir_detail::emitted_declarations{input});
}

auto function_expressions::named(std::string_view name) const -> const ir_declaration* {
    const auto found = lambdas_named_.find(name);
    return found == lambdas_named_.end() ? nullptr : found->second;
}

auto function_expressions::enclosing_function(const ir_declaration& lambda) const
    -> const ir_declaration* {
    const auto found = innermost_enclosing_.find(&lambda);
    return found == innermost_enclosing_.end() ? nullptr : found->second;
}

auto function_expressions::in_default_argument(const ir_declaration& lambda) const -> bool {
    const auto* innermost = enclosing_function(lambda);
    return innermost != nullptr && std::ranges::any_of(
        innermost->parameters, [&](const parameter& value) {
            return std::ranges::any_of(value.default_value.tree().tokens,
                [&](const auto& token) { return token.text == lambda.name; });
        });
}

auto function_expressions::outside_function_bodies(const ir_declaration& lambda) const -> bool {
    const auto* inner = &lambda;
    const auto* innermost = enclosing_function(lambda);
    while (innermost != nullptr && !in_default_argument(*inner) &&
           is_function_expression_name(innermost->name)) {
        inner = innermost;
        innermost = enclosing_function(*inner);
    }
    return innermost == nullptr || in_default_argument(*inner);
}

auto function_expressions::in_member_with_this(const ir_declaration& lambda) const -> bool {
    const auto* inner = &lambda;
    const auto* innermost = enclosing_function(lambda);
    while (innermost != nullptr && !in_default_argument(*inner) &&
           is_function_expression_name(innermost->name)) {
        inner = innermost;
        innermost = enclosing_function(*inner);
    }
    return innermost != nullptr && !in_default_argument(*inner) &&
        innermost->scope == declaration_scope::type_scope && receiver(*innermost) != nullptr;
}

auto function_expressions::bases_known(const scope_model::entry& type) const -> bool {
    auto pending = std::vector<const scope_model::entry*>{&type};
    for (auto index = std::size_t{0}; index < pending.size(); ++index) {
        for (const auto& base : pending[index]->bases) {
            auto name = std::string{base.is_global ? "::" : ""};
            for (const auto& component : base.components) {
                name += (name.empty() || name == "::" ? "" : "::") + component.identifier;
            }
            const auto* found = name.empty() ? nullptr
                : scopes_.lookup(name, {pending[index]->scope, pending[index]->ordinal});
            if (found != nullptr) found = scopes_.resolve(*found);
            if (found == nullptr || found->kind != scope_model::entry_kind::type) return false;
            if (std::ranges::find(pending, found) == pending.end()) pending.push_back(found);
        }
    }
    return true;
}

auto function_expressions::captures_this(const ir_declaration& lambda) const -> bool {
    const auto at = [](source_position value) { return std::pair{value.line, value.column}; };
    if (!in_member_with_this(lambda)) return false;
    if (lambda.is_generated) return true;
    const auto* type = scopes_.enclosing_type(scopes_.inside(lambda.symbol));
    if (type == nullptr) return true;
    const auto known = bases_known(*type);
    const auto names_member = [&](const scope_model::entry* found) {
        if (found == nullptr) return !known;
        const auto* owner = scopes_.enclosing_type(found->point());
        if (owner == nullptr || !scopes_.declared_in(*found, *owner)) return false;
        return found->kind == scope_model::entry_kind::function
            ? scopes_.overload_has_this(*found)
            : found->kind == scope_model::entry_kind::object && !found->is_static_or_alias;
    };
    // Whether the name `bound` is written as needs `this`; a capture names_
    // the function expression's own copy.
    const auto bound_needs_this = [&](const name_resolution& bound, bool called) {
        if (bound.use == name_use::capture) return false;
        const auto member = bound.use == name_use::member || bound.use == name_use::ufcs ||
            bound.use == name_use::maybe_ufcs;
        if (!member) return names_member(bound.target);
        // The fallback `f(x, args)` of a UFCS call needs `this` when `f`
        // names_ a member function, unless the call names_ the free
        // function the member hides, or Cpp1 lookup skips a dependent base.
        if (!called || bound.call.kind == cppfrontier::call_kind::none ||
            bound.call.kind == cppfrontier::call_kind::member || bound.call.hidden != nullptr ||
            scopes_.in_dependent_base(bound.name, scopes_.at(bound.span.begin))) {
            return false;
        }
        return names_member(bound.call.function);
    };
    const auto needs_this = [&](const token& value, bool called) {
        if (value.text == "this") return true;
        if (value.kind != token_kind::identifier) return false;
        if (const auto* nested = value.text != lambda.name
                ? find_function_expression(input_.function_expressions, value.text) : nullptr) {
            for (const auto& capture : nested->captures) {
                const auto& tree = capture.expression.tree();
                for (auto index = std::size_t{0}; index < tree.tokens.size(); ++index) {
                    if (tree.tokens[index].text == "this") return true;
                    if (tree.tokens[index].kind != expression_token_kind::identifier) continue;
                    const auto next = index + 1 < tree.tokens.size()
                        ? std::string_view{tree.tokens[index + 1].text} : std::string_view{};
                    if (const auto* bound = names_.at(tree, index);
                        bound != nullptr && bound_needs_this(*bound, next == "(" || next == "<")) {
                        return true;
                    }
                }
            }
            return false;
        }
        const auto* bound = names_.at(value.span.begin);
        return bound != nullptr && bound->name == value.text && bound_needs_this(*bound, called);
    };
    auto pending = std::vector<token>{};
    const auto reads_this = [&](auto begin, auto end, auto token_of) {
        for (auto current = begin; current != end; ++current) {
            const auto& value = token_of(current);
            const auto next = std::next(current);
            const auto called = next != end &&
                (token_of(next).text == "(" || token_of(next).text == "<");
            // An unevaluated operand needs no capture.
            if (called && token_of(next).text == "(" &&
                (value.text == "decltype" || value.text == "type_of" ||
                 value.text == "sizeof" || value.text == "alignof" ||
                 value.text == "noexcept")) {
                current = next;
                for (auto depth = 0; current != end; ++current) {
                    const auto& text = token_of(current).text;
                    depth += text == "(" ? 1 : text == ")" ? -1 : 0;
                    if (depth == 0) break;
                }
                if (current == end) break;
                continue;
            }
            if (needs_this(value, called)) return true;
            if (value.kind == token_kind::string_literal) pending.push_back(value);
        }
        return false;
    };
    const auto first = std::lower_bound(source_tokens_.begin(), source_tokens_.end(),
        at(lambda.span.begin), [&](const token* value, const auto& position) {
            return at(value->span.begin) < position;
        });
    const auto last = std::upper_bound(first, source_tokens_.end(),
        at(lambda.span.end), [&](const auto& position, const token* value) {
            return position < at(value->span.begin);
        });
    if (reads_this(first, last, [](auto current) -> const token& { return **current; })) {
        return true;
    }
    for (auto index = std::size_t{0}; index < pending.size(); ++index) {
        for (auto& part : parser_detail::interpolation_tokens(pending[index])) {
            if (reads_this(part.begin(), part.end(),
                     [](auto current) -> const token& { return *current; })) {
                return true;
            }
        }
    }
    return false;
}

auto function_expressions::render(const std::string& name) const
    -> std::optional<rendered_lambda> {
    if (!is_function_expression_name(name)) return std::nullopt;
    const auto declaration = lambdas_named_.find(name);
    const auto* expression = find_function_expression(input_.function_expressions, name);
    if (declaration == lambdas_named_.end() || expression == nullptr) return std::nullopt;
    // Everything lexically inside an `unsafe` block is unchecked.
    auto lambda_options = options_;
    // Captures of `that` move at its last uses in the enclosing function.
    if (const auto* enclosing = enclosing_function(*declaration->second);
        enclosing != nullptr && lambda_options.plan != nullptr) {
        lambda_options.that_last_uses = lambda_options.plan->that_last_uses_in(enclosing->symbol);
    }
    const auto& lambda = *declaration->second;
    const auto unsafe = ir_detail::inside_any(unsafe_blocks_, lambda.span);
    const auto unchecked = lambda_options.lowering().unchecked();
    if (unsafe) lambda_options.context = &unchecked;
    // Captures outside any function body, or in a default argument, are nonlocal.
    lambda_options.nonlocal = enclosing_function(lambda) == nullptr ||
        in_default_argument(lambda);
    return rendered_lambda{render_function_expression(lambda, *expression, lambda_options,
                                                      captures_this(lambda)),
                           lambda.span.end.line - lambda.span.begin.line};
}

}
