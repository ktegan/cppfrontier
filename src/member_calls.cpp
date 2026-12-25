#include "member_calls.hpp"

#include "trait_lookup.hpp"

#include <algorithm>
#include <utility>

namespace cppfrontier {

namespace {
using kind = scope_model::entry_kind;
}

auto visibly_not_callable(const scope_model::entry& value) -> bool {
    if (value.kind != kind::object && value.kind != kind::parameter &&
        value.kind != kind::statement_parameter) {
        return false;
    }
    const auto& type = value.type.kind == type_kind::constant && !value.type.children.empty()
        ? value.type.children.front() : value.type;
    if (type.kind == type_kind::fundamental) return true;
    if (type.kind == type_kind::pointer) {
        // A pointer to a function is callable.
        const auto* pointee = type.children.empty() ? nullptr : &type.children.front();
        if (pointee != nullptr && pointee->kind == type_kind::constant) {
            pointee = pointee->children.empty() ? nullptr : &pointee->children.front();
        }
        return pointee == nullptr || pointee->kind != type_kind::function;
    }
    const auto deduced = type.empty() ||
        (type.kind == type_kind::deduced && type.constraint() == nullptr);
    const auto* form = value.declaring_statement == nullptr || !deduced ? nullptr
        : std::get_if<statement::declaration_form>(&value.declaring_statement->form);
    if (form == nullptr || !form->declaration) return false;
    const auto& tree = form->declaration->initializer.tree();
    const auto& children = tree.root.children;
    return children.size() == 1 && children.front().kind == expression_kind::literal;
}

namespace {

// The declaration the type `type` names at `point`, also a member of an
// alias of a specialization, as `f` in `A<int>::f`.
auto declaration_of(const type_id& type, const scope_model& scopes, scope_point point)
    -> const scope_model::entry* {
    if (type.kind != type_kind::name) return nullptr;
    const auto* found = scopes.lookup(name_without_arguments(type), point);
    if (found == nullptr && type.components.size() > 1) {
        auto qualifier = type;
        qualifier.components.pop_back();
        if (const auto* owner = declaration_of(qualifier, scopes, point); owner != nullptr) {
            found = scopes.member(*owner, type.components.back().identifier);
        }
    }
    return found != nullptr ? scopes.resolve(*found) : nullptr;
}

// The type declared here that the receiver of `site` is of: an object's
// declared type, or the type a construction `T(...)` constructs.
auto declared_receiver_type(const member_call_site& site, const scope_model& scopes,
                            scope_point point) -> const scope_model::entry* {
    if (site.receiver.kind == call_receiver::form::constructed) return site.receiver.entry;
    if (site.receiver.kind != call_receiver::form::object || site.receiver.type == nullptr) return nullptr;
    return declaration_of(*site.receiver.type, scopes,
                          site.receiver.point.valid() ? site.receiver.point : point);
}

// The function the member functions of an enclosing type hide from the
// fallback of the call `site`; see `member_call::hidden`.
auto hidden_function(const member_call_site& site, const scope_model& scopes, scope_point point)
    -> const scope_model::entry* {
    if (site.receiver.kind == call_receiver::form::this_object) return nullptr;
    const auto* type = site.receiver.kind == call_receiver::form::object ? site.receiver.type
                                                                         : nullptr;
    const auto* declared = declared_receiver_type(site, scopes, point);
    // What lookup finds, unresolved, so that the fallback names a
    // using-declaration's namespace, whose `f` also holds its own overloads.
    const auto outside = scopes.outside_types(point);
    const auto* hidden = scopes.lookup(site.name, outside);
    if (hidden != nullptr && scopes.resolve(*hidden) == nullptr) hidden = nullptr;
    if (hidden == nullptr) {
        // Functions of Cpp1 code's namespace braces.
        const auto cpp1 = scopes.lookup_cpp1(site.name, outside);
        if (!cpp1.empty() && std::ranges::all_of(cpp1, [](const auto* value) {
                return value->kind == kind::function;
            })) {
            return cpp1.front();
        }
        // A function of the namespace of `x`'s type, which argument-dependent
        // lookup finds, or, of unknown type, of the one namespace that
        // declares such functions.
        if (declared != nullptr) return namespace_function(*declared, site.name, scopes, outside);
        if ((site.receiver.kind == call_receiver::form::object ||
             site.receiver.kind == call_receiver::form::other) &&
            (type == nullptr || type->is_wildcard())) {
            const auto functions = scopes.namespace_functions(site.name);
            if (functions.size() == 1) return functions.front();
        }
    }
    const auto* function = hidden == nullptr ? nullptr : scopes.resolve(*hidden);
    return function != nullptr && function->kind == kind::function ? hidden : nullptr;
}

// Whether the receiver visibly has no member `name`.
auto lacks_member(const call_receiver& receiver, std::string_view name,
                  const scope_model& scopes, scope_point point) -> bool {
    const auto without = [&](const scope_model::entry* type) {
        return type != nullptr && type->kind == kind::type && type->alias.empty() &&
            type->bases.empty() && scopes.member(*type, name) == nullptr;
    };
    switch (receiver.kind) {
    case call_receiver::form::literal:
        return true;
    case call_receiver::form::this_object:
    case call_receiver::form::that_object:
        return without(scopes.enclosing_type(point));
    case call_receiver::form::constructed:
        return receiver.entry != nullptr && receiver.entry->bases.empty() &&
            scopes.member(*receiver.entry, name) == nullptr;
    case call_receiver::form::object: {
        if (receiver.type == nullptr) return false;
        if (receiver.type->kind == type_kind::fundamental) return true;
        // The type, where it is written or the object is declared if that is known.
        if (receiver.type->kind != type_kind::name) return false;
        const auto declared = receiver.point.valid() ? receiver.point
            : receiver.entry == nullptr ? point
            : scope_point{receiver.entry->scope, receiver.entry->ordinal};
        const auto* type = scopes.lookup(name_without_arguments(*receiver.type), declared);
        return without(type == nullptr ? nullptr : scopes.resolve(*type));
    }
    case call_receiver::form::other:
        return false;
    }
    return false;
}

}

auto ufcs_operands(const std::vector<expression_token>& tokens, const expression& call) -> operand_count {
    const auto expansions = std::count_if(call.children.begin() + 1, call.children.end(),
        [&](const expression& argument) {
            const auto& value = argument.kind == expression_kind::argument ? argument.children.front() : argument;
            return value.kind == expression_kind::postfix && tokens[value.op].text == "...";
        });
    return {call.children.size(), static_cast<std::size_t>(expansions)};
}

auto finds_only_this_members(const scope_model::entry& found, operand_count operands,
                             const scope_model& scopes, scope_point point) -> bool {
    return found.kind == kind::function && scopes.overload_has_this(found) &&
        !scopes.in_dependent_base(found.name, point) &&
        std::ranges::all_of(scopes.overloads(found), [&](const scope_model::entry* overload) {
            return overload->kind == kind::function &&
                (overload->has_this || !scopes.takes(*overload, operands.count, operands.expansions));
        });
}

auto decide_member_call(const member_call_site& site, const scope_model& scopes,
                        scope_point point) -> member_call {
    const auto* found = scopes.lookup(site.name, point);
    const auto* function = found != nullptr ? scopes.resolve(*found) : nullptr;
    const auto ufcs = [&](const scope_model::entry* hidden) {
        return member_call{lacks_member(site.receiver, site.name, scopes, point) ? call_kind::free
                                                                                 : call_kind::ufcs,
                           hidden, function, {}, {}};
    };
    const auto member = member_call{call_kind::member, nullptr, function, {}, {}};
    const auto skips_members = [&](const scope_model::entry& value) {
        return value.kind == kind::function && finds_only_this_members(value, site.operands(), scopes, point);
    };
    const auto* receiver = site.receiver.kind == call_receiver::form::this_object
        ? scopes.enclosing_type(point) : declared_receiver_type(site, scopes, point);
    const auto has_member = receiver != nullptr && scopes.member(*receiver, site.name) != nullptr;
    // A type with the member may implement other instances of a generic trait.
    if (auto trait_functions = trait_lookup{scopes}.functions(site.name, point, [&](const trait_function& value) {
            return !value.is_static && (!has_member || !value.trait.arguments.empty());
        });
        !trait_functions.empty()) {
        auto call = ufcs(function != nullptr && skips_members(*function)
            ? hidden_function(site, scopes, point) : nullptr);
        call.trait_functions = std::move(trait_functions);
        const auto bound = site.receiver.type == nullptr ? std::nullopt
            : trait_lookup{scopes}.bounding_function(*site.receiver.type, site.name,
                                                     site.receiver.point.valid() ? site.receiver.point : point);
        if (bound) {
            if (!site.templated) call.trait_arguments = bound->trait.arguments;
            // A trait that bounds the type of `x` chooses the implementation,
            // not a member that `x` may have too.
            if (call.trait_functions.size() == 1 && call.hidden == nullptr && !bound->is_static &&
                site.operands() == operand_count{bound->parameters.size() + 1}) {
                call.kind = call_kind::free;
                call.is_bounded = true;
            }
        }
        return call;
    }
    if (found == nullptr) return ufcs(nullptr);
    if (scopes.under_initialization(*found, point) ||
        scopes.outside_function_expression(*found, point)) {
        return member;
    }
    found = function;
    // A namespace or concept cannot be called, so `f(x, args)` calls nothing.
    if (visibly_not_callable(*found) || found->kind == kind::namespace_node ||
        found->kind == kind::concept_declaration) {
        return member;
    }
    if (site.templated && !found->is_template &&
        (found->kind == kind::object || found->kind == kind::parameter ||
         found->kind == kind::statement_parameter)) {
        return member;
    }
    if (!skips_members(*found)) return ufcs(nullptr);
    if (const auto* hidden = hidden_function(site, scopes, point)) return ufcs(hidden);
    auto call = member;
    const auto* enclosing = scopes.enclosing_type(point);
    call.fits_this = site.receiver.kind != call_receiver::form::this_object && enclosing != nullptr &&
        scopes.member(*enclosing, site.name) != nullptr && scopes.has_this(point) &&
        std::ranges::any_of(scopes.overloads(*found), [&](const scope_model::entry* overload) {
            const auto [count, expansions] = site.operands();
            return overload->has_this && scopes.takes(*overload, count, expansions);
        });
    return call;
}

auto namespace_function(const scope_model::entry& declared, std::string_view name,
                        const scope_model& scopes, scope_point point)
    -> const scope_model::entry* {
    const auto* named = scopes.aliased(declared);
    for (const auto* outer = named; outer != nullptr;
         outer = scopes.enclosing_type(outer->point())) {
        named = outer;
    }
    const auto qualified = named == nullptr ? std::string{} : scopes.qualified_name(*named);
    const auto separator = qualified.rfind("::");
    if (separator == std::string::npos) return nullptr;
    const auto* found = scopes.lookup(qualified.substr(0, separator + 2) + std::string{name}, point);
    const auto* function = found == nullptr ? nullptr : scopes.resolve(*found);
    return function != nullptr && function->kind == kind::function ? found : nullptr;
}

auto fallback_functions(const member_call& call, const scope_model& scopes)
    -> std::vector<const scope_model::entry*> {
    auto result = call.trait_functions;
    if (call.hidden != nullptr) result.push_back(call.hidden);
    // A function of a namespace, which the using-declarations of the trait
    // functions would hide.
    else if (!result.empty() && call.function != nullptr && call.function->kind == kind::function &&
             scopes.enclosing_type(call.function->point()) == nullptr) {
        result.push_back(call.function);
    }
    return result;
}

auto hidden_function_name(const scope_model::entry& hidden, const scope_model& scopes)
    -> std::string {
    if (hidden.cpp1 != nullptr) {
        const auto& space = hidden.cpp1->space;
        return "::" + (space.empty() ? "" : space + "::") + hidden.name;
    }
    return scopes.qualified_name(hidden);
}

}
