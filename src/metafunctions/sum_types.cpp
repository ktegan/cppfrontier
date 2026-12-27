#include "sum_types.hpp"

#include "../cpp1_type_renderer.hpp"
#include "../diagnostic_codes.hpp"
#include "../metafunction_names.hpp"
#include "generated_text.hpp"
#include "ordering.hpp"
#include "special_members.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace cppfrontier::reflection_detail {
namespace {

constexpr auto union_alternative_type_code = "union-alternative-type";

}

auto apply_union(metafunction_context& context) -> void {
    auto& program = context.state.program;
    auto& declaration = context.type;
    const auto& experiments = context.state.experiments;
    auto& diagnostics = context.state.diagnostics;
    const auto error = [&](std::string code, source_span span, std::string message) {
        diagnostics.push_back({std::move(code), diagnostic_severity::error, span,
                               std::move(message)});
    };
    struct alternative final {
        std::string name;
        std::string type;
        // A template argument marks it as a type; see `template_argument_text`.
        bool dependent = false;
        // It holds `A | B` (experiment `type-operators`).
        bool type_operator = false;
        source_span span;
    };
    auto alternatives = std::vector<alternative>{};
    const auto first_diagnostic = diagnostics.size();
    std::erase_if(declaration.members, [&](const ir_declaration& member) {
        using kind = ir_declaration::special_member_kind;
        if (member.special_member != kind::none && member.special_member != kind::converting_constructor &&
            member.special_member != kind::converting_assignment) {
            member_error(diagnostics, declaration, metafunction_name::union_type, member, "union-special-member",
                         "a union generates its default, copy and move constructors and "
                         "assignments and its destructor, so it may not declare them");
        }
        if (!is_data_member(member)) return false;
        if (!member.generated_by.empty()) {
            combination_error(diagnostics, declaration, metafunction_name::union_type, member);
            return false;
        }
        // An alternative may not be named like a member the union generates
        // beside the accessors, which its accessors would clash with.
        if (member.name == "_storage" || member.name == "_discriminator" ||
            member.name == "_destroy" || member.name == "_take") {
            error(metafunction_reserved_name_code, member.span,
                  "in a '@union' type, the name '" + member.name + "' is reserved for use by "
                  "the '@union' implementation");
            return true;
        }
        if (member.name.starts_with("is_") || member.name.starts_with("set_")) {
            error("union-alternative-name", member.span,
                  "a union alternative's name cannot start with 'is_' or 'set_' - that could "
                  "cause user confusion with the 'is_alternative' and 'set_alternative' "
                  "generated functions");
        }
        if (member.access == access_kind::private_access ||
            member.access == access_kind::protected_access) {
            error("union-alternative-access", member.span,
                  "a union alternative cannot be protected or private");
        }
        if (member.symbol != invalid_symbol && program.symbols[member.symbol - 1].name == "_") {
            error("union-anonymous-alternative", member.span,
                  "a union alternative must have a name, which its accessors use");
        }
        if (!member.body.empty()) {
            error("union-alternative-initializer", member.span,
                  "a union alternative cannot have an initializer");
        }
        // An untyped object reaches a union only from a later `@enum`. Neither
        // is an alternative.
        if (member.type.is_wildcard()) {
            error(union_alternative_type_code, member.span, "a union alternative must have a type");
            return false;
        }
        if (member.type.kind == type_kind::constant) {
            error(union_alternative_type_code, member.span,
                  "a union alternative cannot be const, since setting it assigns it");
            return false;
        }
        if (std::any_of(alternatives.begin(), alternatives.end(),
                        [&](const alternative& other) { return other.name == member.name; })) {
            error("union-duplicate-alternative", member.span,
                  "'" + member.name + "' is already an alternative of " + declaration.name);
        }
        alternatives.push_back({member.name, member.type.text, is_dependent_name(member.type),
                                find_type_operator(member.type) != nullptr, member.span});
        declaration.held_types.push_back(member.type);
        return true;
    });
    if (alternatives.empty()) {
        if (diagnostics.size() == first_diagnostic) {
            error("union-empty", declaration.span, "a union must contain at least one alternative");
        }
        return;
    }
    auto sizes = std::string{};
    auto alignments = std::string{};
    // A type that holds a type operator is grouped where `*` applies to it,
    // and marked in a template argument.
    const auto grouped = [&](const alternative& alternative) {
        return alternative.type_operator ? "(" + alternative.type + ")" : alternative.type;
    };
    // `std::type_identity_t` makes each type a template argument, where any Cpp2
    // type can be written, as `*const char` cannot be in `sizeof(...)`.
    const auto identity_type = [&](const alternative& alternative) {
        return "std::type_identity_t<" +
            std::string{alternative.type_operator || alternative.dependent ? "type " : ""} +
            grouped(alternative) + ">";
    };
    for (const auto& alternative : alternatives) {
        const auto identity = "(" + identity_type(alternative) + ")";
        sizes += (sizes.empty() ? "sizeof" : ", sizeof") + identity;
        alignments += (alignments.empty() ? "alignof" : ", alignof") + identity;
    }
    const auto count = alternatives.size();
    auto text = "_storage: cpp2::aligned_storage<cpp2::max(" + sizes + "), cpp2::max(" +
        alignments + ")> = ();\n_discriminator: " +
        (count < std::numeric_limits<std::int8_t>::max() ? "i8"
             : count < std::numeric_limits<std::int16_t>::max() ? "i16" : "i32") + " = -1;\n";
    auto destroy = std::string{};
    auto value_set = std::string{};
    auto take = std::string{};
    for (std::size_t index = 0; index < count; ++index) {
        const auto& alternative = alternatives[index];
        const auto& [name, type, dependent, type_operator, span] = alternative;
        const auto value = std::to_string(index);
        const auto member = code_name(name);
        // `storage` points to the storage, where `construct_at` places a value;
        // `object` and `constant` to the alternative's object that it holds.
        const auto storage = "reinterpret_cast<*" + grouped(alternative) + ">(_storage&)";
        const auto object = "std::launder(" + storage + ")";
        const auto constant = "std::launder(reinterpret_cast<* const " + grouped(alternative) + ">(_storage&))";
        // Setting another alternative than the one held makes the new value
        // before it ends the old one, which the arguments may refer into.
        const auto set = [&](const std::string& parameter, const std::string& arguments,
                             const std::string& assigned) {
            return "set_" + name + ": (inout this, " + parameter + ") = {\nif is_" + name + "() { " + object +
                "* = " + assigned + "; }\nelse if _discriminator == -1 { std::construct_at(" + storage + ", " +
                arguments + "); }\nelse { _new := " + identity_type(alternative) + "(" + arguments +
                "); _destroy(); std::construct_at(" + storage + ", move _new); }\n_discriminator = " + value +
                ";\n}\n";
        };
        text += "is_" + name + ": (this) -> bool = _discriminator == " + value + ";\n" +
            member + ": (this) -> forward " + type + " pre(is_" + name + "()) = " + constant + "*;\n" +
            member + ": (inout this) -> forward " + type + " pre(is_" + name + "()) = " + object + "*;\n" +
            set("_value: " + type, "_value", "_value") +
            set("forward _args...: _", "forward _args...", identity_type(alternative) + "(forward _args...)");
        destroy += "if _discriminator == " + value + " { std::destroy_at(" + object + "); }\n";
        value_set += "if that.is_" + name + "() { set_" + name + "(that." + member + "()); }\n";
        take += "if source.is_" + name + "() { set_" + name + "(move source." + member + "()); }\n";
    }
    text += "private _destroy: (inout this) = {\n" + destroy + "_discriminator = -1;\n}\n"
        "operator=: (move this) = { _destroy(); }\n"
        "operator=: (out this, that) = {\n_storage = ();\n_discriminator = -1;\n" + value_set +
        "}\n"
        "operator=: (inout this, that) = {\n_storage = _;\n_discriminator = _;\n" + value_set +
        "if that._discriminator == -1 { _destroy(); }\n}\n"
        "operator=: (out this, move that) = {\n_storage = ();\n_discriminator = -1;\n"
        "_take(move that);\n}\n"
        "operator=: (inout this, move that) = {\n_storage = _;\n_discriminator = _;\n"
        "_take(move that);\n}\n"
        "private _take: (inout this, move source: " + code_name(declaration.name) + ") = {\n" + take +
        "if source._discriminator == -1 { _destroy(); }\n}\n";
    const auto first_generated = declaration.members.size();
    add_generated_members(program, declaration, text, experiments, diagnostics);
    // The accessors are made for their alternatives.
    for (auto index = first_generated; index < declaration.members.size(); ++index) {
        auto& member = declaration.members[index];
        const auto found = std::find_if(alternatives.begin(), alternatives.end(), [&](const alternative& value) {
            return member.name == "is_" + value.name || member.name == "set_" + value.name ||
                member.name == value.name || member.name == code_name(value.name);
        });
        if (found != alternatives.end()) member.made_for = found->span;
    }
    // Not `explicit`, so an array of unions can be list-initialized.
    add_member(program, declaration, make_defaulted_default_constructor(declaration));
}

auto apply_adt(metafunction_context& context) -> void {
    auto& program = context.state.program;
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    const auto error = [&](std::string code, source_span span, std::string message) {
        diagnostics.push_back({std::move(code), diagnostic_severity::error, span,
                               std::move(message)});
    };
    struct adt_case final {
        std::string name;
        std::vector<parameter> fields;
    };
    auto cases = std::vector<adt_case>{};
    const auto first_diagnostic = diagnostics.size();
    std::erase_if(declaration.members, [&](const ir_declaration& member) {
        const auto is_object = is_data_member(member);
        const auto is_case = member.kind == declaration_kind::function &&
            member.special_member == ir_declaration::special_member_kind::none &&
            receiver(member) == nullptr && member.body.empty() && !member.function_statements;
        if (!is_object && !is_case) return false;
        const auto well_formed = is_case && member.template_parameters.empty() &&
            member.named_returns.empty() && member.contracts.empty() &&
            return_form_of(member) == return_form::implicit_void &&
            std::all_of(member.parameters.begin(), member.parameters.end(),
                [](const parameter& field) {
                    return field.passing == passing_style::in && !field.is_variadic &&
                        field.default_value.empty() && !field.type.is_wildcard() &&
                        field.name != "_";
                });
        if (!well_formed) {
            member_error(diagnostics, declaration, metafunction_name::adt, member, "adt-case-form",
                         "an @adt case is a list of typed fields: '" + member.name +
                             ": (name: type, ...);'");
        }
        else if (std::any_of(cases.begin(), cases.end(),
                             [&](const adt_case& other) { return other.name == member.name; })) {
            error("adt-duplicate-case", member.span,
                  "'" + member.name + "' is already a case of " + declaration.name);
        }
        else {
            cases.push_back({member.name, member.parameters});
        }
        return true;
    });
    if (diagnostics.size() != first_diagnostic) return;
    if (cases.empty()) {
        error("adt-empty", declaration.span, "an @adt must have at least one case");
        return;
    }
    // The cases compare as the type does, which a `@value` or `@ordered` type orders.
    auto comparisons = std::string{"operator==: (this, that) -> bool;\n"};
    for (const auto& use : declaration.metafunctions) {
        if (const auto ordering = ordering_of(use.name); !ordering.empty()) {
            comparisons += "operator<=>: (this, that) -> std::" + std::string{ordering} + ";\n";
            break;
        }
    }
    auto text = std::string{};
    auto variant = std::string{"std::variant<"};
    for (const auto& [name, fields] : cases) {
        text += name + ": @struct type = {\n";
        for (const auto& field : fields) text += field.name + ": " + field.type.text + ";\n";
        text += comparisons + "}\n";
        variant += (&name == &cases.front().name ? "" : ", ") + name;
    }
    variant += ">";
    text += "private _value: " + variant + ";\n";
    for (const auto& [name, fields] : cases) {
        text += "operator=: (implicit out this, copy _case: " + name + ") = { _value = move _case; }\n"
            "is_" + name + ": (this) -> bool = std::holds_alternative<" + name + ">(_value);\n"
            "as_" + name + ": (this) -> forward " + name + " = std::get<" + name + ">(_value);\n"
            "as_" + name + ": (inout this) -> forward " + name + " = std::get<" + name +
            ">(_value);\n";
    }
    if (std::none_of(declaration.members.begin(), declaration.members.end(),
                     [](const ir_declaration& member) { return member.name == "operator=="; })) {
        text += "operator==: (this, that) -> bool;\n";
    }
    text += "cpp2_adt_value: (this) -> forward " + variant + " = _value;\n"
        "cpp2_adt_value: (inout this) -> forward " + variant + " = _value;\n";
    add_generated_members(program, declaration, text, context.state.experiments, diagnostics);
    // Cpp2 cannot declare an rvalue reference result, and a deduced one could
    // not be called before its out-of-line definition.
    auto moved = ir_declaration{};
    moved.kind = declaration_kind::function;
    moved.name = "cpp2_adt_value";
    moved.scope = declaration_scope::type_scope;
    moved.access = access_kind::public_access;
    moved.span = declaration.span;
    moved.is_generated = true;
    moved.cpp1_text = "[[nodiscard]] auto cpp2_adt_value() && -> " +
        render_cpp1_type(parse_type(variant), nullptr) + "&& { return std::move(_value); }";
    add_member(program, declaration, std::move(moved));
    for (const auto& adt : cases) add_sum_case(declaration, adt.name, declaration_kind::type);
    reflect_generated_types(context);
    // Copy and move are Cpp1's, which a case with a move-only field leaves move-only.
    if (!has_constructor_with_that(declaration) && !is_value_type(declaration) &&
        !has_metafunction(declaration, metafunction_name::copyable)) {
        context.lower(member_generation::initialization);
    }
}

}
