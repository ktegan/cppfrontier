#include "value_set.hpp"

#include "../chain.hpp"
#include "../cpp1_type_renderer.hpp"
#include "../known_types.hpp"
#include "../metafunction_names.hpp"
#include "generated_text.hpp"
#include "special_members.hpp"
#include "type_lookup.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier::reflection_detail {

namespace {

// Whether `type` writes an assignment from `source`, also one that names it
// through an alias of this translation unit or names a function type's
// parameters otherwise.
auto has_assignment_from(const ir_program& program, const alias_names& aliases,
                         const ir_declaration& type, const ir_declaration& conversion) -> bool {
    const auto unnamed = [](const auto& self, type_id& named) -> void {
        for (auto& parameter : named.parameters) parameter.name.clear();
        for (auto& child : named.children) self(self, child);
    };
    // The Cpp1 spelling of `named`, with the template parameters of `function`
    // renamed by position, so `<T> (x: T)` and `<U> (y: U)` take one type.
    const auto rendered = [&](const ir_declaration& function, const type_id& named) {
        auto resolved = without_aliases(program, aliases, type, named);
        unnamed(unnamed, resolved);
        const auto text = render_cpp1_type(resolved, nullptr);
        auto result = std::string{};
        for (std::size_t index = 0; index < text.size();) {
            const auto identifier = [&](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
            };
            auto end = index;
            while (end < text.size() && identifier(text[end])) ++end;
            if (end == index) {
                result += text[index++];
                continue;
            }
            const auto word = std::string_view{text}.substr(index, end - index);
            const auto& parameters = function.template_parameters;
            const auto found = std::find_if(parameters.begin(), parameters.end(),
                [&](const template_parameter& parameter) { return parameter.name == word; });
            result += found == parameters.end() ? std::string{word}
                : "CPP2_TP" + std::to_string(found - parameters.begin());
            index = end;
        }
        return result;
    };
    const auto head = [&](const ir_declaration& function) {
        auto result = std::vector<std::string>{};
        for (const auto& parameter : function.template_parameters) {
            result.push_back(std::string{parameter.is_variadic ? "..." : ""} +
                (parameter.type.empty() ? "" : rendered(function, parameter.type)) + ":" +
                (parameter.constraint.empty() ? "" : rendered(function, parameter.constraint)));
        }
        return result;
    };
    const auto source_type = rendered(conversion, conversion.parameters[1].type);
    const auto source_head = head(conversion);
    return std::any_of(type.members.begin(), type.members.end(),
        [&](const ir_declaration& member) {
            return is_assignment(member) && member.parameters.size() == 2 &&
                !is_assignment_with_that(member) &&
                rendered(member, member.parameters[1].type) == source_type &&
                head(member) == source_head;
        });
}

// Whether the Cpp2 type `base` has no copy assignment: a `@polymorphic_base`,
// one whose copy assignment is deleted, or one without a copy assignment that
// declares a move constructor or assignment, as one that writes its copy and
// move constructors does; `(out this, that)` alone gives the assignments. A
// `@struct` or `@cpp1_rule_of_zero` type whose copies Cpp1 writes has none
// when it has a `const` or reference data member, or a base or data member of
// a Cpp2 type without one. `followed` holds the types being decided, of
// which one that has itself among its members or bases adds nothing.
auto has_no_assignment(const ir_program& program, const alias_names& aliases,
                       const ir_declaration& base, chain<const ir_declaration*>& followed) -> bool {
    const auto step = chain<const ir_declaration*>::step{followed, &base};
    if (!step.entered()) return false;
    if ((has_metafunction(base, metafunction_name::struct_type) || has_metafunction(base, metafunction_name::cpp1_rule_of_zero)) &&
        !has_constructor_with_that(base) && !is_value_type(base) &&
        !has_metafunction(base, metafunction_name::copyable)) {
        const auto path = declaration_path(program, base);
        const auto* base_parent = path.size() < 2 ? nullptr : path[path.size() - 2];
        const auto unassignable_type = [&](const type_id& named) {
            const auto* found = find_type_declaration(program, base, base_parent, named);
            return found != nullptr && has_no_assignment(program, aliases, *found, followed);
        };
        if (std::ranges::any_of(base.members, [&](const ir_declaration& other) {
                return (is_data_member(other) &&
                        !unassignable_kind(program, aliases, base, other).empty()) ||
                    ((is_data_member(other) || is_base_member(other)) &&
                     unassignable_type(other.type));
            })) {
            return true;
        }
    }
    if (has_metafunction(base, metafunction_name::polymorphic_base) ||
        std::ranges::any_of(base.members, [](const ir_declaration& other) {
            return other.special_member ==
                ir_declaration::special_member_kind::deleted_copy_assignment;
        })) {
        return true;
    }
    using kind = ir_declaration::special_member_kind;
    const auto declares = [&](kind special, passing_style receiver, passing_style from) {
        return declares_from_that(base, special, receiver, from);
    };
    if (declares(kind::copy_assignment, passing_style::inout, passing_style::in)) {
        return false;
    }
    // `@copy_constructible` writes both constructors when neither is.
    return declares(kind::move_constructor, passing_style::out, passing_style::move) ||
        declares(kind::move_assignment, passing_style::inout, passing_style::move) ||
        (has_metafunction(base, metafunction_name::copy_constructible) &&
         !declares(kind::copy_constructor, passing_style::out, passing_style::in));
}

}

auto make_value_set_member(const ir_declaration& source, const ir_declaration& type,
                           ir_declaration::special_member_kind kind)
    -> ir_declaration {
    auto member = ir_declaration{};
    member.kind = declaration_kind::function;
    member.name = kind == ir_declaration::special_member_kind::copy_constructor
        ? type.name : "operator=";
    member.scope = declaration_scope::type_scope;
    member.access = source.access;
    member.span = source.span;
    member.special_member = kind;
    member.special_member_owner = type.name;
    member.is_generated = true;
    if (kind == ir_declaration::special_member_kind::move_constructor) {
        member.parameters = {
            parameter{passing_style::out, parse_type(type.name), "this"},
            parameter{passing_style::move, parse_type(type.name), "that"},
        };
    }
    else if (kind == ir_declaration::special_member_kind::copy_assignment ||
             kind == ir_declaration::special_member_kind::move_assignment) {
        member.parameters = source.parameters;
        member.parameters.front().passing = passing_style::inout;
        member.parameters.front().type = parse_type(type.name);
        if (that_parameter(member) == nullptr && member.parameters.size() > 1) {
            member.parameters.erase(member.parameters.begin());
            member.parameters.insert(member.parameters.begin(),
                parameter{passing_style::inout, parse_type(type.name), "this"});
        }
        if (kind == ir_declaration::special_member_kind::move_assignment &&
            that_parameter(member) != nullptr) {
            member.parameters[1].passing = passing_style::move;
        }
        member.type = parse_type(type.name + "&");
    }
    else {
        member.parameters = source.parameters;
    }
    // An assignment from a template converting constructor is a template too.
    member.template_parameters = source.template_parameters;
    member.requires_clause = source.requires_clause;
    member.requires_message = source.requires_message;
    member.requires_span = source.requires_span;
    member.contracts = source.contracts;
    member.is_constexpr = source.is_constexpr;
    member.throws = source.throws;
    member.is_noexcept = source.is_noexcept;
    member.function_statements = source.function_statements;
    member.body = source.body;
    member.cpp1_body = source.cpp1_body;
    return member;
}

auto declared_value_set_of(const ir_declaration& type) -> declared_value_set {
    auto result = declared_value_set{};
    for (const auto& member : type.members) {
        switch (member.special_member) {
        case ir_declaration::special_member_kind::copy_constructor:
            result.copy_constructor = &member;
            break;
        case ir_declaration::special_member_kind::move_constructor:
            result.move_constructor = &member;
            break;
        case ir_declaration::special_member_kind::copy_assignment:
            result.copy_assignment = &member;
            break;
        case ir_declaration::special_member_kind::move_assignment:
            result.move_assignment = &member;
            break;
        default:
            break;
        }
    }
    return result;
}

auto has_no_assignment(const ir_program& program, const alias_names& aliases,
                       const ir_declaration& base) -> bool {
    auto followed = chain<const ir_declaration*>{};
    return has_no_assignment(program, aliases, base, followed);
}

auto base_without_assignment(const ir_program& program, const alias_names& aliases,
                             const ir_declaration& type, const ir_declaration* parent)
    -> std::string {
    for (const auto& member : type.members) {
        if (!is_base_member(member)) continue;
        const auto* base = find_type_declaration(program, type, parent, member.type);
        if (base != nullptr && has_no_assignment(program, aliases, *base)) {
            return member.type.text;
        }
    }
    return {};
}

auto generate_value_set(ir_program& program, const alias_names& aliases, ir_declaration& type,
                        bool assignable_bases) -> void {
    const auto declared = declared_value_set_of(type);
    const auto* general_constructor = declared.copy_constructor;
    auto conversions = std::vector<const ir_declaration*>{};
    for (const auto& member : type.members) {
        if (member.special_member ==
                ir_declaration::special_member_kind::converting_constructor &&
            member.parameters.size() == 2) {
            conversions.push_back(&member);
        }
    }

    auto generated = std::vector<ir_declaration>{};
    const auto has_generated = [&](ir_declaration::special_member_kind kind) {
        return std::any_of(generated.begin(), generated.end(), [kind](const auto& member) {
            return member.special_member == kind;
        });
    };

    // As upstream, assignments come from `(out this, that)` only when no more
    // specific copy or move function is written, so writing the copy and move
    // constructors, as `@copy_constructible` does, keeps a type unassignable.
    if (general_constructor != nullptr) {
        if (!declared.move_constructor) {
            generated.push_back(make_value_set_member(
                *general_constructor, type,
                ir_declaration::special_member_kind::move_constructor));
        }
        if (!declared.move_constructor && !declared.copy_assignment &&
            !declared.move_assignment && assignable_bases) {
            generated.push_back(make_value_set_member(
                *general_constructor, type,
                ir_declaration::special_member_kind::copy_assignment));
            generated.push_back(make_value_set_member(
                *general_constructor, type,
                ir_declaration::special_member_kind::move_assignment));
        }
    }
    if (declared.copy_assignment && !declared.move_assignment &&
        !has_generated(ir_declaration::special_member_kind::move_assignment) &&
        declared.copy_assignment->parameters.size() == 2 &&
        that_parameter(*declared.copy_assignment) != nullptr) {
        generated.push_back(make_value_set_member(
            *declared.copy_assignment, type,
            ir_declaration::special_member_kind::move_assignment));
    }
    if (declared.copy_constructor && !declared.move_constructor &&
        !has_generated(ir_declaration::special_member_kind::move_constructor) &&
        declared.copy_constructor->parameters.size() == 2 &&
        that_parameter(*declared.copy_constructor) != nullptr) {
        generated.push_back(make_value_set_member(
            *declared.copy_constructor, type,
            ir_declaration::special_member_kind::move_constructor));
    }

    // As upstream, a polymorphic type has no generated converting assignment,
    // nor has one with a data member that it could not set: a `const` or
    // reference member, or one of a standard type or a Cpp2 type without a
    // copy assignment.
    const auto unassignable = [&](const ir_declaration& member) {
        if (!is_data_member(member)) return false;
        if (!unassignable_kind(program, aliases, type, member).empty() ||
            known_types::is_unassignable_standard(
                without_aliases(program, aliases, type, member.type))) {
            return true;
        }
        const auto path = declaration_path(program.declarations, type);
        const auto* parent = path.size() < 2 ? nullptr : path[path.size() - 2];
        const auto* found = find_type_declaration(program, type, parent, member.type);
        return found != nullptr && found != &type && has_no_assignment(program, aliases, *found);
    };
    if (!conversions.empty() &&
        (is_polymorphic(type) || std::ranges::any_of(type.members, unassignable))) {
        conversions.clear();
    }
    std::erase_if(conversions, [](const ir_declaration* conversion) {
        return conversion->generates_no_assignment;
    });
    // Each converting constructor gives its own assignment, so constructors
    // that differ in passing style or constraints give overloads.
    for (const auto* conversion : conversions) {
        if (!has_assignment_from(program, aliases, type, *conversion)) {
            auto& assignment = generated.emplace_back(make_value_set_member(
                *conversion, type,
                ir_declaration::special_member_kind::copy_assignment));
            // A @union's constructor need not set an alternative on every path,
            // so its assignment assigns a constructed value, which destroys the
            // active alternative.
            if (has_metafunction(type, metafunction_name::union_type)) {
                const auto& source = conversion->parameters[1];
                const auto name = cpp1_identifier(source.name);
                assignment.function_statements = nullptr;
                assignment.contracts.clear();
                assignment.cpp1_body = "{ *this = " + cpp1_identifier(type.name) + "(" +
                    (source.passing == passing_style::move || source.passing == passing_style::copy
                         ? "std::move(" + name + ")"
                     : source.passing == passing_style::forward ? "CPP2_FORWARD(" + name + ")"
                     : name) + "); }";
            }
        }
    }

    for (auto& member : generated) {
        add_member(program, type, std::move(member));
    }
}

}
