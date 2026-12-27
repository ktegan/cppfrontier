#include "interfaces.hpp"

#include "../cpp1_type_renderer.hpp"
#include "../ir_walk.hpp"
#include "../metafunction_names.hpp"
#include "generated_text.hpp"
#include "special_members.hpp"
#include "type_lookup.hpp"
#include "value_set.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace cppfrontier {

using reflection_detail::find_type_declaration;
using reflection_detail::is_base_member;

namespace {

// The codes that this file reports in several places.
constexpr auto interface_final_code = "interface-final";
constexpr auto sealed_derived_scope_code = "sealed-derived-scope";

// The types whose base names the `@sealed` type `base` and that are declared
// in its scope; those declared elsewhere are added to `elsewhere`.
auto sealed_derived_types(const ir_program& program, const ir_declaration& base,
                          std::vector<const ir_declaration*>& elsewhere)
    -> std::vector<const ir_declaration*> {
    // Every type with the declaration it is declared in (null at file scope)
    // and the qualified name of that scope, which a reopened namespace shares.
    struct declared_type final {
        const ir_declaration* type = nullptr;
        const ir_declaration* parent = nullptr;
        std::string scope;
    };
    auto types = std::vector<declared_type>{};
    const auto collect = [&](const auto& self, const std::vector<ir_declaration>& declarations,
                             const ir_declaration* parent, const std::string& scope) -> void {
        for (const auto& declaration : declarations) {
            if (declaration.kind == declaration_kind::type) {
                types.push_back({&declaration, parent, scope});
            }
            self(self, declaration.members, &declaration, scope + "::" + declaration.name);
        }
    };
    collect(collect, program.declarations, nullptr, "");
    const auto base_entry = std::find_if(types.begin(), types.end(),
                                         [&](const auto& entry) { return entry.type == &base; });
    if (base_entry == types.end()) return {};
    auto result = std::vector<const ir_declaration*>{};
    for (const auto& [type, parent, scope] : types) {
        for (const auto& member : type->members) {
            if (!is_base_member(member) ||
                find_type_declaration(program, *type, parent, member.type) != &base) {
                continue;
            }
            if (scope == base_entry->scope) result.push_back(type);
            else elsewhere.push_back(type);
        }
    }
    return result;
}

}

}

namespace cppfrontier::reflection_detail {

auto apply_interface(metafunction_context& context) -> void {
    // Its functions stay pure virtual after a combination error.
    auto reported = std::vector<diagnostic>{};
    auto& diagnostics = leaves_type_copyable(context) ? reported : context.state.diagnostics;
    const auto default_bodies = context.state.experiments.enabled("interface-defaults");
    auto& program = context.state.program;
    auto& declaration = context.type;
    const auto error = [&](const ir_declaration& member, std::string code, std::string message) {
        member_error(diagnostics, declaration, metafunction_name::interface, member, std::move(code),
                     std::move(message));
    };
    // It exists to be derived from and overridden.
    if (declaration.is_final) {
        diagnostics.push_back({interface_final_code, diagnostic_severity::error, declaration.span,
                               "an interface cannot be final - it exists to be derived from"});
    }
    auto has_destructor = false;
    auto has_pure_function = false;
    const auto has_base = std::any_of(declaration.members.begin(), declaration.members.end(),
                                      is_base_member);
    for (auto& member : declaration.members) {
        if (is_base_member(member)) continue;
        if (is_instance_object(member)) {
            error(member, "interface-data-member", "interfaces may not contain data objects");
            continue;
        }
        if (member.kind != declaration_kind::function) continue;
        const auto has_body = !member.body.empty() || member.function_statements;
        if (is_copy_or_move(member)) {
            error(member, "interface-copy-or-move",
                  "interfaces may not copy or move; consider a virtual clone() instead");
        }
        // A constructor is not virtual, so it cannot be a default.
        if (has_body && (!default_bodies || is_constructor(member))) {
            error(member, "interface-function-body",
                  std::string{"interface functions must not have a function body; remove the "
                              "'=' initializer"} +
                      (default_bodies || is_constructor(member)
                           ? "" : ", or enable '-experiment=interface-defaults' to make it a "
                                  "default"));
        }
        if (member.access == access_kind::private_access ||
            member.access == access_kind::protected_access) {
            error(member, "interface-function-access", "interface functions must be public");
        }
        member.access = access_kind::public_access;
        // Without a base, `override` also means virtual.
        if (!member.parameters.empty() && member.parameters.front().name == "this") {
            auto& specifier = member.parameters.front().this_specifier;
            if (specifier == virtual_specifier::final_function) {
                error(member, interface_final_code,
                      "an interface function cannot be final - it exists to be overridden");
            }
            if (!has_base || specifier == virtual_specifier::none) {
                specifier = virtual_specifier::virtual_function;
            }
        }
        else if (receiver(member) == nullptr && (default_bodies || !has_body)) {
            error(member, "interface-function-this",
                  "interface functions must be virtual, with a 'this' parameter");
        }
        const auto is_destructor = member.special_member ==
            ir_declaration::special_member_kind::destructor;
        has_destructor |= is_destructor;
        has_pure_function |= !has_body && !is_destructor && !is_constructor(member);
    }
    auto default_constructor = make_defaulted_default_constructor(declaration);
    if (default_bodies && !has_pure_function) {
        default_constructor.access = access_kind::protected_access;
    }
    add_member(program, declaration, std::move(default_constructor));
    auto copy = make_copy_constructor(declaration);
    auto move = make_move_constructor(declaration);
    auto copy_assignment = make_copy_assignment(declaration);
    for (auto* member : {&copy, &move, &copy_assignment}) {
        member->access = access_kind::protected_access;
    }
    // With a base, they and the move assignment are defaulted, so they copy and
    // move the bases, and are deleted where a base cannot be copied or moved.
    if (has_base) {
        const auto name = cpp1_identifier(declaration.name);
        copy.cpp1_text = name + "(" + name + " const&) = default;";
        move.cpp1_text = name + "(" + name + "&&) noexcept = default;";
        copy_assignment.cpp1_text = "auto operator=(" + name + " const&) -> " + name +
            "& = default;";
        auto move_assignment = make_value_set_member(
            copy_assignment, declaration, ir_declaration::special_member_kind::move_assignment);
        move_assignment.cpp1_text = "auto operator=(" + name + "&&) noexcept -> " + name +
            "& = default;";
        add_member(program, declaration, std::move(move_assignment));
    }
    add_member(program, declaration, std::move(copy));
    add_member(program, declaration, std::move(move));
    add_member(program, declaration, std::move(copy_assignment));
    if (!has_destructor) add_member(program, declaration, make_virtual_destructor(declaration));
}

auto apply_polymorphic_base(metafunction_context& context) -> void {
    if (leaves_type_copyable(context)) return;
    auto& program = context.state.program;
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    auto has_destructor = false;
    for (auto& member : declaration.members) {
        if (member.kind == declaration_kind::function &&
            member.access == access_kind::default_access) {
            member.access = access_kind::public_access;
        }
        if (is_copy_or_move(member)) {
            member_error(diagnostics, declaration, metafunction_name::polymorphic_base, member,
                         "polymorphic-base-copy-or-move",
                         "polymorphic base types may not copy or move; consider a virtual "
                         "clone() instead");
        }
        if (member.special_member != ir_declaration::special_member_kind::destructor) continue;
        has_destructor = true;
        const auto is_protected = member.access == access_kind::protected_access;
        if (member.access == access_kind::private_access ||
            is_virtual_function(member) == is_protected) {
            member_error(diagnostics, declaration, metafunction_name::polymorphic_base, member,
                         "polymorphic-base-destructor",
                         "a polymorphic base type destructor must be public and virtual, or "
                         "protected and nonvirtual");
        }
    }
    if (!has_destructor) add_member(program, declaration, make_virtual_destructor(declaration));
}

auto apply_sealed(metafunction_context& context) -> void {
    const auto& type = context.type;
    if (!has_metafunction(type, metafunction_name::polymorphic_base) && !has_metafunction(type, metafunction_name::interface)) {
        context.state.diagnostics.push_back({
            "sealed-not-polymorphic", diagnostic_severity::error, type.span,
            "a @sealed type must also be @polymorphic_base or @interface"});
    }
    if (!type.template_parameters.empty()) {
        context.state.diagnostics.push_back({
            "sealed-template", diagnostic_severity::error, type.span,
            "a @sealed type cannot be a template"});
    }
    // A friend declaration cannot name a nested type declared after the base.
    if (context.parent != nullptr && context.parent->kind == declaration_kind::type) {
        context.state.diagnostics.push_back({
            "sealed-scope", diagnostic_severity::error, type.span,
            "a @sealed type must be declared at namespace scope"});
    }
}

auto seal_hierarchies(ir_program& program, std::vector<diagnostic>& diagnostics) -> void {
    const auto outside_header = [&](const auto& self, const std::vector<ir_declaration>& declarations,
                                    const ir_declaration* parent) -> void {
        for (const auto& declaration : declarations) {
            self(self, declaration.members, &declaration);
            if (declaration.kind != declaration_kind::type) continue;
            for (const auto& member : declaration.members) {
                const auto* base = is_base_member(member)
                    ? find_type_declaration(program, declaration, parent, member.type) : nullptr;
                if (base == nullptr || !has_metafunction(*base, metafunction_name::sealed) ||
                    declaration_path(program.included, *base).empty()) {
                    continue;
                }
                diagnostics.push_back({
                    sealed_derived_scope_code, diagnostic_severity::error, declaration.span,
                    "'" + declaration.name + "' derives from the @sealed type '" + base->name +
                        "' but is not declared in its header"});
            }
        }
    };
    if (!program.included.empty()) outside_header(outside_header, program.declarations, nullptr);
    auto sealed = std::vector<ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::type && has_metafunction(declaration, metafunction_name::sealed)) {
            sealed.push_back(&declaration);
        }
    });
    for (auto* base : sealed) {
        auto elsewhere = std::vector<const ir_declaration*>{};
        auto friends = std::string{};
        for (const auto* derived : sealed_derived_types(program, *base, elsewhere)) {
            // A class template is a friend through its template head.
            auto head = std::string{};
            for (const auto& parameter : derived->template_parameters) {
                head += (head.empty() ? "template<" : ", ") +
                    (parameter.is_type_parameter() ? std::string{"typename"}
                                                   : render_cpp1_type(parameter.type, nullptr)) +
                    (parameter.is_variadic ? "..." : "");
            }
            if (!head.empty()) head += "> ";
            friends += (friends.empty() ? "" : " ") + head + "friend " +
                (head.empty() ? "" : "struct ") + derived->name + ";";
            base->sum_cases.push_back(derived->symbol);
        }
        for (const auto* derived : elsewhere) {
            diagnostics.push_back({
                sealed_derived_scope_code, diagnostic_severity::error, derived->span,
                "'" + derived->name + "' derives from the @sealed type '" + base->name +
                    "' but is not declared in the same scope"});
        }
        if (friends.empty()) {
            diagnostics.push_back({
                "sealed-no-derived", diagnostic_severity::warning, base->span,
                "nothing derives from the @sealed type '" + base->name +
                    "' in this translation unit"});
        }
        auto last_constructor = base->members.begin();
        for (auto member = base->members.begin(); member != base->members.end(); ++member) {
            if (!is_constructor(*member)) continue;
            member->access = access_kind::private_access;
            last_constructor = member + 1;
        }
        if (friends.empty()) continue;
        auto member = ir_declaration{};
        member.kind = declaration_kind::function;
        member.name = "__cpp2_sealed_friends";
        member.scope = declaration_scope::type_scope;
        member.access = access_kind::private_access;
        member.span = base->span;
        member.is_generated = true;
        member.is_type_member = true;
        member.cpp1_text = std::move(friends);
        member.symbol = add_symbol(program, {
            invalid_symbol, member.name, member.kind, base->symbol, 0, member.type, member.span,
            true});
        base->members.insert(last_constructor, std::move(member));
    }
}

}
