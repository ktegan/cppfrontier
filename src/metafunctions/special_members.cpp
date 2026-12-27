#include "special_members.hpp"

#include "../diagnostic_codes.hpp"
#include "../generated_members.hpp"
#include "../metafunction_names.hpp"
#include "generated_text.hpp"
#include "type_lookup.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

namespace cppfrontier::reflection_detail {

namespace {

constexpr auto operator_assignment_this_code = "operator-assignment-this";

auto value_set_constructor_kind(const ir_declaration& input)
    -> ir_declaration::special_member_kind {
    if (!is_value_set_constructor(input)) {
        return ir_declaration::special_member_kind::none;
    }
    if (input.parameters.size() == 1) {
        return ir_declaration::special_member_kind::user_default_constructor;
    }
    if (const auto* that = that_parameter(input); that != nullptr && input.parameters.size() == 2) {
        return that->passing == passing_style::move
            ? ir_declaration::special_member_kind::move_constructor
            : ir_declaration::special_member_kind::copy_constructor;
    }
    return ir_declaration::special_member_kind::converting_constructor;
}

auto value_set_assignment_kind(const ir_declaration& input)
    -> ir_declaration::special_member_kind {
    if (!is_value_set_assignment(input)) return ir_declaration::special_member_kind::none;
    if (input.parameters.size() != 2 || that_parameter(input) == nullptr) {
        return ir_declaration::special_member_kind::converting_assignment;
    }
    return input.parameters[1].passing == passing_style::move
        ? ir_declaration::special_member_kind::move_assignment
        : ir_declaration::special_member_kind::copy_assignment;
}

auto has_invalid_this_receiver(const ir_declaration& input) -> bool {
    const auto* value = input.kind == declaration_kind::function ? receiver(input) : nullptr;
    return value != nullptr && value->passing != passing_style::in &&
        value->passing != passing_style::inout && value->passing != passing_style::out &&
        value->passing != passing_style::move;
}

// Marks an `operator=` member of `type` as a constructor, an assignment, or a
// destructor, and rejects malformed receivers. A member already marked, such
// as a generated one, is kept.
auto classify_special_member(const ir_program& program, const ir_declaration* parent,
                             const ir_declaration& type, ir_declaration& member,
                             std::vector<diagnostic>& diagnostics) -> void {
    using kind = ir_declaration::special_member_kind;
    if (member.kind == declaration_kind::function && member.name == "operator=" &&
        !member.is_generated) {
        const auto form = return_form_of(member);
        if (form != return_form::implicit_void && form != return_form::implicit_deduced) {
            diagnostics.push_back({
                "operator-assignment-return", diagnostic_severity::error, member.span,
                "'operator=' may not have a declared return type"});
        }
        // types.md: `operator=` sets the value of `this`, so `this` is not `in`.
        if (receiver(member) == nullptr) {
            diagnostics.push_back({
                operator_assignment_this_code, diagnostic_severity::error, member.span,
                "an 'operator=' function in a type must have a 'this' parameter: 'out this' "
                "for a constructor, 'inout this' for an assignment, or 'move this' for a "
                "destructor"});
        }
        else if (const auto* self = receiver(member); self->passing == passing_style::in) {
            diagnostics.push_back({
                operator_assignment_this_code, diagnostic_severity::error, self->name_span,
                "an 'operator=' function's 'this' parameter must be inout, out, or move"});
        }
        // types.md: the parameter after `this` of the type's own type is `that`.
        if (const auto* self = receiver(member); self != nullptr && member.parameters.size() >= 2) {
            const auto& second = member.parameters[1];
            if (second.name != "that" && names_own_type(program, type, parent, second.type)) {
                diagnostics.push_back({
                    "operator-assignment-that", diagnostic_severity::error, second.name_span,
                    "an 'operator=' parameter of its own type '" + type.name +
                    "' after 'this' must be named 'that'"});
            }
        }
        if (member.body.source() == "default") {
            diagnostics.push_back({
                "operator-assignment-default", diagnostic_severity::error, member.span,
                "Cpp2 has no '= default' - an 'operator=' with the body '= { }' is memberwise "
                "by default"});
        }
    }
    if (member.special_member == kind::none) {
        const auto constructor_kind = value_set_constructor_kind(member);
        const auto assignment_kind = value_set_assignment_kind(member);
        if (constructor_kind != kind::none || assignment_kind != kind::none ||
            that_parameter(member) != nullptr) {
            member.special_member_owner = type.name;
        }
        if (constructor_kind != kind::none) {
            member.special_member = constructor_kind;
            if (constructor_kind != kind::converting_constructor) member.name = type.name;
        }
        else if (assignment_kind != kind::none) {
            member.special_member = assignment_kind;
        }
        else if (is_destructor(member)) {
            member.special_member_owner = type.name;
            member.special_member = kind::destructor;
            if (member.parameters.size() != 1) {
                diagnostics.push_back({
                    "invalid-destructor-parameters", diagnostic_severity::error, member.span,
                    "a destructor may not have parameters other than 'this'"});
            }
            if (!member.template_parameters.empty()) {
                diagnostics.push_back({
                    "destructor-template", diagnostic_severity::error, member.span,
                    "a destructor may not have template parameters"});
            }
        }
    }
    if (is_constructor(member)) member.owner_template_parameters = type.template_parameters;
    if (const auto* self = receiver(member); self != nullptr && is_constructor(member) &&
        self->this_specifier != virtual_specifier::none) {
        diagnostics.push_back({
            "virtual-constructor", diagnostic_severity::error, member.span,
            "a constructor may not be declared virtual, override, or final"});
    }
    if (member.kind == declaration_kind::function &&
        has_receiver(member, passing_style::out) && !is_constructor(member)) {
        diagnostics.push_back({
            "invalid-constructor-name", diagnostic_severity::error, member.span,
            "a function with an 'out this' parameter must be named 'operator='"});
    }
    if (has_invalid_this_receiver(member)) {
        diagnostics.push_back({
            "invalid-this-passing-style", diagnostic_severity::error, receiver(member)->name_span,
            "a 'this' parameter must be in, inout, out, or move"});
    }
}

// What the generated `member` is, for a diagnostic.
auto generated_member_description(const ir_declaration& member) -> std::string {
    using kind = ir_declaration::special_member_kind;
    switch (member.special_member) {
    case kind::default_constructor:
    case kind::defaulted_default_constructor:
    case kind::user_default_constructor: return "a default constructor";
    case kind::copy_constructor: return "a copy constructor";
    case kind::move_constructor: return "a move constructor";
    case kind::converting_constructor: return "a constructor";
    case kind::copy_assignment: return "a copy assignment";
    case kind::move_assignment: return "a move assignment";
    case kind::converting_assignment: return "an assignment";
    case kind::destructor: return "a destructor";
    case kind::deleted_copy_constructor: return "a deleted copy constructor";
    case kind::deleted_copy_assignment: return "a deleted copy assignment";
    case kind::none: break;
    }
    return "'" + member.name + "'";
}

auto has_assignment_with_that(const ir_declaration& declaration) -> bool {
    return std::any_of(declaration.members.begin(), declaration.members.end(),
        [](const ir_declaration& member) {
            return is_assignment_with_that(member);
        });
}

auto make_deleted_copy_members(const ir_declaration& type)
    -> std::pair<ir_declaration, ir_declaration> {
    auto constructor = ir_declaration{};
    constructor.kind = declaration_kind::function;
    constructor.name = type.name;
    constructor.scope = declaration_scope::type_scope;
    constructor.access = access_kind::public_access;
    constructor.span = type.span;
    constructor.special_member = ir_declaration::special_member_kind::deleted_copy_constructor;
    constructor.special_member_owner = type.name;

    auto assignment = ir_declaration{};
    assignment.kind = declaration_kind::function;
    assignment.name = "operator=";
    assignment.scope = declaration_scope::type_scope;
    assignment.access = access_kind::public_access;
    assignment.span = type.span;
    assignment.special_member = ir_declaration::special_member_kind::deleted_copy_assignment;
    assignment.special_member_owner = type.name;
    return {std::move(constructor), std::move(assignment)};
}

auto is_noncopyable(const ir_declaration& type) -> bool {
    return std::any_of(type.members.begin(), type.members.end(),
        [](const ir_declaration& member) {
            return member.special_member ==
                ir_declaration::special_member_kind::deleted_copy_constructor;
        });
}

}

auto is_base_member(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::object && member.name == "this";
}

auto is_instance_object(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::object && member.alias.empty() && !member.is_lazy;
}

auto is_data_member(const ir_declaration& member) -> bool {
    return is_instance_object(member) && !is_base_member(member);
}

auto base_type(const ir_declaration& member) -> const std::string& {
    return member.base_helper.empty() ? member.type.text : member.base_helper;
}

auto is_value_type(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::type &&
        std::ranges::any_of(declaration.metafunctions, [](const std::string& name) {
            return name == metafunction_name::value || name == metafunction_name::basic_value ||
                name == metafunction_name::weakly_ordered_value || name == metafunction_name::partially_ordered_value;
        }, &metafunction_use::name);
}

auto classify_special_members(const ir_program& program, const ir_declaration* parent,
                              ir_declaration& type, std::vector<diagnostic>& diagnostics)
    -> void {
    for (auto& member : type.members) {
        classify_special_member(program, parent, type, member, diagnostics);
    }
}

auto combination_error(std::vector<diagnostic>& diagnostics, const ir_declaration& type,
                       std::string_view metafunction, const ir_declaration& member) -> void {
    const auto combination = "'@" + std::string{metafunction} + "' cannot follow '@" +
        member.generated_by + "', which generates ";
    if (std::any_of(diagnostics.begin(), diagnostics.end(), [&](const diagnostic& value) {
            return value.code == metafunction_combination_code &&
                value.span.begin.line == type.span.begin.line &&
                value.span.begin.column == type.span.begin.column &&
                value.message.starts_with(combination);
        })) {
        return;
    }
    diagnostics.push_back({metafunction_combination_code, diagnostic_severity::error, type.span,
                           combination + generated_member_description(member)});
}

auto member_error(std::vector<diagnostic>& diagnostics, const ir_declaration& type,
                  std::string_view metafunction, const ir_declaration& member, std::string code,
                  std::string message) -> void {
    if (!member.generated_by.empty()) {
        combination_error(diagnostics, type, metafunction, member);
        return;
    }
    diagnostics.push_back({std::move(code), diagnostic_severity::error, member.span,
                           std::move(message)});
}

auto is_copy_or_move(const ir_declaration& member) -> bool {
    return (is_constructor(member) || is_assignment(member)) && that_parameter(member) != nullptr;
}

auto is_assignment_with_that(const ir_declaration& declaration) -> bool {
    return is_assignment(declaration) && that_parameter(declaration) != nullptr &&
        (declaration.parameters[1].passing == passing_style::in ||
         declaration.parameters[1].passing == passing_style::move);
}

auto is_copy_constructor(const ir_declaration& declaration) -> bool {
    return declaration.special_member ==
        ir_declaration::special_member_kind::copy_constructor;
}

auto is_move_constructor(const ir_declaration& declaration) -> bool {
    return declaration.special_member ==
        ir_declaration::special_member_kind::move_constructor;
}

auto is_virtual_function(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::function && !member.parameters.empty() &&
        member.parameters.front().this_specifier != virtual_specifier::none;
}

auto is_polymorphic(const ir_declaration& type) -> bool {
    return std::any_of(type.members.begin(), type.members.end(), [](const auto& member) {
        return member.name == "this" || is_virtual_function(member);
    });
}

auto declares_from_that(const ir_declaration& type, ir_declaration::special_member_kind special,
                        passing_style receiver, passing_style from) -> bool {
    return std::ranges::any_of(type.members, [&](const ir_declaration& other) {
        const auto* that = that_parameter(other);
        return that != nullptr && other.parameters.size() == 2 &&
            (other.special_member == special ||
             (is_special_operator(other, receiver) && that->passing == from));
    });
}

auto has_assignment(const ir_declaration& declaration) -> bool {
    return std::any_of(declaration.members.begin(), declaration.members.end(),
        [](const ir_declaration& member) {
            return is_assignment(member) && member.parameters.size() > 1;
        });
}

auto make_copy_assignment(const ir_declaration& declaration) -> ir_declaration {
    auto assignment = ir_declaration{};
    assignment.kind = declaration_kind::function;
    assignment.name = "operator=";
    assignment.type = parse_type(declaration.name + "&");
    assignment.scope = declaration_scope::type_scope;
    assignment.span = declaration.span;
    assignment.special_member =
        ir_declaration::special_member_kind::copy_assignment;
    assignment.special_member_owner = declaration.name;
    assignment.is_generated = true;
    assignment.parameters = {
        parameter{passing_style::inout, parse_type(declaration.name), "this"},
        parameter{passing_style::in, parse_type(declaration.name), "that"},
    };
    auto body = std::string{"{ "};
    for (const auto& member : declaration.members) {
        if (!is_data_member(member)) continue;
        body += cpp1_identifier(member.name) + " = that." + cpp1_identifier(member.name) + "; ";
    }
    body += "}";
    assignment.cpp1_body = std::move(body);
    return assignment;
}

auto is_cpp2_constructor(const ir_declaration& declaration) -> bool {
    return declaration.special_member ==
        ir_declaration::special_member_kind::user_default_constructor ||
        declaration.special_member == ir_declaration::special_member_kind::copy_constructor ||
        declaration.special_member == ir_declaration::special_member_kind::move_constructor ||
        declaration.special_member ==
            ir_declaration::special_member_kind::converting_constructor;
}

auto has_constructor_with_that(const ir_declaration& declaration) -> bool {
    return std::any_of(declaration.members.begin(), declaration.members.end(),
        [](const ir_declaration& member) {
            return member.special_member ==
                    ir_declaration::special_member_kind::copy_constructor ||
                member.special_member ==
                    ir_declaration::special_member_kind::move_constructor;
        });
}

auto make_default_constructor(const ir_declaration& type) -> ir_declaration {
    auto constructor = ir_declaration{};
    constructor.kind = declaration_kind::function;
    constructor.name = type.name;
    constructor.scope = declaration_scope::type_scope;
    constructor.access = access_kind::private_access;
    constructor.span = type.span;
    constructor.parameters = {
        parameter{passing_style::out, parse_type(type.name), "this"},
    };
    constructor.special_member = ir_declaration::special_member_kind::default_constructor;
    constructor.special_member_owner = type.name;
    return constructor;
}

auto make_defaulted_default_constructor(const ir_declaration& type) -> ir_declaration {
    auto constructor = ir_declaration{};
    constructor.kind = declaration_kind::function;
    constructor.name = type.name;
    constructor.scope = declaration_scope::type_scope;
    constructor.access = access_kind::public_access;
    constructor.span = type.span;
    constructor.special_member =
        ir_declaration::special_member_kind::defaulted_default_constructor;
    constructor.special_member_owner = type.name;
    return constructor;
}

auto make_copy_constructor(const ir_declaration& type) -> ir_declaration {
    auto constructor = ir_declaration{};
    constructor.kind = declaration_kind::function;
    constructor.name = type.name;
    constructor.scope = declaration_scope::type_scope;
    constructor.access = access_kind::public_access;
    constructor.span = type.span;
    constructor.parameters = {
        parameter{passing_style::out, parse_type(type.name), "this"},
        parameter{passing_style::in, parse_type(type.name), "that"},
    };
    constructor.special_member = ir_declaration::special_member_kind::copy_constructor;
    constructor.special_member_owner = type.name;
    for (const auto& member : type.members) {
        if (!is_data_member(member)) continue;
        constructor.member_initializers.push_back({member.name, "that." + cpp1_identifier(member.name)});
    }
    return constructor;
}

auto make_move_constructor(const ir_declaration& type) -> ir_declaration {
    auto constructor = ir_declaration{};
    constructor.kind = declaration_kind::function;
    constructor.name = type.name;
    constructor.scope = declaration_scope::type_scope;
    constructor.access = access_kind::public_access;
    constructor.span = type.span;
    constructor.parameters = {
        parameter{passing_style::out, parse_type(type.name), "this"},
        parameter{passing_style::move, parse_type(type.name), "that"},
    };
    constructor.special_member = ir_declaration::special_member_kind::move_constructor;
    constructor.special_member_owner = type.name;
    for (const auto& member : type.members) {
        if (!is_data_member(member)) continue;
        constructor.member_initializers.push_back(
            {member.name, "cpp2::move(that)." + cpp1_identifier(member.name)});
    }
    return constructor;
}

auto add_deleted_copy_members(ir_program& program, ir_declaration& type) -> void {
    if (is_noncopyable(type)) return;
    auto [copy_constructor, copy_assignment] = make_deleted_copy_members(type);
    add_member(program, type, std::move(copy_constructor));
    add_member(program, type, std::move(copy_assignment));
}

auto apply_implicit_special_members(ir_program& program, ir_declaration& declaration) -> void {
    if (declaration.kind != declaration_kind::type || !declaration.alias.empty() ||
        has_metafunction(declaration, metafunction_name::singleton)) {
        return;
    }
    const auto has_non_default_constructor = std::any_of(
        declaration.members.begin(), declaration.members.end(),
        [](const ir_declaration& member) {
            return is_constructor(member) && member.special_member !=
                ir_declaration::special_member_kind::deleted_copy_constructor;
        });
    if (!has_non_default_constructor) {
        auto constructor = make_defaulted_default_constructor(declaration);
        add_member(program, declaration, std::move(constructor));
    }
    if (!has_constructor_with_that(declaration) && !is_noncopyable(declaration)) {
        auto [copy_constructor, copy_assignment] = make_deleted_copy_members(declaration);
        add_member(program, declaration, std::move(copy_constructor));
        if (has_assignment_with_that(declaration)) return;
        add_member(program, declaration, std::move(copy_assignment));
    }
}

auto mark_postfix_counterparts(ir_declaration& type) -> void {
    const auto noncopyable = is_noncopyable(type);
    for (auto& member : type.members) {
        member.omits_postfix = noncopyable &&
            (member.name == "operator++" || member.name == "operator--");
    }
}

auto is_default_constructor(const ir_declaration& member) -> bool {
    const auto& parameters = member.parameters;
    return (member.special_member ==
                ir_declaration::special_member_kind::converting_constructor &&
            std::all_of(parameters.begin() + 1, parameters.end(),
                [](const parameter& value) {
                    return !value.default_value.empty() || value.is_variadic;
                })) ||
        member.special_member ==
            ir_declaration::special_member_kind::user_default_constructor ||
        member.special_member ==
            ir_declaration::special_member_kind::default_constructor ||
        member.special_member ==
            ir_declaration::special_member_kind::defaulted_default_constructor;
}

auto has_default_constructor(const ir_declaration& declaration) -> bool {
    return std::any_of(declaration.members.begin(), declaration.members.end(),
                       is_default_constructor);
}

auto mark_zero_argument_constructors(ir_declaration& type) -> void {
    const auto alone = std::ranges::count_if(type.members, is_default_constructor) == 1;
    for (auto& member : type.members) {
        member.has_zero_argument_constructor = alone && is_explicit_constructor(member) &&
            member.parameters.size() >= 2 && !member.parameters[1].is_variadic &&
            !member.parameters[1].default_value.empty();
    }
}

auto add_memberwise_constructor(ir_program& program, ir_declaration& declaration) -> void {
    auto constructor = ir_declaration{};
    constructor.kind = declaration_kind::function;
    constructor.name = declaration.name;
    constructor.scope = declaration_scope::type_scope;
    constructor.access = access_kind::public_access;
    constructor.span = declaration.span;
    constructor.special_member = ir_declaration::special_member_kind::converting_constructor;
    constructor.special_member_owner = declaration.name;
    constructor.is_generated = true;
    constructor.parameters = {parameter{passing_style::out, parse_type(declaration.name), "this"}};
    constructor.parameters.front().is_implicit = true;
    auto body = std::make_shared<function_body>();
    auto has_all_initializers = true;
    for (const auto& member : declaration.members) {
        if (!is_data_member(member)) continue;
        has_all_initializers = has_all_initializers && !member.body.empty();
        // A `forward` parameter is not const; it passes along its argument's constness.
        const auto* value_type = &member.type;
        while (value_type->kind == type_kind::constant && !value_type->children.empty()) {
            value_type = &value_type->children.front();
        }
        constructor.parameters.push_back({passing_style::forward, *value_type, member.name + "_"});
        auto& assignment = body->statements.emplace_back(
            std::make_unique<statement>(statement_kind::expression));
        assignment->span = declaration.span;
        assignment->as<statement::expression_form>().text =
            parsed_expression{"this." + code_name(member.name) + " = forward " + member.name + "_", {}};
    }
    if (constructor.parameters.size() == 1) return;
    constructor.function_statements = std::move(body);
    add_member(program, declaration, std::move(constructor));
    if (has_all_initializers && !has_default_constructor(declaration)) {
        add_member(program, declaration, make_defaulted_default_constructor(declaration));
    }
}

auto deletes_copy(const ir_declaration& type, std::string_view name,
                  std::vector<diagnostic>& diagnostics) -> bool {
    for (const auto& member : type.members) {
        if (member.special_member == ir_declaration::special_member_kind::deleted_copy_constructor ||
            member.special_member == ir_declaration::special_member_kind::deleted_copy_assignment) {
            member_error(diagnostics, type, name, member, "value-deleted-copy",
                         "a copyable type cannot delete its copy functions");
            return true;
        }
    }
    return false;
}

auto add_generated_members(ir_program& program, ir_declaration& type, const std::string& text,
                           const experiment_set& experiments,
                           std::vector<diagnostic>& diagnostics) -> void {
    auto parsed = parse_generated_members(text, type, program, type.span, experiments);
    if (!parsed.error.empty()) {
        diagnostics.push_back({"metafunction-generated-code", diagnostic_severity::error,
                               type.span, internal_error_message("a metafunction generated code that is not valid "
                                                          "Cpp2 (" + parsed.error + ")") + ":\n" + text});
        return;
    }
    auto printed = ir_declaration::print_data::generated_member{text, std::nullopt, {}};
    for (auto& member : parsed.members) {
        classify_special_member(program, nullptr, type, member, diagnostics);
        printed.symbols.push_back(member.symbol);
        type.members.push_back(std::move(member));
    }
    if (type.printed) type.printed->generated.push_back(std::move(printed));
}

auto make_virtual_destructor(const ir_declaration& type) -> ir_declaration {
    auto destructor = ir_declaration{};
    destructor.kind = declaration_kind::function;
    destructor.name = "operator=";
    destructor.scope = declaration_scope::type_scope;
    destructor.access = access_kind::public_access;
    // At the type's end, so the Cpp1 line numbers continue past its members.
    destructor.span = {type.span.end, type.span.end};
    destructor.is_generated = true;
    auto this_parameter = parameter{passing_style::move, parse_type(type.name), "this"};
    this_parameter.this_specifier = virtual_specifier::virtual_function;
    destructor.parameters = {std::move(this_parameter)};
    destructor.special_member = ir_declaration::special_member_kind::destructor;
    destructor.special_member_owner = type.name;
    destructor.cpp1_text = "virtual ~" + cpp1_identifier(type.name) + "() noexcept = default;";
    return destructor;
}

auto add_virtual_destructor(ir_program& program, ir_declaration& declaration,
                            bool cpp1_copies) -> void {
    if (declaration.kind != declaration_kind::type || !declaration.alias.empty() ||
        declaration.is_final || std::ranges::none_of(declaration.members, is_virtual_function)) {
        return;
    }
    const auto existing = std::ranges::find_if(declaration.members,
        [](const ir_declaration& member) {
            return member.special_member == ir_declaration::special_member_kind::destructor;
        });
    if (existing != declaration.members.end()) {
        if (existing->is_generated && existing->cpp1_text.empty()) {
            existing->parameters.front().this_specifier = virtual_specifier::virtual_function;
        }
        return;
    }
    auto destructor = make_virtual_destructor(declaration);
    if (cpp1_copies) {
        const auto name = cpp1_identifier(declaration.name);
        if (std::ranges::none_of(declaration.members, is_constructor)) {
            destructor.cpp1_text += " " + name + "() = default;";
        }
        destructor.cpp1_text += " " + name + "(" + name + " const&) = default; " + name + "(" +
            name + "&&) = default; auto operator=(" + name + " const&) -> " + name +
            "& = default; auto operator=(" + name + "&&) -> " + name + "& = default;";
    }
    add_member(program, declaration, std::move(destructor));
}

auto mark_free_postfix_counterparts(ir_program& program) -> void {
    static const auto file_scope = ir_declaration{};
    const auto visit = [&](const auto& self, std::vector<ir_declaration>& declarations,
                           const ir_declaration& scope) -> void {
        for (auto& declaration : declarations) {
            if (declaration.kind == declaration_kind::namespace_node) {
                self(self, declaration.members, declaration);
                continue;
            }
            if (declaration.kind != declaration_kind::function ||
                (declaration.name != "operator++" && declaration.name != "operator--") ||
                declaration.parameters.size() != 1) {
                continue;
            }
            const auto* type = find_type_declaration(program, scope, &scope,
                                                     declaration.parameters.front().type);
            declaration.omits_postfix = type != nullptr && is_noncopyable(*type);
            declaration.postfix_if_copyable = type == nullptr &&
                declaration.template_parameters.empty() &&
                !declaration.parameters.front().type.is_wildcard();
        }
    };
    visit(visit, program.declarations, file_scope);
}

}
