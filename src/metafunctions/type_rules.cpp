#include "type_rules.hpp"

#include "../cpp1_text.hpp"
#include "../diagnostic_codes.hpp"
#include "../metafunction_names.hpp"
#include "generated_text.hpp"
#include "special_members.hpp"
#include "value_set.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace cppfrontier::reflection_detail {

namespace {

// The codes that this file reports in several places.
constexpr auto rule_of_zero_base_initializer_code = "rule-of-zero-base-initializer";
constexpr auto value_partially_copyable_code = "value-partially-copyable";

auto make_singleton_instance(const ir_declaration& type) -> ir_declaration {
    auto instance = ir_declaration{};
    instance.kind = declaration_kind::function;
    instance.name = "instance";
    instance.scope = declaration_scope::type_scope;
    instance.access = access_kind::public_access;
    instance.type = parse_type(type.name);
    instance.deduction = return_deduction::by_forwarding_typed;
    instance.is_static_function = true;
    instance.is_generated = true;
    instance.span = type.span;

    auto value = std::make_unique<statement>(statement_kind::declaration_statement);
    value->span = type.span;
    auto& declaration = value->as<statement::declaration_form>().declaration.emplace();
    declaration.name = "_instance";
    declaration.type = parse_type(type.name);
    declaration.initializer = parsed_expression{"()", {}};
    declaration.is_static = true;

    auto result = std::make_unique<statement>(statement_kind::return_statement);
    result->span = type.span;
    result->as<statement::expression_form>().text = parsed_expression{"_instance", {}};

    auto body = std::make_shared<function_body>();
    body->statements.push_back(std::move(value));
    body->statements.push_back(std::move(result));
    instance.function_statements = std::move(body);
    return instance;
}

auto validate_singleton(const ir_declaration& declaration, std::vector<diagnostic>& diagnostics)
    -> bool {
    auto valid = true;
    if (declaration.kind != declaration_kind::type) {
        diagnostics.push_back({
            "singleton-requires-type", diagnostic_severity::error, declaration.span,
            "'@singleton' can only be applied to a type declaration"});
        return false;
    }
    for (const auto& member : declaration.members) {
        if (is_cpp2_constructor(member)) {
            member_error(diagnostics, declaration, metafunction_name::singleton, member, "singleton-constructor",
                         "a '@singleton' type must not have a user-written constructor");
            valid = false;
        }
        // As upstream, a singleton is also `@noncopyable` and `@encapsulated`.
        if (is_copy_or_move(member) && !is_constructor(member)) {
            member_error(diagnostics, declaration, metafunction_name::singleton, member, "singleton-copy-or-move",
                         "a '@singleton' type must not have a copy or move assignment");
            valid = false;
        }
        if (is_data_member(member) && member.access == access_kind::public_access) {
            member_error(diagnostics, declaration, metafunction_name::singleton, member, "singleton-public-data",
                         "a '@singleton' type must not have public data members");
            valid = false;
        }
        if (is_data_member(member) && member.body.empty()) {
            member_error(diagnostics, declaration, metafunction_name::singleton, member,
                         "singleton-member-initializer",
                         "a '@singleton' data member must have a default initializer");
            valid = false;
        }
    }
    return valid;
}

// Generates a missing `(out this, that)` constructor. Returns false if the type
// declares only more specific copy or move functions.
auto make_copyable(metafunction_context& context) -> bool {
    auto& program = context.state.program;
    auto& declaration = context.type;
    const auto name = context.name;
    auto& diagnostics = context.state.diagnostics;
    if (deletes_copy(declaration, name, diagnostics)) return false;
    const auto declared = declared_value_set_of(declaration);
    // A written move function keeps `(out this, that)` from generating the copy assignment.
    if (const auto* move = declared.move_constructor ? declared.move_constructor
                                                     : declared.move_assignment;
        declared.copy_constructor && !declared.copy_assignment && move != nullptr) {
        if (!move->generated_by.empty()) {
            combination_error(diagnostics, declaration, name, *move);
            return false;
        }
        diagnostics.push_back({
            value_partially_copyable_code, diagnostic_severity::error, declaration.span,
            "this type is not copy assignable - when you provide (out this, that) and "
            "a move operator= signature, you must also provide the copy assignment "
            "(inout this, that)"});
        return false;
    }
    if (declared.copy_constructor) return true;
    if (declared.move_constructor || declared.copy_assignment || declared.move_assignment) {
        diagnostics.push_back({
            value_partially_copyable_code, diagnostic_severity::error, declaration.span,
            "this type is partially copyable/movable - when you provide any of the "
            "more-specific operator= signatures, you must also provide the one with "
            "the general signature (out this, that); alternatively, consider removing "
            "all the operator= functions and let them all be generated for you with "
            "default memberwise semantics"});
        return false;
    }
    auto copy = make_copy_constructor(declaration);
    copy.member_initializers.clear();
    copy.is_generated = true;
    add_member(program, declaration, std::move(copy));
    return true;
}

}

auto apply_singleton(metafunction_context& context) -> void {
    auto& program = context.state.program;
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    if (!validate_singleton(declaration, diagnostics)) return;
    if (std::none_of(declaration.members.begin(), declaration.members.end(),
                     [](const ir_declaration& member) {
                         return member.special_member ==
                             ir_declaration::special_member_kind::default_constructor;
                     })) {
        auto constructor = make_default_constructor(declaration);
        add_member(program, declaration, std::move(constructor));
    }
    add_member(program, declaration, make_singleton_instance(declaration));
    add_deleted_copy_members(program, declaration);
}

auto apply_struct(metafunction_context& context) -> void {
    // `noforward` is upstream's option for GCC 10, which changes nothing here.
    if (const auto& arguments = context.use().arguments;
        !arguments.empty() && arguments.front().text != "noforward") {
        context.state.diagnostics.push_back({
            metafunction_argument_code, diagnostic_severity::error, context.argument_span(),
            "the argument of '@struct' can only be 'noforward', not '" +
                arguments.front().text + "'"});
    }
    context.lower(member_generation::memberwise);
    auto& program = context.state.program;
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    for (auto& member : declaration.members) {
        if (member.access == access_kind::private_access ||
            member.access == access_kind::protected_access) {
            member_error(diagnostics, declaration, metafunction_name::struct_type, member, "struct-member-access",
                         "all struct members must be public");
        }
        if (member.special_member != ir_declaration::special_member_kind::none) {
            member_error(diagnostics, declaration, metafunction_name::struct_type, member, "struct-operator-assign",
                         "a struct may not have a user-defined operator=");
        }
        if (is_virtual_function(member)) {
            member_error(diagnostics, declaration, metafunction_name::struct_type, member, "struct-virtual-function",
                         "a struct may not have a virtual function");
        }
        member.access = access_kind::public_access;
    }
    // A struct with a base gets a memberwise constructor, which initializes the
    // base from its initializer or by default, as an aggregate would
    // copy-list-initialize the base and so reject an explicit constructor.
    // Otherwise the struct is an aggregate, unless a later metafunction
    // generates its copy and move members (`add_memberwise_constructor`).
    if (std::any_of(declaration.members.begin(), declaration.members.end(), is_base_member)) {
        add_memberwise_constructor(program, declaration);
    }
}

auto apply_copyable(metafunction_context& context) -> void { static_cast<void>(make_copyable(context)); }

auto apply_basic_value(metafunction_context& context) -> void {
    auto& program = context.state.program;
    auto& declaration = context.type;
    const auto name = context.name;
    auto& diagnostics = context.state.diagnostics;
    for (const auto& member : declaration.members) {
        if (member.kind != declaration_kind::function) continue;
        if (member.access == access_kind::protected_access || is_virtual_function(member)) {
            member_error(diagnostics, declaration, name, member, "value-protected-or-virtual",
                         "a value type may not have a protected or virtual function");
        }
        const auto is_destructor =
            member.special_member == ir_declaration::special_member_kind::destructor;
        if ((is_destructor || is_default_constructor(member)) &&
            (member.access == access_kind::protected_access ||
             member.access == access_kind::private_access)) {
            member_error(diagnostics, declaration, name, member, "value-non-public-special-member",
                         std::string{"a value type may not have a non-public "} +
                             (is_destructor ? "destructor" : "default constructor"));
        }
    }
    if (!make_copyable(context)) return;
    if (!has_default_constructor(declaration)) {
        // Not `explicit`, so an array of values can be list-initialized. Its
        // empty body must initialize every member, as a user-written one must.
        auto constructor = make_defaulted_default_constructor(declaration);
        constructor.function_statements = std::make_shared<function_body>();
        add_member(program, declaration, std::move(constructor));
    }
}

auto apply_copy_constructible(metafunction_context& context) -> void {
    auto& program = context.state.program;
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    if (deletes_copy(declaration, metafunction_name::copy_constructible, diagnostics)) return;
    const auto has_copy = std::any_of(declaration.members.begin(), declaration.members.end(),
        is_copy_constructor);
    const auto has_move = std::any_of(declaration.members.begin(), declaration.members.end(),
        is_move_constructor);
    if (!has_copy && has_move) {
        diagnostics.push_back({
            "copy-constructible-partial", diagnostic_severity::error, declaration.span,
            "this type is partially copy/move constructible - when you provide the "
            "(out this, move that) operator= signature, you must also provide the one "
            "with the general signature (out this, that)"});
        return;
    }
    if (has_copy || has_move) return;
    auto copy = make_copy_constructor(declaration);
    auto move = make_move_constructor(declaration);
    add_member(program, declaration, std::move(copy));
    add_member(program, declaration, std::move(move));
}

auto apply_cpp1_rule_of_zero(metafunction_context& context) -> void {
    context.lower(member_generation::initialization);
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    for (const auto& member : declaration.members) {
        using kind = ir_declaration::special_member_kind;
        if (is_copy_or_move(member) || member.special_member == kind::destructor ||
            member.special_member == kind::deleted_copy_constructor ||
            member.special_member == kind::deleted_copy_assignment) {
            member_error(diagnostics, declaration, metafunction_name::cpp1_rule_of_zero, member,
                         "rule-of-zero-special-member",
                         "the rule of zero requires no copy/move/destructor functions");
        }
    }
    // Without a constructor, Cpp1's default constructor value-initializes each base.
    if (std::any_of(declaration.members.begin(), declaration.members.end(),
                    [](const auto& member) { return is_constructor(member); })) {
        return;
    }
    for (const auto& member : declaration.members) {
        auto value = std::string{};
        for (const auto character : member.body.source()) {
            if (!std::isspace(static_cast<unsigned char>(character))) value += character;
        }
        if (is_base_member(member) && !value.empty() && value != "()") {
            diagnostics.push_back({
                rule_of_zero_base_initializer_code, diagnostic_severity::error, member.span,
                "a @cpp1_rule_of_zero type without a constructor leaves its bases to Cpp1's "
                "default constructor, which ignores the initializer of 'this: " +
                    member.type.text + "' - write 'operator=: (out this)' to use it"});
        }
        // A data member before a base is initialized in its helper base, which
        // sees none of the type's members.
        if (member.base_helper.empty()) continue;
        const auto& tokens = member.body.tree().tokens;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            const auto& name = tokens[index].text;
            if (index > 0 && (tokens[index - 1].text == "." || tokens[index - 1].text == ".." ||
                              tokens[index - 1].text == "::")) {
                continue;
            }
            if (name != "this" && std::none_of(declaration.members.begin(),
                    declaration.members.end(),
                    [&](const auto& other) { return other.name == name; })) {
                continue;
            }
            diagnostics.push_back({
                rule_of_zero_base_initializer_code, diagnostic_severity::error, member.span,
                "a @cpp1_rule_of_zero type without a constructor initializes '" + member.name +
                    "', declared before a base, in a base of its own, whose initializer "
                    "cannot name '" + std::string{name} + "' of the type - write "
                    "'operator=: (out this)' to initialize it there"});
            break;
        }
    }
}

auto apply_linear(metafunction_context& context) -> void {
    if (leaves_type_copyable(context)) return;
    auto& program = context.state.program;
    auto& declaration = context.type;
    const auto& experiments = context.state.experiments;
    auto& diagnostics = context.state.diagnostics;
    const auto declared = declared_value_set_of(declaration);
    if (const auto* use = metafunction_use_of(declaration, metafunction_name::linear);
        !use->arguments.empty() && !detail::message_text(use->arguments.front().text)) {
        diagnostics.push_back({
            metafunction_argument_code, diagnostic_severity::error, use->arguments.front().span,
            "the argument of '@linear' is the message for a value that is not consumed, a string "
            "literal without interpolations, as in '@linear<\"call close() instead\">'"});
    }
    for (const auto* copy : {declared.copy_constructor, declared.copy_assignment}) {
        if (copy == nullptr) continue;
        member_error(diagnostics, declaration, metafunction_name::linear, *copy, "linear-copy",
                     "a @linear type cannot be copied: operator= must take 'move that', not "
                     "'that'");
    }
    const auto writes_constructor = std::ranges::any_of(declaration.members,
        [](const ir_declaration& member) { return is_constructor(member); });
    if (declared.move_constructor == nullptr) {
        add_generated_members(program, declaration, "operator=: (out this, move that) = { }",
                              experiments, diagnostics);
    }
    if (declared.move_assignment == nullptr) {
        add_generated_members(program, declaration, "operator=: (inout this, move that) = { }",
                              experiments, diagnostics);
    }
    if (!writes_constructor) {
        add_member(program, declaration, make_defaulted_default_constructor(declaration));
    }
    add_deleted_copy_members(program, declaration);
}

auto apply_noncopyable(metafunction_context& context) -> void {
    if (leaves_type_copyable(context)) return;
    auto& program = context.state.program;
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    auto valid = true;
    for (const auto& member : declaration.members) {
        if (is_copy_or_move(member)) {
            member_error(diagnostics, declaration, metafunction_name::noncopyable, member,
                         "noncopyable-copy-or-move",
                         "a @noncopyable type must not have operator= with this and that "
                         "parameters");
            valid = false;
        }
    }
    if (valid) add_deleted_copy_members(program, declaration);
}

auto apply_encapsulated(metafunction_context& context) -> void {
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    for (const auto& member : declaration.members) {
        if (is_data_member(member) && member.access == access_kind::public_access) {
            member_error(diagnostics, declaration, metafunction_name::encapsulated, member,
                         "encapsulated-public-data",
                         "an @encapsulated type must not have public data members");
        }
    }
}

}
