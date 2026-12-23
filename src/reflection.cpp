#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <compare>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "brackets.hpp"
#include "chain.hpp"
#include "cpp1_text.hpp"
#include "cpp1_expression_renderer.hpp"
#include "cpp1_type_renderer.hpp"
#include "ir_walk.hpp"
#include "mentions.hpp"
#include "autodiff_metafunction.hpp"
#include "generated_members.hpp"
#include "known_types.hpp"
#include "regex_metafunction.hpp"
#include "trait_metafunction.hpp"

namespace cppfrontier {

namespace {

// The names of the type aliases a program declares, `R: type == cpp1_ref<int>;`.
using alias_names = std::set<std::string, std::less<>>;

// Whether each type of the program, by symbol, reached from an `@ordered`
// type's data members is only partially ordered (`is_partially_ordered`).
// Whether a type is partially ordered, by its symbol and whether each of its
// template arguments is.
using partially_ordered_types = std::map<std::pair<symbol_id, std::string>, bool>;

// The name `name` in generated Cpp2 code: escaped where Cpp2 or Cpp1 reads
// the word as other than a name, as `__identifier__in` for a type `in`.
auto code_name(std::string_view name) -> std::string {
    static constexpr auto words = std::array<std::string_view, 12>{
        "not", "in", "copy", "inout", "out", "move", "forward", "in_ref", "forward_ref", "next",
        "final", "override"};
    const auto escaped = std::find(words.begin(), words.end(), name) != words.end() ||
        detail::is_statement_word(name) || is_cpp1_reserved_name(name);
    return (escaped ? "__identifier__" : "") + std::string{name};
}

auto is_base_member(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::object && member.name == "this";
}

// An object member that each value holds, a base or a data member: not a
// `==` constant or a `lazy` object, which are static.
auto is_instance_object(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::object && member.alias.empty() && !member.is_lazy;
}

auto is_data_member(const ir_declaration& member) -> bool {
    return is_instance_object(member) && !is_base_member(member);
}

// A base or a data member held in a helper base: what a constructor initializes
// as a base, and its name in a leading `name = value;` statement.
auto base_type(const ir_declaration& member) -> const std::string& {
    return member.base_helper.empty() ? member.type.text : member.base_helper;
}

auto is_value_type(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::type &&
        std::any_of(declaration.metaclasses.begin(), declaration.metaclasses.end(),
            [](const std::string& name) {
                return name == "value" || name == "basic_value" ||
                    name == "weakly_ordered_value" || name == "partially_ordered_value";
            });
}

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

// Whether `value` spells `type` itself: `C` or, in a template, `C` with its
// own parameters.
auto spells_own_type(const ir_declaration& type, const type_id& value) -> bool {
    const auto& components = value.components;
    if (value.kind != type_kind::name || value.is_global || components.size() != 1 ||
        components[0].identifier != type.name) {
        return false;
    }
    const auto& arguments = components[0].arguments;
    const auto& parameters = type.template_parameters;
    if (!components[0].has_arguments) return true;
    if (arguments.size() != parameters.size()) return false;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        if (arguments[index].text !=
            parameters[index].name + (parameters[index].is_variadic ? "..." : "")) {
            return false;
        }
    }
    return true;
}

auto find_type_declaration(const ir_program& program, const ir_declaration& type_scope,
                           const ir_declaration* parent, const type_id& type,
                           bool keep_alias = false) -> const ir_declaration*;

// Whether `value` names `type`, whose enclosing declaration is `parent`: as
// spelled, through a member alias of it, as `Self: type == T<U>;`, or
// qualified, as `N::T` or `::T`, or, in a template, `N::T<U>` with its own
// parameters, or, outside a template, through another alias.
auto names_own_type(const ir_program& program, const ir_declaration& type,
                    const ir_declaration* parent, const type_id& value) -> bool {
    if (spells_own_type(type, value)) return true;
    if (value.kind != type_kind::name || value.components.empty()) return false;
    if (!value.is_global && value.components.size() == 1 &&
        !value.components.front().has_arguments &&
        std::ranges::any_of(type.members, [&](const ir_declaration& other) {
            return other.kind == declaration_kind::type && !other.alias.empty() &&
                other.name == value.components.front().identifier &&
                spells_own_type(type, parse_type(other.alias));
        })) {
        return true;
    }
    auto last = value;
    last.is_global = false;
    last.components = {value.components.back()};
    return (type.template_parameters.empty() || spells_own_type(type, last)) &&
        find_type_declaration(program, type, parent, value) == &type;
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
                "operator-assignment-this", diagnostic_severity::error, member.span,
                "an 'operator=' function in a type must have a 'this' parameter: 'out this' "
                "for a constructor, 'inout this' for an assignment, or 'move this' for a "
                "destructor"});
        }
        else if (const auto* self = receiver(member); self->passing == passing_style::in) {
            diagnostics.push_back({
                "operator-assignment-this", diagnostic_severity::error, self->name_span,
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

auto classify_special_members(const ir_program& program, const ir_declaration* parent,
                              ir_declaration& type, std::vector<diagnostic>& diagnostics)
    -> void {
    for (auto& member : type.members) {
        classify_special_member(program, parent, type, member, diagnostics);
    }
}

// Adds a generated member with its own symbol.
auto add_member(ir_program& program, ir_declaration& type, ir_declaration member) -> void {
    member.symbol = add_symbol(program, {
        invalid_symbol, member.name, member.kind, type.symbol, 0,
        member.type, member.span, true});
    type.members.push_back(std::move(member));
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

// Reports that the metafunction `metafunction` cannot apply to `member` of
// `type`, which an earlier metafunction generated, at the type, once for the
// two metafunctions.
auto combination_error(std::vector<diagnostic>& diagnostics, const ir_declaration& type,
                       std::string_view metafunction, const ir_declaration& member) -> void {
    const auto combination = "'@" + std::string{metafunction} + "' cannot follow '@" +
        member.generated_by + "', which generates ";
    if (std::any_of(diagnostics.begin(), diagnostics.end(), [&](const diagnostic& value) {
            return value.code == "metafunction-combination" &&
                value.span.begin.line == type.span.begin.line &&
                value.span.begin.column == type.span.begin.column &&
                value.message.starts_with(combination);
        })) {
        return;
    }
    diagnostics.push_back({"metafunction-combination", diagnostic_severity::error, type.span,
                           combination + generated_member_description(member)});
}

// Reports the error `message` of the metafunction `metafunction` about
// `member` of `type`; a member an earlier metafunction generated was not
// written, so it is a `combination_error`.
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

struct declared_value_set final {
    const ir_declaration* copy_constructor = nullptr;
    const ir_declaration* move_constructor = nullptr;
    const ir_declaration* copy_assignment = nullptr;
    const ir_declaration* move_assignment = nullptr;
};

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

auto without_aliases(const ir_program& program, const alias_names& aliases,
                     const ir_declaration& type, type_id named) -> type_id;
auto unassignable_kind(const ir_program& program, const alias_names& aliases,
                       const ir_declaration& type, const ir_declaration& member)
    -> std::string_view;
auto has_constructor_with_that(const ir_declaration& declaration) -> bool;
auto declaration_path(const std::vector<ir_declaration>& declarations,
                      const ir_declaration& target) -> std::vector<const ir_declaration*>;
auto declaration_path(const ir_program& program, const ir_declaration& target)
    -> std::vector<const ir_declaration*>;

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

// A function with a `virtual`, `override` or `final` this parameter.
auto is_virtual_function(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::function && !member.parameters.empty() &&
        member.parameters.front().this_specifier != virtual_specifier::none;
}

// A type with a base or a virtual function.
auto is_polymorphic(const ir_declaration& type) -> bool {
    return std::any_of(type.members.begin(), type.members.end(), [](const auto& member) {
        return member.name == "this" || is_virtual_function(member);
    });
}

// Whether `type` declares the copy or move function `special` from `that`: as
// classified, or by shape for a type declared later. A converting assignment
// generated from a converting constructor is classified as a copy assignment,
// but takes no `that`.
auto declares_from_that(const ir_declaration& type, ir_declaration::special_member_kind special,
                        passing_style receiver, passing_style from) -> bool {
    return std::ranges::any_of(type.members, [&](const ir_declaration& other) {
        const auto* that = that_parameter(other);
        return that != nullptr && other.parameters.size() == 2 &&
            (other.special_member == special ||
             (is_special_operator(other, receiver) && that->passing == from));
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
    if ((has_metaclass(base, "struct") || has_metaclass(base, "cpp1_rule_of_zero")) &&
        !has_constructor_with_that(base) && !is_value_type(base) &&
        !has_metaclass(base, "copyable")) {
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
    if (has_metaclass(base, "polymorphic_base") ||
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
        (has_metaclass(base, "copy_constructible") &&
         !declares(kind::copy_constructor, passing_style::out, passing_style::in));
}

auto has_no_assignment(const ir_program& program, const alias_names& aliases,
                       const ir_declaration& base) -> bool {
    auto followed = chain<const ir_declaration*>{};
    return has_no_assignment(program, aliases, base, followed);
}

// The spelling of the base of `type`, whose enclosing declaration is `parent`,
// that is a Cpp2 type without a copy assignment.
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

// A base without an assignment keeps the copy constructor from generating them.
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
            if (has_metaclass(type, "union")) {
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

auto has_assignment(const ir_declaration& declaration) -> bool {
    return std::any_of(declaration.members.begin(), declaration.members.end(),
        [](const ir_declaration& member) {
            return is_assignment(member) && member.parameters.size() > 1;
        });
}

auto has_assignment_with_that(const ir_declaration& declaration) -> bool {
    return std::any_of(declaration.members.begin(), declaration.members.end(),
        [](const ir_declaration& member) {
            return is_assignment_with_that(member);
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
    declaration.initializer = parsed_expression{"()"};
    declaration.is_static = true;

    auto result = std::make_unique<statement>(statement_kind::return_statement);
    result->span = type.span;
    result->as<statement::expression_form>().text = parsed_expression{"_instance"};

    auto body = std::make_shared<function_body>();
    body->statements.push_back(std::move(value));
    body->statements.push_back(std::move(result));
    instance.function_statements = std::move(body);
    return instance;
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

// Deletes the copy constructor and assignment of `type`, unless they are deleted.
auto add_deleted_copy_members(ir_program& program, ir_declaration& type) -> void {
    if (is_noncopyable(type)) return;
    auto [copy_constructor, copy_assignment] = make_deleted_copy_members(type);
    add_member(program, type, std::move(copy_constructor));
    add_member(program, type, std::move(copy_assignment));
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
            member_error(diagnostics, declaration, "singleton", member, "singleton-constructor",
                         "a '@singleton' type must not have a user-written constructor");
            valid = false;
        }
        // As upstream, a singleton is also `@noncopyable` and `@encapsulated`.
        if (is_copy_or_move(member) && !is_constructor(member)) {
            member_error(diagnostics, declaration, "singleton", member, "singleton-copy-or-move",
                         "a '@singleton' type must not have a copy or move assignment");
            valid = false;
        }
        if (is_data_member(member) && member.access == access_kind::public_access) {
            member_error(diagnostics, declaration, "singleton", member, "singleton-public-data",
                         "a '@singleton' type must not have public data members");
            valid = false;
        }
        if (is_data_member(member) && member.body.empty()) {
            member_error(diagnostics, declaration, "singleton", member,
                         "singleton-member-initializer",
                         "a '@singleton' data member must have a default initializer");
            valid = false;
        }
    }
    return valid;
}

auto apply_singleton(ir_program& program, ir_declaration& declaration,
                     std::vector<diagnostic>& diagnostics) -> void {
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

auto apply_implicit_special_members(ir_program& program, ir_declaration& declaration) -> void {
    if (declaration.kind != declaration_kind::type || !declaration.alias.empty() ||
        has_metaclass(declaration, "singleton")) {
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

// As upstream, the postfix form of `++` and `--` returns a copy, so a type
// that cannot be copied does not get one.
auto mark_postfix_counterparts(ir_declaration& type) -> void {
    const auto noncopyable = is_noncopyable(type);
    for (auto& member : type.members) {
        member.omits_postfix = noncopyable &&
            (member.name == "operator++" || member.name == "operator--");
    }
}

// A constructor callable without arguments, as one whose parameters all have
// defaults or are a pack.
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

// Beside another constructor callable without arguments, such a call is
// ambiguous, so it stays so.
auto mark_zero_argument_constructors(ir_declaration& type) -> void {
    const auto alone = std::ranges::count_if(type.members, is_default_constructor) == 1;
    for (auto& member : type.members) {
        member.has_zero_argument_constructor = alone && is_explicit_constructor(member) &&
            member.parameters.size() >= 2 && !member.parameters[1].is_variadic &&
            !member.parameters[1].default_value.empty();
    }
}

auto add_memberwise_constructor(ir_program& program, ir_declaration& declaration) -> void;

// `@struct`: only public members, no virtual functions and no user-written
// `operator=`. Nothing is generated, so the Cpp1 struct is an aggregate with
// its implicit copy and move operations, initialized memberwise as `S x {a, b}`.
auto apply_struct(ir_program& program, ir_declaration& declaration,
                  std::vector<diagnostic>& diagnostics) -> void {
    for (auto& member : declaration.members) {
        if (member.access == access_kind::private_access ||
            member.access == access_kind::protected_access) {
            member_error(diagnostics, declaration, "struct", member, "struct-member-access",
                         "all struct members must be public");
        }
        if (member.special_member != ir_declaration::special_member_kind::none) {
            member_error(diagnostics, declaration, "struct", member, "struct-operator-assign",
                         "a struct may not have a user-defined operator=");
        }
        if (is_virtual_function(member)) {
            member_error(diagnostics, declaration, "struct", member, "struct-virtual-function",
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

// The `@struct` constructor `(out this, forward m_: T, ...)` that sets each
// data member, and a defaulted default constructor when every member has an
// initializer and the type has none.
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
            parsed_expression{"this." + code_name(member.name) + " = " + member.name + "_"};
    }
    if (constructor.parameters.size() == 1) return;
    constructor.function_statements = std::move(body);
    add_member(program, declaration, std::move(constructor));
    if (has_all_initializers && !has_default_constructor(declaration)) {
        add_member(program, declaration, make_defaulted_default_constructor(declaration));
    }
}

// Reports that the metafunction `name`, which makes `type` copyable, cannot
// apply to it when it deletes its copy functions, as only a metafunction does.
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

// `@copyable`: a missing `(out this, that)` constructor is generated and
// expanded by `generate_value_set`. Returns false if the type declares only
// more specific copy or move functions.
auto apply_copyable(ir_program& program, ir_declaration& declaration, std::string_view name,
                    std::vector<diagnostic>& diagnostics) -> bool {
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
            "value-partially-copyable", diagnostic_severity::error, declaration.span,
            "this type is not copy assignable - when you provide (out this, that) and "
            "a move operator= signature, you must also provide the copy assignment "
            "(inout this, that)"});
        return false;
    }
    if (declared.copy_constructor) return true;
    if (declared.move_constructor || declared.copy_assignment || declared.move_assignment) {
        diagnostics.push_back({
            "value-partially-copyable", diagnostic_severity::error, declaration.span,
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

// `@value`, `@basic_value`: `@copyable` with a public default constructor and
// destructor, and no protected or virtual functions.
auto apply_basic_value(ir_program& program, ir_declaration& declaration, std::string_view name,
                       std::vector<diagnostic>& diagnostics) -> void {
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
    if (!apply_copyable(program, declaration, name, diagnostics)) return;
    if (!has_default_constructor(declaration)) {
        // Not `explicit`, so an array of values can be list-initialized. Its
        // empty body must initialize every member, as a user-written one must.
        auto constructor = make_defaulted_default_constructor(declaration);
        constructor.function_statements = std::make_shared<function_body>();
        add_member(program, declaration, std::move(constructor));
    }
}

// The digits and base of the integer literal `text`, possibly negative and
// with a suffix, as in `-1'000`, `0x7f`, `0b101`, `017` or `10u`; nullopt if
// `text` is not one.
auto integer_literal(std::string_view text) -> std::optional<std::pair<std::string, int>> {
    if (text.starts_with('-')) text.remove_prefix(1);
    // A suffix is `u` and `l`, `ll` or `z`, in either order and either case.
    const auto strip = [&](std::initializer_list<std::string_view> suffixes) {
        for (const auto suffix : suffixes) {
            if (text.size() > suffix.size() && text.ends_with(suffix)) {
                text.remove_suffix(suffix.size());
                return;
            }
        }
    };
    const auto unsigned_first = text.ends_with('u') || text.ends_with('U');
    strip({"u", "U"});
    strip({"ll", "LL", "l", "L", "z", "Z"});
    if (!unsigned_first) strip({"u", "U"});
    auto base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) base = 16;
    else if (text.size() > 2 && text[0] == '0' && (text[1] == 'b' || text[1] == 'B')) base = 2;
    else if (text.size() > 1 && text[0] == '0') base = 8;
    text.remove_prefix(base == 16 || base == 2 ? 2 : base == 8 ? 1 : 0);
    auto digits = std::string{};
    for (std::size_t index = 0; index < text.size(); ++index) {
        const auto character = text[index];
        // A digit separator is between two digits.
        if (character == '\'' && !digits.empty() && index + 1 < text.size() &&
            text[index + 1] != '\'') {
            continue;
        }
        const auto digit = std::isdigit(static_cast<unsigned char>(character))
            ? character - '0'
            : std::isxdigit(static_cast<unsigned char>(character))
                ? std::tolower(static_cast<unsigned char>(character)) - 'a' + 10 : base;
        if (digit >= base) return std::nullopt;
        digits += character;
    }
    if (digits.empty()) return std::nullopt;
    return std::pair{std::move(digits), base};
}

// An enumerator value, as a sign and a magnitude that covers both i64 and u64.
struct enum_value {
    bool negative = false;
    std::uint64_t magnitude = 0;

    auto operator<=>(const enum_value& other) const -> std::strong_ordering {
        if (negative != other.negative) return other.negative <=> negative;
        return negative ? other.magnitude <=> magnitude : magnitude <=> other.magnitude;
    }
    auto operator==(const enum_value&) const -> bool = default;
};

auto to_string(const enum_value& value) -> std::string {
    return (value.negative ? "-" : "") + std::to_string(value.magnitude);
}

// The values an underlying integer type holds.
struct enum_range {
    enum_value min;
    enum_value max;
};

template <typename T>
constexpr auto range_of() -> enum_range {
    constexpr auto min = std::numeric_limits<T>::min();
    return {{min < 0, min < 0 ? static_cast<std::uint64_t>(-(min + 1)) + 1 : 0},
            {false, static_cast<std::uint64_t>(std::numeric_limits<T>::max())}};
}

// The range of a fixed-width or fundamental integer type, by its Cpp1 or
// Cpp2 name, as `ushort`, or nullopt.
auto enum_range_of(std::string_view type) -> std::optional<enum_range> {
    if (type.starts_with("std::")) type.remove_prefix(5);
    else if (type.starts_with("cpp2::")) type.remove_prefix(6);
    if (type == "i8" || type == "int8_t" || type == "signed char" || type == "_schar") {
        return range_of<std::int8_t>();
    }
    if (type == "i16" || type == "int16_t" || type == "short") return range_of<std::int16_t>();
    if (type == "i32" || type == "int32_t" || type == "int") return range_of<std::int32_t>();
    if (type == "i64" || type == "int64_t" || type == "long long" || type == "longlong") {
        return range_of<std::int64_t>();
    }
    if (type == "u8" || type == "uint8_t" || type == "unsigned char" || type == "_uchar") {
        return range_of<std::uint8_t>();
    }
    if (type == "u16" || type == "uint16_t" || type == "unsigned short" || type == "ushort") {
        return range_of<std::uint16_t>();
    }
    if (type == "u32" || type == "uint32_t" || type == "unsigned" || type == "unsigned int" ||
        type == "uint") {
        return range_of<std::uint32_t>();
    }
    if (type == "u64" || type == "uint64_t" || type == "unsigned long long" ||
        type == "ulonglong") {
        return range_of<std::uint64_t>();
    }
    return std::nullopt;
}

// The integer literal `text`, or nullopt if it is outside the range of u64
// or, when negative, of i64.
auto parse_enum_value(std::string_view text) -> std::optional<enum_value> {
    auto value = enum_value{text.starts_with('-'), 0};
    const auto literal = integer_literal(text);
    if (!literal) return std::nullopt;
    const auto& [digits, base] = *literal;
    if (std::from_chars(digits.data(), digits.data() + digits.size(), value.magnitude, base).ec !=
        std::errc{}) {
        return std::nullopt;
    }
    if (value.magnitude == 0) value.negative = false;
    if (value.negative && value.magnitude > range_of<std::int64_t>().min.magnitude) {
        return std::nullopt;
    }
    return value;
}

// The value after `previous`: one more, or for a flag enum the next power of
// two. Nullopt on overflow.
auto next_enum_value(const std::optional<enum_value>& previous, bool flags)
    -> std::optional<enum_value> {
    if (!previous) return enum_value{false, flags ? 1u : 0u};
    if (previous->negative) {
        return flags ? enum_value{false, 1}
                     : enum_value{previous->magnitude > 1, previous->magnitude - 1};
    }
    const auto limit = std::numeric_limits<std::uint64_t>::max();
    if (!flags) {
        if (previous->magnitude == limit) return std::nullopt;
        return enum_value{false, previous->magnitude + 1};
    }
    if (previous->magnitude == 0) return enum_value{false, 1};
    if (previous->magnitude > limit / 2) return std::nullopt;
    return enum_value{false, previous->magnitude * 2};
}

// Adds the Cpp2 members `text` that a metafunction generates to `type`.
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
    auto printed = ir_declaration::generated_member{text, std::nullopt, {}};
    for (auto& member : parsed.members) {
        classify_special_member(program, nullptr, type, member, diagnostics);
        printed.symbols.push_back(member.symbol);
        type.members.push_back(std::move(member));
    }
    if (type.printed) type.generated_members.push_back(std::move(printed));
}

// A dependent name, `T::x`, which a template argument names as a type only
// when marked `type`.
auto is_dependent_name(const type_id& type) -> bool {
    return type.kind == type_kind::name && type.is_dependent;
}

// `type` written as a template argument in generated code.
auto template_argument_text(const type_id& type) -> std::string {
    return (is_dependent_name(type) ? "type " : "") + type.text;
}

// The type a metafunction argument names, `@enum<T::x>`, whose names are
// dependent as in the templates around `type`.
auto argument_type(std::string_view text, const ir_declaration& type, bool type_operators)
    -> type_id {
    auto result = parse_type(text, {}, {type_operators});
    mark_dependent_names(result, type.template_names_in_scope);
    return result;
}

struct enumerator final {
    std::string name;
    // A Cpp2 expression.
    std::string value;
    // Where the user declared it; none for a generated `none`.
    std::optional<source_span> span;
    // Where its written value begins.
    std::optional<source_position> value_begin;
};

// The name `preferred` for a parameter of generated code, followed by `_`
// until it is none of `hidden`, the types the function names after it.
auto unhiding_name(std::string preferred, std::initializer_list<std::string_view> hidden)
    -> std::string {
    while (std::find(hidden.begin(), hidden.end(), preferred) != hidden.end()) preferred += '_';
    return preferred;
}

// The members of an `@enum` or `@flag_enum` type with these enumerators, as
// upstream's `basic_enum` generates them except for the special members. The
// default value is the first enumerator, or `none` for flags, held as the
// initializer of `_value` unless it is zero.
auto enum_members(const std::string& name, const std::string& underlying,
                  const std::vector<enumerator>& enumerators, bool flags) -> std::string {
    const auto type = code_name(name);
    const auto default_value = flags ? std::string{"none"} : code_name(enumerators.front().name);
    const auto& first = enumerators.front().value;
    auto text = "_value: " + underlying +
        (flags || first == "0" ? std::string{}
                               : " = cpp2::unchecked_narrow<" + underlying + ">(" + first + ")") +
        ";\n"
        "private operator=: (implicit out this, _val: i64) == "
        "_value = cpp2::unchecked_narrow<" + underlying + ">(_val);\n";
    if (flags) {
        for (const auto* op : {"|", "&", "^"}) {
            text += "operator" + std::string{op} + "=: (inout this, that) == _value " + op +
                "= that._value;\n";
        }
        for (const auto* op : {"|", "&", "^"}) {
            text += "operator" + std::string{op} + ": (this, that) -> " + type + " == _value " +
                op + " that._value;\n";
        }
        text += "has: (this, that) -> bool == _value & that._value;\n"
            "set: (inout this, that) == { _value |= that._value; }\n"
            "clear: (inout this, that) == { _value &= that._value~; }\n";
    }
    for (const auto& value : enumerators) {
        text += code_name(value.name) + ": " + type + " == " + value.value + ";\n";
    }
    text += "get_raw_value: (this) -> " + underlying + " == _value;\n"
        "operator<=>: (this, that) -> std::strong_ordering;\n";
    text += "to_string_impl: (this, prefix: std::string_view" +
        std::string{flags ? ", separator: std::string_view) -> std::string = {\n"
                            "ret: std::string = \"(\";\nsep: std::string = ();\n"
                            "if this == none { return \"(none)\"; }\n"
                          : ") -> std::string = {\n"} +
        "pref := cpp2::to_string(prefix);\n";
    for (const auto& value : enumerators) {
        const auto qualified = type + "::" + code_name(value.name);
        if (!flags) {
            text += "if this == " + qualified + " { return pref + \"" + value.name + "\"; }\n";
        }
        else if (value.name != "none") {
            text += "if (this & " + qualified + ") == " + qualified + " { ret += sep + pref + \"" +
                value.name + "\"; sep = separator; }\n";
        }
    }
    text += flags ? "return ret + \")\";\n}\n"
                  : "return \"invalid " + name + " value\";\n}\n";
    text += flags
        ? "to_string: (this) -> std::string = to_string_impl(\"\", \", \");\n"
          "to_code: (this) -> std::string = to_string_impl(\"" + name + "::\", \" | \");\n"
        : "to_string: (this) -> std::string = to_string_impl(\"\");\n"
          "to_code: (this) -> std::string = to_string_impl(\"" + name + "::\");\n";
    const auto source = unhiding_name("s", {name});
    text += "from_string: (" + source + ": std::string_view) -> " + type + " = {\n" +
        (flags ? "ret := none;\nouter: do {\n"
                 "for cpp2::string_util::split_string_list(" + source + ") do (x) {\n"
               : "x := " + source + ";\n");
    // Separate `if`s, since each `else` of a chain nests the rest one level.
    for (const auto& value : enumerators) {
        text += "if \"" + value.name + "\" == x { " +
            (flags ? "ret |= " + type + "::" + code_name(value.name) + "; continue; }\n"
                   : "return " + type + "::" + code_name(value.name) + "; }\n");
    }
    if (flags) text += "break outer;\n}\nreturn ret;\n} while false;\n";
    text += std::string{"cpp2::type_safety.report_violation((\"can't convert string '\" + "
        "cpp2::to_string(" + source + ") + \"' to "} + (flags ? "flag_" : "") +
        "enum of type " + name + "\").c_str());\nreturn " + type + "::" + default_value +
        ";\n}\n";
    text += "from_code: (" + source + ": std::string_view) -> " + type +
        " = { str: std::string = " + source + "; "
        "return from_string(cpp2::string_util::replace_all(str, \"" + name + "::\", \"\")); }\n";
    return text;
}

// The enumerator value `value` as the `i64` the generated constructor takes; a
// `u64` value above the `i64` range wraps and converts back. The `i64` minimum
// is a difference, since its magnitude is no `i64` literal.
auto enumerator_argument(const enum_value& value) -> std::string {
    if (!value.negative && value.magnitude > range_of<std::int64_t>().max.magnitude) {
        return "cpp2::unchecked_narrow<i64>(" + to_string(value) + "u)";
    }
    if (value.negative && value.magnitude > range_of<std::int64_t>().max.magnitude) {
        return "(-" + std::to_string(range_of<std::int64_t>().max.magnitude) + " - 1)";
    }
    return to_string(value);
}

// Records the generated member `name` of `kind` as a case of the sum type `declaration`.
auto add_sum_case(ir_declaration& declaration, std::string_view name, declaration_kind kind)
    -> void {
    for (const auto& member : declaration.members) {
        if (member.is_generated && member.kind == kind && member.name == name) {
            declaration.sum_cases.push_back(member.symbol);
        }
    }
}

// `@enum<U>`: each object member is an enumerator whose value is its initializer
// or one more than the previous value. Without `U`, the smallest signed type
// holding every value is the underlying type. `@flag_enum<U>` values default to
// successive powers of two, a `none = 0` enumerator is added, and the default
// underlying type is the smallest unsigned type holding twice the largest value.
auto apply_enum(ir_program& program, ir_declaration& declaration,
                const experiment_set& experiments, std::vector<diagnostic>& diagnostics) -> void {
    const auto error = [&](std::string code, source_span span, std::string message) {
        diagnostics.push_back({std::move(code), diagnostic_severity::error, span,
                               std::move(message)});
    };
    const auto flags = has_metaclass(declaration, "flag_enum");
    const auto metaclass = std::string{flags ? "flag_enum" : "enum"};
    // Each enumerator is a constant of the enum's type, and `x: type == v`
    // declares a type alias.
    if (declaration.name == "type") {
        error("enum-named-type", declaration.span,
              "an @" + metaclass + " cannot be named 'type': its enumerators, declared "
              "'name: type == value', would be type aliases");
        return;
    }
    const auto position = static_cast<std::size_t>(
        std::find(declaration.metaclasses.begin(), declaration.metaclasses.end(), metaclass) -
        declaration.metaclasses.begin());
    auto underlying = std::string{};
    auto known_non_integer = false;
    if (position < declaration.metaclass_arguments.size() &&
        !declaration.metaclass_arguments[position].empty()) {
        underlying = declaration.metaclass_arguments[position].front();
        // A fundamental type is known, and a character type is an integer
        // type, as in Cpp1; a name other than `f32` and `f64`, or a
        // `decltype(x)`, may be one. Any other argument, as a pointer, a
        // `const` type, a function type, `_` or an expression, is none.
        const auto type = argument_type(underlying, declaration,
                                        experiments.enabled("type-operators"));
        static const auto characters = std::set<std::string_view>{
            "wchar_t", "char8_t", "char16_t", "char32_t"};
        known_non_integer = type.kind == type_kind::fundamental
            ? !is_integer_type(type) && !characters.contains(type.text)
            : (type.kind != type_kind::name || type.text == "f32" || type.text == "f64") &&
                  type.kind != type_kind::decltype_of;
        if (known_non_integer) {
            const auto& spans = declaration.metaclass_argument_spans;
            error("enum-underlying-type",
                  position < spans.size() && !spans[position].empty() ? spans[position].front()
                                                                      : declaration.span,
                  "the underlying type of an @" + metaclass + " must be an integer type, not '" +
                      underlying + "'");
        }
    }
    // Each value must fit the underlying type, or without one the largest
    // default underlying type.
    const auto declared_range = enum_range_of(underlying);
    const auto default_range =
        flags ? range_of<std::uint64_t>() : range_of<std::int64_t>();
    const auto range = declared_range.value_or(default_range);
    const auto range_name = declared_range ? underlying : flags ? "u64" : "i64";
    auto value = std::optional<enum_value>{};
    auto min_value = enum_value{};
    auto max_value = enum_value{};
    auto found_non_numeric = false;
    auto enumerators = std::vector<enumerator>{};
    // The enumerator that has each numeric value; a @flag_enum's `none` is 0.
    auto named_values = std::map<enum_value, std::string>{};
    if (flags) named_values.emplace(enum_value{}, "none");
    const auto first_diagnostic = diagnostics.size();
    std::erase_if(declaration.members, [&](const ir_declaration& member) {
        const auto special = member.special_member != ir_declaration::special_member_kind::none;
        if (special || (member.kind == declaration_kind::function &&
                        member.name == "operator<=>")) {
            member_error(diagnostics, declaration, metaclass, member, "enum-reserved-name",
                         "an enum may not have a user-defined " +
                             (special ? std::string{"operator="} : member.name));
            return false;
        }
        if (!is_instance_object(member)) return false;
        if (!member.generated_by.empty()) {
            combination_error(diagnostics, declaration, metaclass, member);
            return false;
        }
        if (is_base_member(member)) {
            error("enum-base", member.span,
                  "an @" + metaclass + " cannot have a base type, since its value is its only data");
            return false;
        }
        if (member.symbol != invalid_symbol && program.symbols[member.symbol - 1].name == "_") {
            error("enum-anonymous-enumerator", member.span,
                  "an enumerator must have a name, which its value is spelled with");
        }
        if (member.access == access_kind::private_access ||
            member.access == access_kind::protected_access) {
            error("enum-enumerator-access", member.span,
                  "an enumerator cannot be protected or private");
        }
        if (std::any_of(enumerators.begin(), enumerators.end(),
                        [&](const enumerator& other) { return other.name == member.name; })) {
            error("enum-duplicate-enumerator", member.span,
                  "'" + member.name + "' is already an enumerator of " + declaration.name);
        }
        if (!member.type.is_wildcard()) {
            error("enum-enumerator-type", member.span,
                  "an enumerator is declared without a type, since its type is the enum" +
                      (underlying.empty() ? "; an underlying type is the metafunction's "
                                            "argument, as in '@" + metaclass + "<u16>'"
                                          : std::string{}));
        }
        const auto& init = member.body.source();
        if (init.empty() || integer_literal(init)) {
            if (found_non_numeric) {
                error("enum-enumerator-order", member.span,
                      member.name + ": enumerators with non-numeric values must come after all "
                      "default and numeric values");
            }
            const auto next = init.empty() ? next_enum_value(value, flags)
                                           : parse_enum_value(init);
            if (!next || *next < range.min || range.max < *next) {
                error("enum-enumerator-range", member.span,
                      member.name + ": the value is outside the range of " + range_name);
            }
            if (next) {
                value = next;
                // One of the same name, `none` of a @flag_enum included, is
                // reported as that.
                if (const auto [named, added] = named_values.emplace(*next, member.name);
                    !added && named->second != member.name) {
                    error("enum-duplicate-value", member.span,
                          member.name + ": the value " + to_string(*next) + " is already the value of '" +
                              named->second + "'");
                }
            }
            const auto current = value.value_or(enum_value{});
            min_value = std::min(min_value, current);
            max_value = std::max(max_value, current);
            enumerators.push_back({member.name, enumerator_argument(current), member.span});
        }
        else {
            found_non_numeric = true;
            enumerators.push_back({member.name, init, member.span, member.body.position_of(0)});
        }
        return true;
    });
    if (enumerators.empty()) {
        if (diagnostics.size() == first_diagnostic) {
            error("enum-empty", declaration.span,
                  "an enumeration must contain at least one enumerator value");
        }
        return;
    }
    if (flags) enumerators.push_back({"none", "0", std::nullopt});
    if (underlying.empty()) {
        if (found_non_numeric) {
            error("enum-requires-underlying-type", declaration.span,
                  "if you write an enumerator with a non-numeric-literal value, you must "
                  "specify the enumeration's underlying type");
        }
        const auto fits = [&](const enum_range& limits) {
            return limits.min <= min_value && max_value <= limits.max;
        };
        const auto umax = max_value.magnitude > std::numeric_limits<std::uint64_t>::max() / 2
            ? std::numeric_limits<std::uint64_t>::max() : max_value.magnitude * 2;
        underlying = flags
            ? (umax <= 0xff ? "u8" : umax <= 0xffff ? "u16" : umax <= 0xffff'ffff ? "u32" : "u64")
            : fits(range_of<std::int8_t>()) ? "i8" : fits(range_of<std::int16_t>()) ? "i16" :
                fits(range_of<std::int32_t>()) ? "i32" : "i64";
    }
    if (known_non_integer) return;
    const auto underlying_type =
        argument_type(underlying, declaration, experiments.enabled("type-operators"));
    const auto first_generated = declaration.members.size();
    add_generated_members(program, declaration,
                          enum_members(declaration.name, template_argument_text(underlying_type),
                                       enumerators, flags),
                          experiments, diagnostics);
    // The enumerators are written where the user declared them, in order, so a
    // clash with a generated name is reported there.
    auto written = enumerators.begin();
    for (auto index = first_generated; index < declaration.members.size(); ++index) {
        auto& member = declaration.members[index];
        if (written == enumerators.end() || !written->span ||
            member.kind != declaration_kind::object || member.name != written->name) {
            continue;
        }
        member.span = *written->span;
        member.alias_begin = written->value_begin;
        if (member.symbol != invalid_symbol) program.symbols[member.symbol - 1].span = member.span;
        ++written;
    }
    // A `@flag_enum` value may combine flags, so it is not a closed sum type.
    if (!flags) {
        for (const auto& value : enumerators) {
            add_sum_case(declaration, value.name, declaration_kind::object);
        }
    }
    // The special members are Cpp1's defaults, so the type is trivially copyable,
    // and trivial when its default value is zero. `e as U` uses the explicit
    // conversion, which Cpp2 cannot declare.
    add_member(program, declaration, make_defaulted_default_constructor(declaration));
    auto conversion = ir_declaration{};
    conversion.kind = declaration_kind::function;
    conversion.name = "operator " + underlying;
    conversion.scope = declaration_scope::type_scope;
    conversion.access = access_kind::public_access;
    conversion.span = declaration.span;
    conversion.is_generated = true;
    conversion.cpp1_text = "constexpr explicit operator " + render_cpp1_type(underlying_type,
                                                                             nullptr) +
        "() const { return _value; }";
    add_member(program, declaration, std::move(conversion));
}

// `@union`: each object member is an alternative held in shared storage with a
// discriminator, with the accessors and special members upstream's `union`
// generates, except that a move moves the alternative.
auto apply_union(ir_program& program, ir_declaration& declaration,
                 const experiment_set& experiments, std::vector<diagnostic>& diagnostics) -> void {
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
            member_error(diagnostics, declaration, "union", member, "union-special-member",
                         "a union generates its default, copy and move constructors and "
                         "assignments and its destructor, so it may not declare them");
        }
        if (!is_data_member(member)) return false;
        if (!member.generated_by.empty()) {
            combination_error(diagnostics, declaration, "union", member);
            return false;
        }
        // An alternative may not be named like a member the union generates
        // beside the accessors, which its accessors would clash with.
        if (member.name == "_storage" || member.name == "_discriminator" ||
            member.name == "_destroy" || member.name == "_take") {
            error("metafunction-reserved-name", member.span,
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
            error("union-alternative-type", member.span, "a union alternative must have a type");
            return false;
        }
        if (member.type.kind == type_kind::constant) {
            error("union-alternative-type", member.span,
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
        (count < 0x7f ? "i8" : count < 0x7fff ? "i16" : "i32") + " = -1;\n";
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
        "operator=: (move this) = { _destroy(); _ = this; }\n"
        "operator=: (out this, that) = {\n_storage = ();\n_discriminator = -1;\n" + value_set +
        "}\n"
        "operator=: (inout this, that) = {\n_storage = _;\n_discriminator = _;\n" + value_set +
        "if that._discriminator == -1 { _destroy(); }\n}\n"
        "operator=: (out this, move that) = {\n_storage = ();\n_discriminator = -1;\n"
        "_take(that);\n_ = that;\n}\n"
        "operator=: (inout this, move that) = {\n_storage = _;\n_discriminator = _;\n"
        "_take(that);\n_ = that;\n}\n"
        "private _take: (inout this, inout source: " + code_name(declaration.name) + ") = {\n" + take +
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

auto reflect_type(ir_program& program, ir_declaration& declaration, ir_declaration* parent,
                  std::vector<std::pair<ir_declaration*, ir_declaration>>& namespace_members,
                  std::vector<std::pair<symbol_id, surrounding_declarations>>& surrounding,
                  std::set<symbol_id>& reflected, const trait_table& traits,
                  const alias_names& aliases, partially_ordered_types& partially_ordered,
                  const experiment_set& experiments, std::vector<diagnostic>& diagnostics) -> void;

// A constructor that initializes the bases and data members.
auto initializes_members(const ir_declaration& function) -> bool {
    return is_constructor(function) &&
        function.special_member != ir_declaration::special_member_kind::deleted_copy_constructor;
}
// The base set by a leading `Base = value;` or `this.Base = value;` statement, or nullopt.
// The base initialized by a leading `Base = value;` statement, or nullopt.
auto base_initializer(const statement& statement, const std::string& base_type)
    -> std::optional<std::string> {
    if (statement.kind != statement_kind::expression) return std::nullopt;
    const auto& source = statement.as<statement::expression_form>().text.source();
    auto equals = source.find('=');
    while (equals != std::string::npos &&
           ((equals > 0 && std::string_view{"<>!="}.find(source[equals - 1]) !=
                std::string_view::npos) ||
            (equals + 1 < source.size() && source[equals + 1] == '='))) {
        equals = source.find('=', equals + 2);
    }
    if (equals == std::string::npos) return std::nullopt;
    const auto without_spaces = [](std::string_view text) {
        auto result = std::string{};
        for (const auto character : text) {
            if (!std::isspace(static_cast<unsigned char>(character))) result += character;
        }
        return result;
    };
    // The target is read from the tokens, which spell an escaped name as the name.
    auto target = std::string{};
    for (const auto& value : statement.as<statement::expression_form>().text.tree().tokens) {
        if (value.text == "=") break;
        target += value.text;
    }
    if (target.starts_with("this.")) target.erase(0, 5);
    if (target != without_spaces(base_type)) return std::nullopt;
    auto value = source.substr(std::min(source.find_first_not_of(" \t\n", equals + 1), source.size()));
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.back())) ||
                              value.back() == ';')) {
        value.pop_back();
    }
    return value;
}

// The value of a leading `name = value;` or `this.name = value;` statement, or nullopt.
auto member_initializer(const statement& statement, std::string_view name)
    -> std::optional<std::string> {
    if (statement.kind != statement_kind::expression) return std::nullopt;
    const auto& text = statement.as<statement::expression_form>().text;
    const auto& tokens = text.tree().tokens;
    const auto offset = tokens.size() > 2 && tokens[0].text == "this" && tokens[1].text == "."
        ? std::size_t{2} : std::size_t{0};
    if (tokens.size() < offset + 3 || tokens[offset].text != name ||
        tokens[offset + 1].text != "=") {
        return std::nullopt;
    }
    auto value = std::string_view{text.source()}.substr(text.source().find('=') + 1);
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.front())))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.back())) ||
                              value.back() == ';')) {
        value.remove_suffix(1);
    }
    return std::string{value};
}

// Whether an initializer is `()` or `{}`, which evaluates no value.
auto is_empty_list(const parsed_expression& value) -> bool {
    const auto& tokens = value.tree().tokens;
    return tokens.size() == 2 && ((tokens[0].text == "(" && tokens[1].text == ")") ||
                                  (tokens[0].text == "{" && tokens[1].text == "}"));
}

auto declaration_path(const std::vector<ir_declaration>& declarations,
                      const ir_declaration& target) -> std::vector<const ir_declaration*>;
auto declaration_path(const ir_program& program, const ir_declaration& target)
    -> std::vector<const ir_declaration*>;

// What keeps a data member of type `type` from being assigned: `const`, or a
// type that is visibly a reference; empty when it can be.
auto unassignable_kind(const type_id& type) -> std::string_view {
    if (type.kind == type_kind::constant) return "const";
    const auto names_reference = type.kind == type_kind::name && !type.components.empty() &&
        (type.components.back().identifier == "cpp1_ref" ||
         type.components.back().identifier == "cpp1_rvalue_ref");
    return type.kind == type_kind::reference || names_reference ? "a reference" : "";
}

// `named`, written in `type`, with each alias of this translation unit that it
// names, `R: type == cpp1_ref<int>;`, which are among `aliases`, replaced by
// what the alias names, until a type that is no such alias or is visibly
// unassignable.
auto without_aliases(const ir_program& program, const alias_names& aliases,
                     const ir_declaration& type, type_id named) -> type_id {
    const auto* scope = &type;
    auto path = std::vector<const ir_declaration*>{};
    auto followed = chain<const ir_declaration*>{};
    while (true) {
        if (!unassignable_kind(named).empty() || named.kind != type_kind::name ||
            named.components.empty() || !aliases.contains(named.components.back().identifier)) {
            break;
        }
        if (path.empty()) path = declaration_path(program, *scope);
        const auto* parent = path.size() < 2 ? nullptr : path[path.size() - 2];
        const auto* alias = find_type_declaration(program, *scope, parent, named, true);
        if (alias == nullptr || alias->alias.empty() || !followed.add(alias)) break;
        named = parse_type(alias->alias);
        path = declaration_path(program, *alias);
        scope = path.size() >= 2 && path[path.size() - 2]->kind == declaration_kind::type
            ? path[path.size() - 2] : alias;
        if (scope != alias) path.pop_back();
    }
    return named;
}

// The same for a data member of `type`, also through the aliases of this
// translation unit that its type names.
auto unassignable_kind(const ir_program& program, const alias_names& aliases,
                       const ir_declaration& type, const ir_declaration& member)
    -> std::string_view {
    return unassignable_kind(without_aliases(program, aliases, type, member.type));
}

// The Cpp2 signature of an `operator=`, as `operator=: (inout this, x: int)`.
auto assignment_signature(const ir_declaration& function) -> std::string {
    auto result = std::string{"operator=: ("};
    for (const auto& parameter : function.parameters) {
        if (result.back() != '(') result += ", ";
        switch (parameter.passing) {
        case passing_style::in: break;
        case passing_style::in_ref: result += "in_ref "; break;
        case passing_style::copy: result += "copy "; break;
        case passing_style::inout: result += "inout "; break;
        case passing_style::out: result += "out "; break;
        case passing_style::move: result += "move "; break;
        case passing_style::forward: result += "forward "; break;
        }
        result += parameter.name;
        if (parameter.name != "this" && parameter.name != "that") result += ": " + parameter.type.text;
    }
    return result + ")";
}

// A generated assignment `function` of `type` that sets a `const` or
// reference data member, or that copies one of a Cpp2 type without a copy
// assignment, which Cpp1 cannot assign, is reported at the member,
// once for each member, with how to do without the assignment where Cpp2 has a way.
// A written assignment is reported for a member it sets by default, from
// `that` or the member's default initializer.
// The function a generated function is generated from: a metafunction's, or
// the constructor or assignment with its span.
auto generated_from(const ir_declaration& type, const ir_declaration& function)
    -> std::vector<ir_declaration>::const_iterator {
    return std::find_if(type.members.begin(), type.members.end(),
        [&](const ir_declaration& member) {
            return &member != &function && member.kind == declaration_kind::function &&
                (!member.is_generated || !member.generated_by.empty()) &&
                member.span.begin.line == function.span.begin.line &&
                member.span.begin.column == function.span.begin.column &&
                (is_constructor(member) || is_assignment(member));
        });
}

// Reports `this = p;` in a constructor from which the assignment `function`
// is generated, `p` being its parameter, which in that assignment calls itself.
auto check_recursive_assignment(const ir_declaration& type, const ir_declaration& function,
                                std::vector<diagnostic>& diagnostics) -> void {
    if (!function.is_generated || !function.function_statements ||
        function.parameters.size() != 2) {
        return;
    }
    const auto from = generated_from(type, function);
    if (from == type.members.end() || !is_constructor(*from)) return;
    ir_detail::visit_statements(function.function_statements->statements,
        [&](const statement& value) {
            if (value.kind != statement_kind::expression) return;
            const auto& tree = value.as<statement::expression_form>().text.tree();
            const auto is_name = [&](const expression& operand, std::string_view name) {
                const auto& found = ungrouped(tree.tokens, operand);
                return found.kind == expression_kind::name && found.last == found.first + 1 &&
                    tree.tokens[found.first].text == name;
            };
            if (tree.root.children.size() != 1) return;
            const auto& node = tree.root.children.front();
            if (node.kind != expression_kind::assignment || tree.tokens[node.op].text != "=" ||
                node.children.size() != 2 || !is_name(node.children[0], "this") ||
                !is_name(node.children[1], function.parameters[1].name)) {
                return;
            }
            // The copy and move assignments share the statement.
            if (std::ranges::any_of(diagnostics, [&](const diagnostic& earlier) {
                    return earlier.code == "recursive-assignment" &&
                        earlier.span.begin.line == value.span.begin.line &&
                        earlier.span.begin.column == value.span.begin.column;
                })) {
                return;
            }
            diagnostics.push_back({"recursive-assignment", diagnostic_severity::error, value.span,
                "the assignment generated from this constructor would call itself here - "
                "assign the members, or write the assignment"});
        });
}

auto check_generated_assignment(const ir_program& program, const alias_names& aliases,
                                const ir_declaration& type, const ir_declaration& function,
                                std::set<const ir_declaration*>& reported,
                                std::vector<diagnostic>& diagnostics) -> void {
    const auto from = generated_from(type, function);
    for (const auto& initializer : function.that_assignments) {
        if (initializer.is_base || (!function.is_generated && initializer.source)) continue;
        const auto object = std::find_if(type.members.begin(), type.members.end(),
            [&](const ir_declaration& member) {
                return is_data_member(member) && member.name == initializer.member;
            });
        if (object == type.members.end()) continue;
        auto kind = std::string{unassignable_kind(program, aliases, type, *object)};
        // Whether the member's type has a copy constructor, which
        // `@copy_constructible` would call.
        auto copy_constructible = true;
        // A copy from `that` copy-assigns the member.
        const auto* that = that_parameter(function);
        if (kind.empty() && that != nullptr && that->passing == passing_style::in &&
            initializer.value.starts_with("that.")) {
            const auto path = declaration_path(program.declarations, type);
            const auto* parent = path.size() < 2 ? nullptr : path[path.size() - 2];
            const auto* found = find_type_declaration(program, type, parent, object->type);
            if (found != nullptr && found != &type &&
                has_no_assignment(program, aliases, *found)) {
                kind = "of type '" + object->type.text + "', which has no copy assignment";
                using special = ir_declaration::special_member_kind;
                copy_constructible = !has_metaclass(*found, "polymorphic_base") &&
                    (has_metaclass(*found, "copy_constructible") ||
                     declares_from_that(*found, special::copy_constructor, passing_style::out,
                                        passing_style::in) ||
                     !(declares_from_that(*found, special::move_constructor, passing_style::out,
                                          passing_style::move) ||
                       declares_from_that(*found, special::move_assignment,
                                          passing_style::inout, passing_style::move)));
            }
        }
        // A member a metafunction already reported, as a `const` union
        // alternative, is reported once.
        const auto reported_at_member = std::ranges::any_of(diagnostics,
            [&](const diagnostic& earlier) {
                return earlier.span.begin.line == object->span.begin.line &&
                    earlier.span.begin.column == object->span.begin.column;
            });
        if (kind.empty() || reported_at_member || !reported.insert(&*object).second) continue;
        const auto name = "'" + object->name + "'";
        auto origin = std::string{};
        auto hint = std::string{" - write the functions explicitly"};
        if (!function.generated_by.empty() ||
            (from != type.members.end() && !from->generated_by.empty())) {
            const auto& metafunction = !function.generated_by.empty() ? function.generated_by
                                                                      : from->generated_by;
            origin = " that @" + metafunction + " generates";
            hint = metafunction == "linear"
                ? " - write that assignment, which may leave " + name + " as it is with '" +
                    object->name + " = _;'"
                : copy_constructible
                ? " - @copy_constructible generates the copy and move constructors without "
                  "the assignments"
                : " - '" + object->type.text + "' has no copy constructor either, so a "
                  "type holding it cannot be copied";
        }
        else if (!function.is_generated) {
            origin = " at " + std::to_string(function.span.begin.line) + ":" +
                std::to_string(function.span.begin.column) + ", which sets it from " +
                (initializer.value.starts_with("that.") ? "'that'," : "its default initializer,");
            hint = " - leave it as it is with '" + object->name + " = _;' in that operator=";
        }
        else if (from != type.members.end()) {
            const auto position = std::to_string(from->span.begin.line) + ":" +
                std::to_string(from->span.begin.column);
            origin = " generated from the operator= at " + position;
            if (is_assignment(*from)) {
                hint = " - leave it as it is with '" + object->name + " = _;' in that operator=";
            }
            else {
                hint = " - write 'operator=: (out this, move that) = { }' too, so that no "
                       "assignment is generated";
            }
        }
        diagnostics.push_back({"generated-assignment-member", diagnostic_severity::error,
            object->span,
            name + " is " + std::string{kind} + ", so the '" + assignment_signature(function) +
                "'" + origin + (kind == "a reference" ? " cannot rebind it" : " cannot assign it") +
                hint});
    }
}

// As upstream, each constructor and `operator=` assignment sets the bases and
// data members in declaration order: from a leading `name = value;` (or
// `Base = value;`) statement, else from `that` in a copy or move, else from the
// declared initializer, which an assignment sets explicitly and a constructor
// leaves to Cpp1. A member set by none of these is diagnosed.
auto apply_member_initialization(const ir_program& program, const alias_names& aliases,
                                 ir_declaration& type, std::vector<diagnostic>& diagnostics)
    -> void {
    // The default initializers diagnosed for each function position, which a
    // constructor and the assignment generated from it share.
    auto hidden =
        std::set<std::pair<const ir_declaration*, std::pair<std::uint32_t, std::uint32_t>>>{};
    auto objects = std::vector<const ir_declaration*>{};
    for (const auto& member : type.members) {
        if (is_instance_object(member)) objects.push_back(&member);
    }
    // A constructor inherited by `using B::operator=;` or `using B::B;` sets
    // only the bases, so each data member needs a default initializer.
    const auto inherits = std::find_if(type.members.begin(), type.members.end(),
        [](const ir_declaration& member) {
            if (member.scope != declaration_scope::type_scope) return false;
            auto name = std::string_view{member.using_name};
            if (name.ends_with("::operator=")) return true;
            const auto last = name.rfind("::");
            if (last == std::string_view::npos) return false;
            const auto constructor = name.substr(last + 2);
            name = name.substr(0, last);
            if (name.ends_with('>')) name = name.substr(0, name.find('<'));
            const auto previous = name.rfind("::");
            return name.substr(previous == std::string_view::npos ? 0 : previous + 2) ==
                constructor;
        });
    if (inherits != type.members.end()) {
        for (const auto* object : objects) {
            if (is_base_member(*object) || !object->body.empty() || object->is_generated ||
                !object->generated_by.empty()) {
                continue;
            }
            diagnostics.push_back({"member-not-initialized", diagnostic_severity::error,
                object->span,
                "'" + (object->name == anonymous_object_name(object->span.begin)
                           ? std::string{"_"} : object->name) +
                    "' needs a default initializer, since 'using " + inherits->using_name +
                    ";' inherits constructors that do not initialize it"});
        }
    }
    auto unassignable_reported = std::set<const ir_declaration*>{};
    for (auto& function : type.members) {
        if (function.kind != declaration_kind::function || !function.cpp1_body.empty()) {
            continue;
        }
        const auto has_that = that_parameter(function) != nullptr;
        const auto is_assignment = cppfrontier::is_assignment(function);
        // A constructor, and the assignment generated from one, set a member
        // that `member = _;` skips from its default initializer.
        const auto skip_takes_default = !is_assignment || (function.is_generated && [&] {
            const auto from = generated_from(type, function);
            return from != type.members.end() && is_constructor(*from);
        }());
        if (!is_assignment && !initializes_members(function)) continue;
        // An expression body is a single statement.
        if (!function.function_statements && !function.body.empty()) {
            auto body = std::make_shared<function_body>();
            auto& statement = body->statements.emplace_back(
                std::make_unique<cppfrontier::statement>(statement_kind::expression));
            statement->span = function.span;
            statement->as<statement::expression_form>().text = std::move(function.body);
            function.function_statements = std::move(body);
            function.body = {};
        }
        const auto* statements = function.function_statements
            ? &function.function_statements->statements : nullptr;
        auto& target = is_assignment ? function.that_assignments : function.member_initializers;
        auto initializers = std::vector<ir_declaration::member_initializer>{};
        auto next = std::size_t{0};
        // A constructor's preconditions precede the first value it initializes
        // a member with, its declared initializer included.
        const auto checks_preconditions = std::any_of(function.contracts.begin(),
            function.contracts.end(), [](const function_contract& contract) {
                return !contract.is_post && contract.group != "unevaluated";
            });
        // Leading `out` parameter initializations are kept with the next member's.
        const auto out_initialization = [&]() -> const statement* {
            if (statements == nullptr || next >= statements->size()) return nullptr;
            const auto& candidate = *(*statements)[next];
            for (const auto& parameter : function.parameters) {
                if (parameter.passing == passing_style::out && parameter.name != "this" &&
                    member_initializer(candidate, parameter.name)) {
                    return &candidate;
                }
            }
            return nullptr;
        };
        // A default initializer that the function evaluates is diagnosed when a
        // parameter or template parameter of it hides a name that the
        // initializer uses, other than after `.`, `..` or `::` or one it declares.
        const auto check_hidden = [&](const ir_declaration& object) {
            const auto& tokens = object.body.tree().tokens;
            auto declared = std::unordered_set<std::string_view>{};
            for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
                if (tokens[index + 1].text == ":") declared.insert(tokens[index].text);
            }
            for (std::size_t index = 0; index < tokens.size(); ++index) {
                const auto& name = tokens[index].text;
                if (declared.contains(name) ||
                    (index > 0 && (tokens[index - 1].text == "." ||
                                   tokens[index - 1].text == ".." ||
                                   tokens[index - 1].text == "::"))) {
                    continue;
                }
                const auto hides = [&](const auto& parameter) {
                    return parameter.name == name && name != "this" && name != "that";
                };
                if (std::ranges::any_of(function.parameters, hides) ||
                    std::ranges::any_of(function.template_parameters, hides)) {
                    if (!hidden.insert({&object, {function.span.begin.line,
                                                  function.span.begin.column}}).second) {
                        return;
                    }
                    const auto& member = is_base_member(object) ? object.type.text : object.name;
                    diagnostics.push_back({"parameter-hides-default", diagnostic_severity::error,
                        object.span,
                        "the default initializer of '" + member + "' names '" + name +
                        "', which a parameter of the operator= at " +
                        std::to_string(function.span.begin.line) + ":" +
                        std::to_string(function.span.begin.column) +
                        " that sets it from this initializer hides - rename the parameter"});
                    return;
                }
            }
        };
        auto set_members = std::unordered_set<std::string_view>{};
        for (const auto& set : target) set_members.insert(set.member);
        for (const auto* object : objects) {
            if (set_members.contains(object->name)) continue;
            while (const auto* statement = out_initialization()) {
                initializers.push_back({{}, {}, false, statement->id});
                ++next;
            }
            // An assignment sets a helper-held member directly through its using-declaration.
            const auto is_helper = !object->base_helper.empty();
            const auto as_base = is_base_member(*object) || (is_helper && !is_assignment);
            const auto* statement = statements != nullptr && next < statements->size()
                ? (*statements)[next].get() : nullptr;
            const auto value = statement == nullptr ? std::nullopt
                : is_base_member(*object) ? base_initializer(*statement, object->type.text)
                : member_initializer(*statement, object->name);
            const auto takes_default = value && *value == "_" && skip_takes_default;
            if (takes_default) ++next;
            if (takes_default && object->body.empty()) {
                if (!function.is_generated && !object->is_generated) {
                    const auto& base_or_name =
                        is_base_member(*object) ? object->type.text : object->name;
                    diagnostics.push_back({
                        "member-not-initialized", diagnostic_severity::error, statement->span,
                        "in operator=, '" + base_or_name + " = _;' leaves '" + base_or_name +
                        "' uninitialized, since it does not have a default initializer - only "
                        "an assignment ('inout this') may skip setting a member"});
                }
            }
            else if (value && !takes_default) {
                ++next;
                if (*value != "_") {
                    initializers.push_back({as_base ? base_type(*object) : object->name,
                                            *value, as_base, statement->id, false,
                                            is_base_member(*object) ? type_id{} : object->type});
                }
            }
            else if (has_that && !takes_default) {
                initializers.push_back(as_base
                    ? ir_declaration::member_initializer{base_type(*object), "that", true}
                    : ir_declaration::member_initializer{
                          object->name, "that." + cpp1_identifier(object->name), false, {},
                          false, object->type});
            }
            else if (!object->body.empty()) {
                const auto begin = object->body.position_of(0);
                const auto line = begin && begin->column < generated_column ? begin->line : 0;
                if (is_assignment) {
                    // A data member a metafunction generated, such as a
                    // union's storage, is left to the functions it generated.
                    // A member keeps its type, which a list or a grouped value
                    // initializes.
                    const auto& value = object->body.source();
                    if (object->generated_by.empty()) {
                        check_hidden(*object);
                        initializers.push_back(is_base_member(*object)
                            ? ir_declaration::member_initializer{object->type.text, value, true,
                                                                 {}, false, {}, line}
                            : ir_declaration::member_initializer{object->name, value, false, {},
                                                                 false, object->type, line});
                    }
                }
                else if (is_base_member(*object)) {
                    check_hidden(*object);
                    initializers.push_back({object->type.text, object->body.source(), true, {},
                                            false, {}, line});
                }
                else if (is_helper) {
                    check_hidden(*object);
                    initializers.push_back({object->base_helper, object->body.source(), true, {},
                                            false, object->type, line});
                }
                else if (checks_preconditions && !is_empty_list(object->body)) {
                    check_hidden(*object);
                    initializers.push_back({object->name, object->body.source(), false, {},
                                            false, object->type, line});
                }
            }
            else if (statements != nullptr && !function.is_generated && !object->is_generated) {
                // A base is initialized by its type name; a metafunction
                // initializes the members it generates.
                const auto& base_or_name =
                    is_base_member(*object) ? object->type.text : object->name;
                const auto position = std::to_string(object->span.begin.line) + ":" +
                    std::to_string(object->span.begin.column);
                // The statement here may set a member declared earlier, too late.
                auto late = std::string{};
                for (const auto* earlier : objects) {
                    if (earlier == object) break;
                    const auto& earlier_name =
                        is_base_member(*earlier) ? earlier->type.text : earlier->name;
                    if (statement != nullptr &&
                        (is_base_member(*earlier) ? base_initializer(*statement, earlier_name)
                                                  : member_initializer(*statement, earlier_name))) {
                        late = " - '" + earlier_name + " = ...' comes too late, since the "
                            "statements that begin the body set the members in declaration order";
                    }
                }
                // A generated default constructor is reported at the member.
                const auto defaulted = function.special_member ==
                    ir_declaration::special_member_kind::defaulted_default_constructor;
                diagnostics.push_back({
                    "member-not-initialized", diagnostic_severity::error,
                    statement != nullptr ? statement->span : defaulted ? object->span
                                                                      : function.span,
                    defaulted
                        ? "a value type's generated default constructor cannot initialize '" +
                            (object->name == anonymous_object_name(object->span.begin)
                                 ? "_' at " + position : base_or_name + "'") +
                            " - give it a default initializer, or write a default "
                            "constructor 'operator=: (out this)'"
                    : object->name == anonymous_object_name(object->span.begin)
                        ? "in operator=, the type scope object '_' at " + position +
                            " needs a default initializer, since no statement can name it"
                        : "in operator=, expected '" + base_or_name + " = ...' initialization "
                          "statement (because " +
                          (is_base_member(*object) ? "base '" : "type scope object '") +
                          base_or_name + "' does not have a default initializer)" + late});
            }
        }
        const auto initialized = next;
        // A base is set, and a member skipped, only by a leading statement, in
        // declaration order, not by a later one or one in a nested block.
        const auto check_late = [&](const statement& statement) {
            for (const auto* object : objects) {
                const auto late = is_base_member(*object)
                    ? base_initializer(statement, object->type.text).has_value()
                    : member_initializer(statement, object->name) == "_";
                if (late) {
                    diagnostics.push_back({"base-initialization-order",
                        diagnostic_severity::error, statement.span,
                        "in operator=, '" + (is_base_member(*object)
                            ? object->type.text + " = ..." : object->name + " = _;") +
                        "' must be among the statements that begin the body, which set the "
                        "bases and data members in declaration order"});
                }
            }
        };
        for (auto index = std::size_t{0}; statements != nullptr && !function.is_generated &&
                 index < statements->size(); ++index) {
            const auto& statement = *(*statements)[index];
            if (index >= initialized) check_late(statement);
            for_each_nested_list(statement, [&](const auto& nested) {
                ir_detail::visit_statements(nested, check_late);
            });
        }
        function.initializer_statements = initialized;
        target.insert(target.begin(), initializers.begin(), initializers.end());
        if (is_assignment) {
            check_generated_assignment(program, aliases, type, function, unassignable_reported,
                                       diagnostics);
            check_recursive_assignment(type, function, diagnostics);
        }
    }
}

// The mentions of `that` in a function: the data members read as `that.name`,
// and whether `that` is also used otherwise. The captures of the function
// expressions in `expressions` are mentions where they appear.
struct that_mentions final {
    const std::vector<function_expression>& expressions;
    std::set<std::string, std::less<>> members;
    bool whole = false;
    // The `Base = that;` statements, which read only the base.
    std::set<statement_id> skipped;
};

auto add_that_mentions(const expression_text& parsed, that_mentions& output) -> void {
    const auto& tokens = parsed.tokens;
    const auto text = [&](std::size_t index) {
        return index < tokens.size() ? std::string_view{tokens[index].text} : std::string_view{};
    };
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        if (tokens[index].kind == expression_token_kind::string) {
            for (const auto& expression : interpolated_expressions(tokens[index].text)) {
                add_that_mentions(parse_expression_text(expression), output);
            }
            continue;
        }
        if (is_function_expression_name(text(index))) {
            const auto* found = find_function_expression(output.expressions, text(index));
            if (found == nullptr) continue;
            for (const auto& capture : found->captures) {
                add_that_mentions(capture.expression.tree(), output);
            }
            continue;
        }
        const auto previous = index > 0 ? text(index - 1) : std::string_view{};
        if (text(index) != "that" || previous == "." || previous == "::" || previous == "->") {
            continue;
        }
        if (text(index + 1) == "." && index + 2 < tokens.size() &&
            tokens[index + 2].kind == expression_token_kind::identifier && text(index + 3) != "(") {
            output.members.emplace(text(index + 2));
        }
        else {
            output.whole = true;
        }
    }
}

auto add_that_mentions(const statement_list& statements, that_mentions& output) -> void {
    ir_detail::visit_statements(statements, [&](const statement& value) {
        if (output.skipped.contains(value.id)) return;
        std::visit([&](const auto& form) {
            using form_type = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<form_type, statement::expression_form> ||
                          std::is_same_v<form_type, statement::declaration_form>) {
                add_that_mentions(form.text.tree(), output);
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                add_that_mentions(form.initializer.tree(), output);
            }
            else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    add_that_mentions(parameter.initializer.tree(), output);
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                add_that_mentions(form.condition.tree(), output);
            }
            else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                add_that_mentions(form.condition.tree(), output);
                add_that_mentions(form.next.tree(), output);
            }
            else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                add_that_mentions(parse_expression_text(form.group), output);
                add_that_mentions(form.condition.tree(), output);
                add_that_mentions(form.message.tree(), output);
                for (const auto& flag : form.flags) add_that_mentions(flag.tree(), output);
            }
        }, value.form);
    });
}

// A move function's generated `member = that.member` and its generated or
// written `Base = that` move from `that`, as a Cpp1 defaulted move does,
// unless the function also reads that part of `that`: a mention of
// `that.member` keeps that member's copy, and any other use of `that` keeps
// all of them.
auto apply_moves_from_that(const ir_program& program, ir_declaration& type) -> void {
    auto own_members = std::set<std::string, std::less<>>{};
    for (const auto& member : type.members) {
        if (is_data_member(member)) own_members.insert(member.name);
    }
    for (auto& function : type.members) {
        const auto* that = function.kind == declaration_kind::function
            ? that_parameter(function) : nullptr;
        if (that == nullptr || that->passing != passing_style::move) continue;
        auto mentions = that_mentions{program.function_expressions};
        const auto base_from_that = [](const ir_declaration::member_initializer& initializer) {
            return initializer.is_base && initializer.value == "that";
        };
        for (const auto* list : {&function.member_initializers, &function.that_assignments}) {
            for (const auto& initializer : *list) {
                if (initializer.source && base_from_that(initializer)) {
                    mentions.skipped.insert(*initializer.source);
                }
            }
        }
        if (function.function_statements) {
            add_that_mentions(function.function_statements->statements, mentions);
        }
        for (const auto& contract : function.contracts) {
            add_that_mentions(parse_expression_text(contract.group), mentions);
            add_that_mentions(contract.condition.tree(), mentions);
            add_that_mentions(contract.message.tree(), mentions);
            for (const auto& flag : contract.flags) add_that_mentions(flag.tree(), mentions);
            // A constructor takes its postcondition captures after its member initializers.
            if (is_constructor(function)) {
                for (const auto& capture : contract.captures) {
                    add_that_mentions(capture.expression.tree(), mentions);
                }
            }
        }
        if (mentions.whole) continue;
        const auto reads_only_own_members = std::all_of(mentions.members.begin(),
            mentions.members.end(), [&](const auto& name) { return own_members.contains(name); });
        for (auto* list : {&function.member_initializers, &function.that_assignments}) {
            for (auto& initializer : *list) {
                if (initializer.source && !base_from_that(initializer)) continue;
                if (base_from_that(initializer)) {
                    // A data member held in a helper base is read by its own name.
                    const auto helper = std::find_if(type.members.begin(), type.members.end(),
                        [&](const auto& member) {
                            return !member.base_helper.empty() &&
                                member.base_helper == initializer.member;
                        });
                    initializer.move_that = helper != type.members.end()
                        ? !mentions.members.contains(helper->name) : reads_only_own_members;
                }
                else if (!initializer.is_base && !mentions.members.contains(initializer.member) &&
                         initializer.value == "that." + cpp1_identifier(initializer.member)) {
                    initializer.value = "cpp2::move(that)." + cpp1_identifier(initializer.member);
                }
            }
        }
    }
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

// A type with a virtual function and no written destructor gets a public
// virtual one, or makes the one a metafunction generates, as `@union`'s,
// virtual, unless it is final, so no object is destroyed through it as a base. Where Cpp1 writes the copy and move functions, which a declared
// destructor drops or deprecates, they are defaulted, as is the default
// constructor of a type without a constructor, which the defaulted copy
// constructor drops.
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

// `@interface`: bases, public pure virtual functions only, a default
// constructor, protected copy and move, and a virtual destructor. With `default_bodies`
// (experiment `interface-defaults`), a function with a body is virtual with
// that body as its default, and the default constructor is protected when no
// function is pure, so the type is still not instantiable.
auto apply_interface(ir_program& program, ir_declaration& declaration,
                     std::vector<diagnostic>& diagnostics, bool default_bodies) -> void {
    const auto error = [&](const ir_declaration& member, std::string code, std::string message) {
        member_error(diagnostics, declaration, "interface", member, std::move(code),
                     std::move(message));
    };
    // It exists to be derived from and overridden.
    if (declaration.is_final) {
        diagnostics.push_back({"interface-final", diagnostic_severity::error, declaration.span,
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
                error(member, "interface-final",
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

// `@polymorphic_base`: no copy or move, and a destructor that is public and
// virtual (generated when missing) or protected and nonvirtual. A function
// without an access specifier is public, as upstream marks it.
auto apply_polymorphic_base(ir_program& program, ir_declaration& declaration,
                            std::vector<diagnostic>& diagnostics) -> void {
    auto has_destructor = false;
    for (auto& member : declaration.members) {
        if (member.kind == declaration_kind::function &&
            member.access == access_kind::default_access) {
            member.access = access_kind::public_access;
        }
        if (is_copy_or_move(member)) {
            member_error(diagnostics, declaration, "polymorphic_base", member,
                         "polymorphic-base-copy-or-move",
                         "polymorphic base types may not copy or move; consider a virtual "
                         "clone() instead");
        }
        if (member.special_member != ir_declaration::special_member_kind::destructor) continue;
        has_destructor = true;
        const auto is_protected = member.access == access_kind::protected_access;
        if (member.access == access_kind::private_access ||
            is_virtual_function(member) == is_protected) {
            member_error(diagnostics, declaration, "polymorphic_base", member,
                         "polymorphic-base-destructor",
                         "a polymorphic base type destructor must be public and virtual, or "
                         "protected and nonvirtual");
        }
    }
    if (!has_destructor) add_member(program, declaration, make_virtual_destructor(declaration));
}

auto apply_copy_constructible(ir_program& program, ir_declaration& declaration,
                              std::vector<diagnostic>& diagnostics) -> void {
    if (deletes_copy(declaration, "copy_constructible", diagnostics)) return;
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

// The comparison category required by an ordering metaclass, or empty.
auto ordering_of(std::string_view metaclass) -> std::string_view {
    if (metaclass == "ordered" || metaclass == "value") return "strong_ordering";
    if (metaclass == "weakly_ordered" || metaclass == "weakly_ordered_value") {
        return "weak_ordering";
    }
    if (metaclass == "partially_ordered" || metaclass == "partially_ordered_value") {
        return "partial_ordering";
    }
    return {};
}

// The type of the parameter after `this` of `member`, without a top-level
// `const`, as `copy o: const T` takes a `T`.
auto compared_type(const ir_declaration& member) -> const type_id& {
    const auto* type = &member.parameters[1].type;
    while (type->kind == type_kind::constant && !type->children.empty()) {
        type = &type->children.front();
    }
    return *type;
}

// Whether the member function `member` of `type` takes `that`, or a parameter
// of the type, after `this`.
auto compares_with_that(const ir_program& program, const ir_declaration& type,
                        const ir_declaration* parent, const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::function && member.parameters.size() == 2 &&
        (that_parameter(member) != nullptr ||
         names_own_type(program, type, parent, compared_type(member)));
}

// Whether a data member of type `type`, written in `scope` whose enclosing
// declaration is `parent`, is only partially ordered, which deletes a
// memberwise strong or weak `operator<=>`: of a floating-point type, which NaN
// leaves partially ordered, a standard pair, tuple, optional, array, variant,
// sequence or ordered associative container or a stack or queue holding one,
// an alias of one, or a type of
// this program that is `@partially_ordered` or `@partially_ordered_value`, or
// `@ordered`, `@weakly_ordered`, `@value` or `@weakly_ordered_value` without
// an `operator<=>` from `that` and with such a data member. In a template,
// `arguments` says whether each of its parameters is.
auto is_partially_ordered(const ir_program& program, const ir_declaration& scope,
                          const ir_declaration* parent, const type_id& type,
                          partially_ordered_types& known,
                          const std::map<std::string, bool>* arguments = nullptr) -> bool {
    static const auto floating = std::set<std::string_view>{
        "float", "double", "longdouble", "long double", "f32", "f64"};
    static const auto std_floating = std::set<std::string_view>{
        "float16_t", "float32_t", "float64_t", "float128_t", "bfloat16_t", "float_t",
        "double_t"};
    // Each standard type compared by its element arguments, the leading
    // ones (0 for all), and not by a comparator or allocator.
    static const auto holders = std::map<std::string_view, std::size_t>{
        {"pair", 0}, {"tuple", 0}, {"optional", 0}, {"array", 0}, {"variant", 0},
        {"vector", 1}, {"deque", 1}, {"list", 1}, {"forward_list", 1}, {"set", 1},
        {"multiset", 1}, {"stack", 1}, {"queue", 1}, {"map", 2}, {"multimap", 2}};
    if ((type.kind == type_kind::constant || type.kind == type_kind::pack) &&
        !type.children.empty()) {
        return is_partially_ordered(program, scope, parent, type.children.front(), known,
                                    arguments);
    }
    if (floating.contains(type.text)) return true;
    if (type.kind != type_kind::name || type.components.empty()) return false;
    const auto& last = type.components.back();
    if (arguments != nullptr && !type.is_global && type.components.size() == 1 &&
        !last.has_arguments) {
        if (const auto found = arguments->find(last.identifier); found != arguments->end()) {
            return found->second;
        }
    }
    if (type.components.size() == 2 && type.components.front().identifier == "std") {
        if (std_floating.contains(last.identifier)) return true;
        if (const auto holder = holders.find(last.identifier); holder != holders.end()) {
            const auto count = holder->second == 0 ? last.arguments.size() : holder->second;
            return std::ranges::any_of(last.arguments | std::views::take(count),
                [&](const type_id& argument) {
                    return is_partially_ordered(program, scope, parent, argument, known,
                                                arguments);
                });
        }
    }
    const auto* declared = find_type_declaration(program, scope, parent, type, true);
    if (declared == nullptr) return false;
    const auto path = declaration_path(program.declarations, *declared);
    const auto* declared_parent = path.size() < 2 ? nullptr : path[path.size() - 2];
    // An alias names a type in its enclosing type's scope.
    const auto& inner_scope = !declared->alias.empty() && declared_parent != nullptr &&
            declared_parent->kind == declaration_kind::type
        ? *declared_parent : *declared;
    // A template, an alias template or a type template, `vec2<double>` or
    // `box<double>`, is read with its arguments, or their defaults, in place
    // of its parameters, and so is a type nested in one, `outer<double>::inner`
    // or `inner` written in `outer`.
    const auto partial = [&](const type_id& argument) {
        return is_partially_ordered(program, scope, parent, argument, known, arguments);
    };
    auto parameters = arguments != nullptr && std::ranges::find(path, &scope) != path.end()
        ? *arguments : std::map<std::string, bool>{};
    const auto bind = [&](const ir_declaration& declaration, const type_name_component& component) {
        for (auto index = std::size_t{0}; index < declaration.template_parameters.size(); ++index) {
            const auto& parameter = declaration.template_parameters[index];
            parameters[parameter.name] = parameter.is_variadic
                ? std::ranges::any_of(component.arguments | std::views::drop(index), partial)
                : index < component.arguments.size() ? partial(component.arguments[index])
                : !parameter.default_type.empty() &&
                    is_partially_ordered(program, inner_scope, declared_parent,
                                         parameter.default_type, known, &parameters);
        }
    };
    for (auto index = std::size_t{1};
         index < type.components.size() && index < path.size(); ++index) {
        const auto& component = type.components[type.components.size() - 1 - index];
        if (component.has_arguments) bind(*path[path.size() - 1 - index], component);
    }
    bind(*declared, last);
    auto flags = std::string{};
    for (const auto& [name, value] : parameters) flags += value ? '1' : '0';
    // A type is visited once for each of the flags of its arguments, by its
    // symbol, which a generated type does not have yet; one that holds itself
    // is not partially ordered through itself.
    const auto key = std::pair{declared->symbol, flags};
    if (declared->symbol != invalid_symbol) {
        if (const auto found = known.find(key); found != known.end()) return found->second;
        known[key] = false;
    }
    const auto has = [&](std::string_view name) { return has_metaclass(*declared, name); };
    auto result = has("partially_ordered") || has("partially_ordered_value");
    // An alias, `real: type == double;`, is the type it names.
    if (!declared->alias.empty()) {
        result = is_partially_ordered(program, inner_scope, declared_parent,
                                      parse_type(declared->alias), known, &parameters);
    }
    else if (!result && (has("ordered") || has("weakly_ordered") || has("value") ||
                         has("weakly_ordered_value"))) {
        result = std::ranges::none_of(declared->members, [&](const ir_declaration& member) {
                return !member.is_generated && member.name == "operator<=>" &&
                    compares_with_that(program, *declared, declared_parent, member);
            }) &&
            std::ranges::any_of(declared->members, [&](const ir_declaration& member) {
                return is_data_member(member) &&
                    is_partially_ordered(program, *declared, declared_parent, member.type, known,
                                         &parameters);
            });
    }
    if (declared->symbol != invalid_symbol) known[key] = result;
    return result;
}

// `@ordered` and its variants: a user-written `operator<=>` must return the
// category; without one from `that`, a defaulted memberwise one is generated,
// so the type's objects compare with each other. A written one
// from `that` with a body, which Cpp1 gives no `==`, gets an `operator==`
// from it unless one from `that` is written, so the type has every comparison.
auto apply_ordered(ir_program& program, ir_declaration& declaration,
                   const ir_declaration* parent, std::string_view name,
                   partially_ordered_types& partially_ordered,
                   const experiment_set& experiments, std::vector<diagnostic>& diagnostics)
    -> void {
    const auto ordering = ordering_of(name);
    const auto from_that = [&](const ir_declaration& member) {
        return compares_with_that(program, declaration, parent, member);
    };
    auto has_spaceship = false;
    auto has_equality = false;
    auto needs_equality = false;
    for (const auto& member : declaration.members) {
        if (member.kind != declaration_kind::function) continue;
        has_equality = has_equality || (member.name == "operator==" && from_that(member));
        if (member.name != "operator<=>") continue;
        has_spaceship = has_spaceship || from_that(member);
        needs_equality = needs_equality ||
            ((!member.body.empty() || member.function_statements) && from_that(member));
        // As upstream, any return type spelled with the category is accepted.
        if (member.type.text.find(ordering) == std::string::npos) {
            member_error(diagnostics, declaration, name, member, "ordered-return-type",
                         "operator<=> must return std::" + std::string{ordering});
        }
    }
    if (needs_equality && !has_equality) {
        add_generated_members(program, declaration,
                              "operator==: (this, that) -> bool = (this <=> that) == 0;",
                              experiments, diagnostics);
    }
    if (has_spaceship) return;
    // Its alternatives share storage, which a memberwise comparison cannot read.
    if (has_metaclass(declaration, "union")) {
        diagnostics.push_back({"union-memberwise", diagnostic_severity::error, declaration.span,
            "a @union cannot be @" + std::string{name} + " without an operator<=> from "
            "'that': its alternatives share storage, which a memberwise comparison cannot "
            "read"});
        return;
    }
    // A partially ordered member deletes the memberwise strong or weak `<=>`.
    if (ordering != "partial_ordering") {
        for (const auto& member : declaration.members) {
            if (!is_data_member(member) ||
                !is_partially_ordered(program, declaration, parent, member.type,
                                      partially_ordered)) {
                continue;
            }
            const auto partial = name.ends_with("value") ? "@partially_ordered_value"
                                                         : "@partially_ordered";
            diagnostics.push_back({"ordered-floating-member", diagnostic_severity::warning,
                member.span,
                "'" + member.name + "' is a " + member.type.text + ", which is only "
                "partially ordered, so the memberwise operator<=> of this @" +
                std::string{name} + " type is deleted - use " + partial +
                ", or write operator<=>"});
            break;
        }
    }
    auto spaceship = ir_declaration{};
    spaceship.kind = declaration_kind::function;
    spaceship.name = "operator<=>";
    spaceship.type = parse_type("std::" + std::string{ordering});
    spaceship.scope = declaration_scope::type_scope;
    spaceship.access = access_kind::public_access;
    spaceship.span = declaration.span;
    spaceship.is_generated = true;
    spaceship.parameters = {
        parameter{passing_style::in, parse_type(declaration.name), "this"},
        parameter{passing_style::in, parse_type(declaration.name), "that"},
    };
    add_member(program, declaration, std::move(spaceship));
}

// `@hashable`: `hash()` combines the hash of each base and data member, a
// `const` or reference one by the hash of its type without them.
auto apply_hashable(ir_program& program, const alias_names& aliases,
                    ir_declaration& declaration, std::vector<diagnostic>& diagnostics) -> void {
    // Its alternatives share storage, which a memberwise hash cannot read.
    if (has_metaclass(declaration, "union")) {
        diagnostics.push_back({
            "union-memberwise", diagnostic_severity::error, declaration.span,
            "a @union cannot be @hashable: its alternatives share storage"});
        return;
    }
    auto body = std::make_shared<function_body>();
    // The function as Cpp2, for `@print`.
    auto printed = std::string{"hash: (this) -> std::size_t = {\n    ret: std::size_t = 0;\n"};
    const auto add_statement = [&](statement_kind kind, std::string text) {
        printed += (kind == statement_kind::return_statement ? "    return " : "    ") + text + ";\n";
        auto& added = body->statements.emplace_back(std::make_unique<statement>(kind));
        added->span = declaration.span;
        added->as<statement::expression_form>().text = parsed_expression{std::move(text)};
    };
    auto result = std::make_unique<statement>(statement_kind::declaration_statement);
    result->span = declaration.span;
    auto& ret = result->as<statement::declaration_form>().declaration.emplace();
    ret.name = "ret";
    ret.type = parse_type("std::size_t");
    ret.initializer = parsed_expression{"0"};
    body->statements.push_back(std::move(result));
    for (const auto& member : declaration.members) {
        if (!is_instance_object(member)) continue;
        // An untyped object reaches `@hashable` only before an `@enum` or `@regex` types it.
        if (member.type.is_wildcard()) {
            diagnostics.push_back({
                "hashable-untyped-member", diagnostic_severity::error, member.span,
                "'@hashable' cannot hash '" + member.name + "', which has no type"});
            return;
        }
        // A pack of bases combines each base's hash.
        if (is_base_member(member) && member.type.kind == type_kind::pack) {
            add_statement(statement_kind::expression, "(cpp2::hash_combine(ret, " +
                member.type.children.front().text + "::hash()), ...)");
            continue;
        }
        const auto type = template_argument_text(member.type);
        add_statement(statement_kind::expression, "cpp2::hash_combine(ret, " +
            (is_base_member(member) ? member.type.text + "::hash()"
                 : "std::hash<" +
                     (unassignable_kind(program, aliases, declaration, member).empty()
                          ? type : "std::remove_cvref_t<" + type + ">") +
                     ">()(this." + code_name(member.name) + ")") +
            ")");
    }
    if (body->statements.size() == 1) {
        diagnostics.push_back({
            "hashable-without-members", diagnostic_severity::error, declaration.span,
            "a hashable type must have at least one data member"});
        return;
    }
    add_statement(statement_kind::return_statement, "ret");
    auto hash = ir_declaration{};
    hash.kind = declaration_kind::function;
    hash.name = "hash";
    hash.type = parse_type("std::size_t");
    hash.scope = declaration_scope::type_scope;
    hash.access = access_kind::public_access;
    hash.span = declaration.span;
    hash.is_generated = true;
    hash.parameters = {parameter{passing_style::in, parse_type(declaration.name), "this"}};
    hash.function_statements = std::move(body);
    add_member(program, declaration, std::move(hash));
    if (declaration.printed) {
        declaration.generated_members.push_back(
            {printed + "}", std::nullopt, {declaration.members.back().symbol}});
    }
}

// What is generated for a type after its metafunctions have run.
enum class member_generation : std::uint8_t {
    all,             // the value set, implicit special members and member initialization
    initialization,  // member initialization only, for the Cpp1 defaults of `@cpp1_rule_of_zero` and `@enum`
    memberwise,      // for `@struct`: member initialization, or all when a later metafunction copies it
    none,            // nothing: the concept a `@trait` becomes, `@impl`/`@given` markers, the alias a `@unit` becomes
};

// types.md: a memberwise `operator<=>` from `that`, without a body and not
// virtual, also gives `==`. Cpp1 declares it only when the type declares no
// other `operator==`, so then the defaulted one is written.
auto add_defaulted_equality(ir_program& program, ir_declaration& declaration,
                            const ir_declaration* parent) -> void {
    const ir_declaration* spaceship = nullptr;
    auto has_equality = false;
    for (const auto& member : declaration.members) {
        if (member.name == "operator==") {
            if (compares_with_that(program, declaration, parent, member)) return;
            has_equality = true;
        }
        if (member.name == "operator<=>" && member.body.empty() &&
            !member.function_statements &&
            compares_with_that(program, declaration, parent, member) &&
            member.parameters.front().this_specifier == virtual_specifier::none) {
            spaceship = &member;
        }
    }
    if (spaceship == nullptr || !has_equality) return;
    auto equality = *spaceship;
    equality.name = "operator==";
    equality.type = parse_type("bool");
    equality.deduction = return_deduction::none;
    equality.is_generated = true;
    add_member(program, declaration, std::move(equality));
}

// The members every type gets after its metafunctions, unless one of them
// leaves the special member functions to Cpp1.
auto finish_type(ir_program& program, const alias_names& aliases, ir_declaration& declaration,
                 const ir_declaration* parent, std::vector<diagnostic>& diagnostics) -> void {
    const auto unassignable = base_without_assignment(program, aliases, declaration, parent);
    if (!has_metaclass(declaration, "singleton")) {
        generate_value_set(program, aliases, declaration, unassignable.empty());
    }
    if (has_metaclass(declaration, "interface")) {
        for (auto& member : declaration.members) {
            if (is_copy_or_move(member)) member.access = access_kind::protected_access;
        }
    }
    // A metafunction that generates the assignments cannot assign a base
    // without one, as it cannot a `const` member; a written one may leave it.
    const auto copier = std::ranges::find_if(declaration.metaclasses, [](const std::string& name) {
        return name == "copyable" || name == "basic_value" || name == "value" ||
            name == "weakly_ordered_value" || name == "partially_ordered_value";
    });
    if (!unassignable.empty() && copier != declaration.metaclasses.end() &&
        !has_assignment(declaration)) {
        const auto base = std::ranges::find_if(declaration.members, [&](const ir_declaration& member) {
            return is_base_member(member) && member.type.text == unassignable;
        });
        diagnostics.push_back({"generated-assignment-member", diagnostic_severity::error,
            base != declaration.members.end() ? base->span : declaration.span,
            "the base '" + unassignable + "' has no assignment, so the 'operator=: (inout "
            "this, that)' that @" + *copier + " generates cannot assign it - "
            "@copy_constructible generates the copy and move constructors without the "
            "assignments"});
    }
    else if (is_value_type(declaration) && !has_assignment(declaration)) {
        add_member(program, declaration, make_copy_assignment(declaration));
    }
    apply_implicit_special_members(program, declaration);
    apply_member_initialization(program, aliases, declaration, diagnostics);
    if (!unassignable.empty()) {
        // A move assignment moves a base that has one, though it has no copy assignment.
        const auto base_member = std::ranges::find_if(declaration.members,
            [&](const ir_declaration& member) {
                return is_base_member(member) && member.type.text == unassignable;
            });
        const auto* unassignable_base = base_member == declaration.members.end() ? nullptr
            : find_type_declaration(program, declaration, parent, base_member->type);
        for (const auto& function : declaration.members) {
            const auto assigns = std::ranges::any_of(function.that_assignments,
                [&](const auto& initializer) {
                    return initializer.is_base && initializer.member == unassignable;
                });
            // An assignment generated from a written one is reported as that.
            const auto from = function.is_generated ? generated_from(declaration, function)
                                                    : declaration.members.end();
            if (!is_assignment(function) || !assigns ||
                (from != declaration.members.end() && !from->is_generated &&
                 is_assignment(*from)) ||
                (that_parameter(function) != nullptr &&
                 that_parameter(function)->passing == passing_style::move &&
                 unassignable_base != nullptr &&
                 declares_from_that(*unassignable_base,
                     ir_declaration::special_member_kind::move_assignment,
                     passing_style::inout, passing_style::move))) {
                continue;
            }
            // One a metafunction generates is reported at the base, once.
            const auto& metafunction = function.generated_by.empty() &&
                    from != declaration.members.end() ? from->generated_by
                                                      : function.generated_by;
            if (!metafunction.empty()) {
                const auto base = std::ranges::find_if(declaration.members,
                    [&](const ir_declaration& member) {
                        return is_base_member(member) && member.type.text == unassignable;
                    });
                diagnostics.push_back({"generated-assignment-member",
                    diagnostic_severity::error,
                    base != declaration.members.end() ? base->span : declaration.span,
                    "the base '" + unassignable + "' has no assignment, so the '" +
                        assignment_signature(function) + "' that @" + metafunction +
                        " generates cannot assign it"});
                break;
            }
            diagnostics.push_back({"generated-assignment-member", diagnostic_severity::error,
                function.span,
                "the base '" + unassignable + "' has no assignment, so the '" +
                    assignment_signature(function) + "' cannot assign it - leave it as it is "
                    "with '" + unassignable + " = _;'"});
        }
    }
    apply_moves_from_that(program, declaration);
    mark_postfix_counterparts(declaration);
    mark_zero_argument_constructors(declaration);
}

// `@cpp1_rule_of_zero`: no copy, move or destructor functions, and nothing
// generated, so Cpp1 provides the special member functions.
auto apply_cpp1_rule_of_zero(const ir_declaration& declaration,
                             std::vector<diagnostic>& diagnostics) -> void {
    for (const auto& member : declaration.members) {
        using kind = ir_declaration::special_member_kind;
        if (is_copy_or_move(member) || member.special_member == kind::destructor ||
            member.special_member == kind::deleted_copy_constructor ||
            member.special_member == kind::deleted_copy_assignment) {
            member_error(diagnostics, declaration, "cpp1_rule_of_zero", member,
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
                "rule-of-zero-base-initializer", diagnostic_severity::error, member.span,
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
                "rule-of-zero-base-initializer", diagnostic_severity::error, member.span,
                "a @cpp1_rule_of_zero type without a constructor initializes '" + member.name +
                    "', declared before a base, in a base of its own, whose initializer "
                    "cannot name '" + std::string{name} + "' of the type - write "
                    "'operator=: (out this)' to initialize it there"});
            break;
        }
    }
}

// `@linear`: a move-only type whose values a function must consume exactly
// once, which `analyze_safety` checks. A copy `operator=` is rejected; a
// missing move constructor or move assignment is generated memberwise, the
// copy functions are deleted, and a type that writes no constructor gets a
// defaulted default constructor, as a `@noncopyable` one does. The argument of
// `@linear<"message">`, at `argument_at`, ends the report of a value that is
// not consumed.
auto apply_linear(ir_program& program, ir_declaration& declaration, source_span argument_at,
                  const experiment_set& experiments, std::vector<diagnostic>& diagnostics) -> void {
    const auto declared = declared_value_set_of(declaration);
    if (const auto* arguments = metaclass_arguments_of(declaration, "linear");
        arguments != nullptr && !arguments->empty() && !detail::message_text(arguments->front())) {
        diagnostics.push_back({
            "metafunction-argument", diagnostic_severity::error, argument_at,
            "the argument of '@linear' is the message for a value that is not consumed, a string "
            "literal without interpolations, as in '@linear<\"call close() instead\">'"});
    }
    for (const auto* copy : {declared.copy_constructor, declared.copy_assignment}) {
        if (copy == nullptr) continue;
        member_error(diagnostics, declaration, "linear", *copy, "linear-copy",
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

// `@noncopyable`: no copy or move functions, and deleted copy functions, so a
// later metafunction cannot make the type copyable.
auto apply_noncopyable(ir_program& program, ir_declaration& declaration,
                       std::vector<diagnostic>& diagnostics) -> void {
    auto valid = true;
    for (const auto& member : declaration.members) {
        if (is_copy_or_move(member)) {
            member_error(diagnostics, declaration, "noncopyable", member,
                         "noncopyable-copy-or-move",
                         "a @noncopyable type must not have operator= with this and that "
                         "parameters");
            valid = false;
        }
    }
    if (valid) add_deleted_copy_members(program, declaration);
}

// `@encapsulated`: no public data members.
auto apply_encapsulated(const ir_declaration& declaration, std::vector<diagnostic>& diagnostics)
    -> void {
    for (const auto& member : declaration.members) {
        if (is_data_member(member) && member.access == access_kind::public_access) {
            member_error(diagnostics, declaration, "encapsulated", member,
                         "encapsulated-public-data",
                         "an @encapsulated type must not have public data members");
        }
    }
}

// What a metafunction applies to: `type`, declared in `parent` (null at file
// scope), and named `name` there.
struct metafunction_context final {
    ir_program& program;
    ir_declaration& type;
    ir_declaration* parent;
    std::string_view name;
    std::vector<diagnostic>& diagnostics;
    // Lowered by a metafunction that leaves members to Cpp1, `lowered_by`.
    member_generation generation = member_generation::all;
    std::string_view lowered_by;
    // Members to add to an enclosing namespace once every type is reflected.
    std::vector<std::pair<ir_declaration*, ir_declaration>>& namespace_members;
    // Declarations to insert after the declaration with the given symbol, in
    // its scope, once every type is reflected.
    std::vector<std::pair<symbol_id, surrounding_declarations>>& surrounding;
    // The types reflected or being reflected.
    std::set<symbol_id>& reflected;
    // The `@trait` types of the program, for `@given`.
    const trait_table& traits;
    // The names of the program's type aliases.
    const alias_names& aliases;
    partially_ordered_types& partially_ordered;
    const experiment_set& experiments;
    // The position of the metafunction being applied in `type.metaclasses`.
    std::size_t index = 0;
    // The names of the functions earlier `@delegate`s of `type` forwarded.
    std::vector<std::string> delegated;

    [[nodiscard]] auto arguments() const -> std::vector<std::string> {
        return index < type.metaclass_arguments.size() ? type.metaclass_arguments[index]
                                                       : std::vector<std::string>{};
    }

    // Where argument `argument` is written, or the type.
    [[nodiscard]] auto argument_span(std::size_t argument) const -> source_span {
        return index < type.metaclass_argument_spans.size() &&
                argument < type.metaclass_argument_spans[index].size()
            ? type.metaclass_argument_spans[index][argument] : type.span;
    }

    auto lower(member_generation value) -> void {
        if (value <= generation) return;
        generation = value;
        lowered_by = name;
    }
};

// The underlying type of a `@newtype<U>`, `@quantity<U>` or `@unit<U, ...>`
// declaration, or empty with a diagnostic.
auto underlying_type_of(const ir_declaration& declaration, std::string_view metaclass,
                        std::vector<diagnostic>& diagnostics) -> std::string {
    const auto* arguments = metaclass_arguments_of(declaration, metaclass);
    auto argument = arguments == nullptr || arguments->empty() ? std::string{}
                                                               : arguments->front();
    if (argument.empty()) {
        diagnostics.push_back({
            "newtype-without-underlying-type", diagnostic_severity::error, declaration.span,
            "'@" + std::string{metaclass} + "' needs the underlying type as its argument, as in '@" +
                std::string{metaclass} + "<i64>'"});
    }
    return argument;
}

auto is_distinct_type_metafunction(std::string_view name) -> bool {
    return name == "newtype" || name == "quantity" || name == "unit";
}

// `@newtype`, `@quantity` and `@unit` generate the whole type, so they combine
// only with `@hashable` and `@delegate`, which add functions over its members
// and so follow it, and `@print`; a `@unit` type, an alias, with `@print` only.
// The first of them reports each other metafunction; false for each of them then.
auto check_distinct_type_composition(metafunction_context& context) -> bool {
    const auto& metaclasses = context.type.metaclasses;
    const auto first = static_cast<std::size_t>(
        std::find_if(metaclasses.begin(), metaclasses.end(),
                     [](const std::string& name) { return is_distinct_type_metafunction(name); }) -
        metaclasses.begin());
    const auto is_unit = metaclasses[first] == "unit";
    auto valid = true;
    for (auto index = std::size_t{0}; index < metaclasses.size(); ++index) {
        const auto& other = metaclasses[index];
        const auto uses_members = !is_unit && (other == "hashable" || other == "delegate");
        if (index == first || other == "print" || (uses_members && index > first)) continue;
        valid = false;
        if (context.index != first) continue;
        context.diagnostics.push_back({
            "newtype-composition", diagnostic_severity::error, context.type.span,
            uses_members
                ? "'@" + other + "' must follow '@" + metaclasses[first] +
                      "', which generates the member it uses"
                : "'@" + other + "' cannot be combined with '@" + metaclasses[first] + "', which " +
                      (is_unit ? "makes the type an alias; only @print can"
                               : "generates the type's members; only @hashable, @delegate and "
                                 "@print can")});
    }
    return valid;
}

// Whether `@newtype`, `@quantity` or `@unit` follows the metafunction being
// applied, which leaves the composition to it.
auto precedes_distinct_type(const metafunction_context& context) -> bool {
    const auto& metaclasses = context.type.metaclasses;
    return std::any_of(metaclasses.begin() + static_cast<std::ptrdiff_t>(context.index) + 1,
                       metaclasses.end(),
                       [](const std::string& name) { return is_distinct_type_metafunction(name); });
}

// Appends to `path` the declarations in `declarations` that `target` is
// nested in, outermost first; true if `target` is found.
auto find_enclosing(const std::vector<ir_declaration>& declarations, const ir_declaration& target,
                    std::vector<const ir_declaration*>& path) -> bool {
    for (const auto& declaration : declarations) {
        if (&declaration == &target) return true;
        path.push_back(&declaration);
        if (find_enclosing(declaration.members, target, path)) return true;
        path.pop_back();
    }
    return false;
}

// Why namespace scope cannot name the type `declaration`, nested in the
// types `enclosing` (outermost first), as a type to deduce from; empty if it
// can.
auto unnamed_at_namespace_scope(const ir_declaration& declaration,
                                const std::vector<const ir_declaration*>& enclosing)
    -> std::string {
    for (auto index = std::size_t{0}; index < enclosing.size(); ++index) {
        const auto& outer = *enclosing[index];
        const auto& inner = index + 1 < enclosing.size() ? *enclosing[index + 1] : declaration;
        if (!outer.template_parameters.empty()) {
            return "it is nested in the template '" + outer.name +
                "', whose template arguments 'k * q' cannot deduce";
        }
        if (inner.access == access_kind::private_access ||
            inner.access == access_kind::protected_access) {
            return "'" + inner.name + "' is a " +
                (inner.access == access_kind::private_access ? "private" : "protected") +
                " member of '" + outer.name + "'";
        }
    }
    return {};
}

// `@newtype<U>`: a distinct type holding one `U` in the private member
// `value`, constructed from a `U` and converted back explicitly (`u as T`,
// `t as U`), copyable, and compared with the underlying type's comparison;
// nothing converts implicitly, so it has no assignment from a `U`.
// `@quantity<U>` adds same-type `+`, `-`, `+=`, `-=`, unary `-`, scaling by a
// `U` and the ratio of two quantities; `k * q` is a function at namespace
// scope, which must be able to name the type. Other operators are the user's,
// as free functions.
auto apply_newtype(metafunction_context& context) -> void {
    auto& declaration = context.type;
    auto& diagnostics = context.diagnostics;
    const auto metaclass = context.name;
    if (!check_distinct_type_composition(context)) return;
    const auto underlying = underlying_type_of(declaration, metaclass, diagnostics);
    if (underlying.empty()) return;
    const auto error = [&](std::string code, std::string message) {
        diagnostics.push_back({std::move(code), diagnostic_severity::error, declaration.span,
                               std::move(message)});
    };
    // The underlying type is that of the member `value`, of an alias and of
    // an `in` parameter, as the generated code declares them.
    auto probe = ir_program{};
    probe.symbols = context.program.symbols;
    if (const auto failed = parse_generated_members(
            "value: " + underlying + ";\ncpp2_newtype_rep: type == " + underlying +
                ";\noperator=: (out this, v: " + underlying + ") = { }",
            declaration, probe, declaration.span, context.experiments).error;
        !failed.empty()) {
        diagnostics.push_back({"newtype-underlying-type", diagnostic_severity::error,
                               context.argument_span(0),
                               "'" + underlying + "' cannot be the underlying type of '@" +
                                   std::string{metaclass} + "', which declares a data member, an "
                                   "alias and an 'in' parameter of that type: " + failed});
        return;
    }
    if (std::any_of(declaration.members.begin(), declaration.members.end(),
                    [](const ir_declaration& member) { return member.name == "value"; })) {
        return error("newtype-member-name", "'@" + std::string{metaclass} + "' generates the "
                     "member 'value' holding the underlying value, so the type cannot declare "
                     "its own");
    }
    const auto is_quantity = metaclass == "quantity";
    // The types `declaration` is nested in, outermost first.
    auto enclosing = std::vector<const ir_declaration*>{};
    if (is_quantity) {
        find_enclosing(context.program.declarations, declaration, enclosing);
        std::erase_if(enclosing, [](const ir_declaration* outer) {
            return outer->kind == declaration_kind::namespace_node;
        });
        if (const auto reason = unnamed_at_namespace_scope(declaration, enclosing); !reason.empty()) {
            return error("quantity-scope", "the 'k * q' operator of a @quantity type is declared "
                         "at namespace scope, which cannot name '" + declaration.name + "': " +
                         reason);
        }
    }
    const auto& name = declaration.name;
    auto text = "value: " + underlying + ";\n"
        "cpp2_newtype_rep: type == " + underlying + ";\n"
        "operator=: (out this, v: " + underlying + ") = { value = v; }\n"
        "operator=: (out this, that) = { value = that.value; }\n"
        "operator<=>: (this, that) -> _;\n";
    if (is_quantity) {
        // Each result is computed by a compound assignment to a `U`, so an
        // integer `U` narrower than `int` wraps, or is checked, like `+=`.
        const auto k = unhiding_name("k", {name});
        const auto r = unhiding_name("r", {name});
        const auto computed = [&](const std::string& type, const std::string& start,
                                  const std::string& update) {
            return " = { " + r + ": " + type + " = " + start + "; " + r + " " + update +
                "; return " + r + "; }\n";
        };
        text += "operator+: (this, that) -> " + name + computed(name, "this", "+= that") +
            "operator-: (this, that) -> " + name + computed(name, "this", "-= that") +
            "operator-: (this) -> " + name + computed(name, "this", "*= -1") +
            "operator+=: (inout this, that) = { value += that.value; }\n"
            "operator-=: (inout this, that) = { value -= that.value; }\n"
            "operator*: (this, " + k + ": " + underlying + ") -> " + name +
                computed(name, "this", "*= " + k) +
            "operator/: (this, " + k + ": " + underlying + ") -> " + name +
                computed(name, "this", "/= " + k) +
            "operator*=: (inout this, " + k + ": " + underlying + ") = { value *= " + k + "; }\n"
            "operator/=: (inout this, " + k + ": " + underlying + ") = { value /= " + k + "; }\n"
            "operator/: (this, that) -> " + underlying +
                computed(underlying, "value", "/= that.value");
    }
    add_generated_members(context.program, declaration, text, context.experiments, diagnostics);
    for (auto& member : declaration.members) {
        member.generates_no_assignment = member.is_generated && member.special_member ==
            ir_declaration::special_member_kind::converting_constructor;
    }
    // Cpp2 spells no conversion function. `t as U` is `cpp2::impl::as_<U>(t)`,
    // which converts a type that declares `cpp2_newtype_rep` by this one.
    const auto cpp1_underlying = render_cpp1_type(
        argument_type(underlying, declaration,
                      context.experiments.enabled("type-operators")), nullptr);
    auto conversions = ir_declaration{};
    conversions.kind = declaration_kind::function;
    conversions.name = "operator " + underlying;
    conversions.scope = declaration_scope::type_scope;
    conversions.access = access_kind::public_access;
    conversions.span = declaration.span;
    conversions.is_generated = true;
    conversions.cpp1_text = "constexpr explicit operator " + cpp1_underlying +
        "() const { return value; }";
    add_member(context.program, declaration, std::move(conversions));
    if (!is_quantity) return;
    // `operator*: <Ts> (k: Q<Ts>::cpp2_newtype_rep, q: Q<Ts>) -> Q<Ts> = q * k;`
    // for the type `Q`, nested as `A::B::Q` in the types `A` and `B`, after
    // the outermost one, where argument-dependent lookup finds it. The template
    // arguments are deduced from `q` only.
    auto self = std::string{};
    for (const auto* outer : enclosing) self += outer->name + "::";
    self += name;
    for (const auto& parameter : declaration.template_parameters) {
        self += (&parameter == &declaration.template_parameters.front() ? "<" : ", ") +
            parameter.name + (parameter.is_variadic ? "..." : "");
    }
    if (!declaration.template_parameters.empty()) self += ">";
    auto scaled = ir_declaration{};
    scaled.kind = declaration_kind::function;
    scaled.name = "operator*";
    scaled.scope = declaration_scope::namespace_scope;
    scaled.span = declaration.span;
    scaled.is_generated = true;
    scaled.template_parameters = declaration.template_parameters;
    scaled.type = parse_type(self);
    auto scalar = parse_type(self + "::cpp2_newtype_rep");
    auto template_names = std::vector<std::string>{};
    for (const auto& parameter : declaration.template_parameters) {
        template_names.push_back(parameter.name);
    }
    mark_dependent_names(scalar, template_names);
    const auto outermost = enclosing.empty() ? name : enclosing.front()->name;
    const auto k = unhiding_name("k", {outermost});
    const auto q = unhiding_name("q", {outermost});
    scaled.parameters = {parameter{passing_style::in, std::move(scalar), k},
                         parameter{passing_style::in, parse_type(self), q}};
    scaled.body = parsed_expression{q + " * " + k};
    auto following = surrounding_declarations{};
    following.after.push_back(std::move(scaled));
    context.surrounding.emplace_back(
        enclosing.empty() ? declaration.symbol : enclosing.front()->symbol, std::move(following));
}

// `@unit<U, L, M, T, I, Th, N, J>`: an alias of `cpp2::quantity<U, cpp2::dims<...>>`
// with the exponents given, in the order of the SI base dimensions, and the
// rest zero; `*` and `/` of quantities add and subtract exponents. The type
// cannot have members of its own, and is distinguished by its underlying type
// and exponents only, so two non-template `@unit` types with the same ones,
// which would name one type, are rejected.
auto apply_unit(metafunction_context& context) -> void {
    auto& declaration = context.type;
    auto& diagnostics = context.diagnostics;
    context.lower(member_generation::none);
    if (!check_distinct_type_composition(context)) return;
    const auto underlying = underlying_type_of(declaration, "unit", diagnostics);
    if (underlying.empty()) return;
    if (!declaration.members.empty()) {
        diagnostics.push_back({
            "unit-with-members", diagnostic_severity::error, declaration.span,
            "a @unit type is an alias of cpp2::quantity and cannot declare members; "
            "use @quantity for a type with members of its own"});
        return;
    }
    constexpr auto dimension_count = 7;
    auto exponents = std::vector<std::string>{};
    const auto& arguments = *metaclass_arguments_of(declaration, "unit");
    for (auto index = std::size_t{1}; index < arguments.size(); ++index) {
        // An integer literal, as an enumerator's value.
        const auto literal = integer_literal(arguments[index]);
        auto value = 0;
        auto parsed = std::from_chars_result{};
        if (literal) {
            const auto& [digits, base] = *literal;
            parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
            if (arguments[index].starts_with('-')) value = -value;
        }
        if (exponents.size() == dimension_count || !literal || parsed.ec != std::errc{}) {
            diagnostics.push_back({
                "unit-dimension", diagnostic_severity::error, declaration.span,
                "'@unit' takes the underlying type and up to " + std::to_string(dimension_count) +
                    " integer exponents, as in '@unit<double, 1, 0, -1>'"});
            return;
        }
        exponents.push_back(std::to_string(value));
    }
    exponents.resize(dimension_count, "0");
    auto dims = std::string{};
    for (const auto& exponent : exponents) dims += (dims.empty() ? "" : ", ") + exponent;
    declaration.alias = "cpp2::quantity<" + underlying + ", cpp2::dims<" + dims + ">>";
    if (!declaration.template_parameters.empty()) return;
    const auto spelling = render_cpp1_type(parse_type(declaration.alias), nullptr);
    const ir_declaration* same = nullptr;
    ir_detail::visit_declarations(context.program.declarations,
        [&](const ir_declaration& other) {
            if (same == nullptr && &other != &declaration && !other.alias.empty() &&
                other.template_parameters.empty() && has_metaclass(other, "unit") &&
                render_cpp1_type(parse_type(other.alias), nullptr) == spelling) {
                same = &other;
            }
        });
    if (same != nullptr) {
        diagnostics.push_back({
            "unit-duplicate", diagnostic_severity::error, declaration.span,
            "'" + declaration.name + "' has the underlying type and exponents of '" +
                same->name + "', so both would name one type; a @unit type is distinguished "
                "by its dimensions only"});
    }
}

// Reflects the generated `type` after its nested types, as `apply_reflection`
// visits types.
auto reflect_nested(metafunction_context& context, ir_declaration& type, ir_declaration* parent)
    -> void {
    for (auto& member : type.members) {
        if (member.kind == declaration_kind::type) reflect_nested(context, member, &type);
    }
    reflect_type(context.program, type, parent, context.namespace_members,
                 context.surrounding, context.reflected, context.traits, context.aliases,
                 context.partially_ordered, context.experiments, context.diagnostics);
}

// Reflects the types a metafunction generated in `context.type`, which were
// added after reflection visited its nested types.
auto reflect_generated_types(metafunction_context& context) -> void {
    for (auto& member : context.type.members) {
        if (member.is_generated && member.kind == declaration_kind::type) {
            reflect_nested(context, member, &context.type);
        }
    }
}

// `@adt`: each bodyless function member `Name: (fields);` is a case, which
// becomes a nested `@struct` with those fields and `==`, so a case is built
// as `Name(fields...)` and may hold move-only fields. The type holds the
// active case in `_value`, a `std::variant` of the cases, converts implicitly
// from each case, has `is_Name()` and `as_Name()` accessors, and unless it
// declares `(out this, that)` is copied and moved as Cpp1 does. `is` and `as` see the variant through
// `cpp2_adt_value()`, which the runtime's `adt` overloads use.
auto apply_adt(metafunction_context& context) -> void {
    auto& program = context.program;
    auto& declaration = context.type;
    auto& diagnostics = context.diagnostics;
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
            member_error(diagnostics, declaration, "adt", member, "adt-case-form",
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
    for (const auto& metaclass : declaration.metaclasses) {
        if (const auto ordering = ordering_of(metaclass); !ordering.empty()) {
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
        text += "operator=: (implicit out this, copy _case: " + name + ") = { _value = _case; }\n"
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
    add_generated_members(program, declaration, text, context.experiments, diagnostics);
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
        !has_metaclass(declaration, "copyable")) {
        context.lower(member_generation::initialization);
    }
}

auto apply_ordered_value(metafunction_context& context) -> void {
    apply_ordered(context.program, context.type, context.parent, context.name,
                  context.partially_ordered, context.experiments, context.diagnostics);
    if (context.name.ends_with("value")) {
        apply_basic_value(context.program, context.type, context.name, context.diagnostics);
    }
}

// As upstream's `@sample_traverser`, a type in a named namespace adds
// `add_1: (x) = x+1;` to that namespace. The reflection trace that upstream
// prints is not reproduced.
auto apply_sample_traverser(metafunction_context& context) -> void {
    auto* parent = context.parent;
    if (parent == nullptr || parent->kind != declaration_kind::namespace_node) return;
    auto add_1 = ir_declaration{};
    add_1.kind = declaration_kind::function;
    add_1.name = "add_1";
    add_1.scope = declaration_scope::namespace_scope;
    add_1.span = {parent->span.end, parent->span.end};
    add_1.is_generated = true;
    add_1.parameters = {parameter{passing_style::in, {}, "x"}};
    add_1.body = parsed_expression{"x+1"};
    context.namespace_members.emplace_back(parent, std::move(add_1));
}

auto declaration_path(const std::vector<ir_declaration>& declarations,
                      const ir_declaration& target) -> std::vector<const ir_declaration*>;
auto declaration_path(const ir_program& program, const ir_declaration& target)
    -> std::vector<const ir_declaration*>;

// The declaration of the type named `type` as seen from `type_scope`, declared
// in `parent` (null at file scope): a nested type, one declared beside it, or
// one at file scope, also of an included header; a qualified name descends from
// where its first component is found. An alias names the type it aliases, as `score: type == score_t;`,
// a using-declaration the type it names, as `using lib::score;`, a namespace
// alias the namespace it names, and a using-directive brings the names of the
// namespace it names into the scope it is in, as an anonymous namespace brings
// its own. Null when no such type is declared in this translation unit.
//
// `followed`: the aliases and using-declarations being followed; one that
// leads back to itself names no type.
auto find_type_declaration(const ir_program& program, const ir_declaration& type_scope,
                           const ir_declaration* parent, const type_id& type, bool keep_alias,
                           chain<const ir_declaration*>& followed) -> const ir_declaration* {
    if (type.kind != type_kind::name || type.components.empty()) return nullptr;
    // A type, or every declaration of a namespace, since a namespace may be reopened.
    using scope = std::vector<const ir_declaration*>;
    // Every namespace declaration with its qualified name, as "::a::b".
    auto namespaces = std::vector<std::pair<std::string, const ir_declaration*>>{};
    const auto collect = [&](const auto& self, const std::vector<ir_declaration>& declarations,
                             const std::string& prefix) -> void {
        for (const auto& declaration : declarations) {
            if (declaration.kind != declaration_kind::namespace_node) continue;
            auto name = prefix + "::" + declaration.name;
            namespaces.emplace_back(name, &declaration);
            self(self, declaration.members, name);
        }
    };
    // The file's own namespaces and its included headers'.
    const auto collect_all = [&] {
        collect(collect, program.declarations, "");
        collect(collect, program.included, "");
    };
    const auto qualified_name_of = [&](const ir_declaration& declaration) -> std::string {
        if (namespaces.empty()) collect_all();
        const auto own = std::find_if(namespaces.begin(), namespaces.end(),
            [&](const auto& entry) { return entry.second == &declaration; });
        return own == namespaces.end() ? std::string{} : own->first;
    };
    const auto declarations_named = [&](const std::string& name) {
        auto result = scope{};
        for (const auto& [qualified, declaration] : namespaces) {
            if (!name.empty() && qualified == name) result.push_back(declaration);
        }
        return result;
    };
    // The qualified name of the namespace that `value` names as read in the
    // namespace `prefix`: its first component found there, then in each
    // enclosing namespace outward, and each namespace alias on the way
    // followed. Empty when not found, or when the aliases lead back to one
    // being followed.
    auto aliases_followed = chain<const ir_declaration*>{};
    const auto namespace_named = [&](const auto& self, std::string_view value, std::string prefix)
        -> std::string {
        if (namespaces.empty()) collect_all();
        // `name` itself, or what it names when it is an alias.
        const auto canonical = [&](const std::string& name) -> std::optional<std::string> {
            for (const auto& [qualified, declaration] : namespaces) {
                if (qualified != name) continue;
                if (declaration->alias.empty()) return name;
                const auto step = chain<const ir_declaration*>::step{aliases_followed, declaration};
                if (!step.entered()) return std::string{};
                return self(self, declaration->alias,
                            name.substr(0, name.size() - declaration->name.size() - 2));
            }
            return std::nullopt;
        };
        auto components = std::vector<std::string>{};
        for (auto rest = value;;) {
            const auto separator = rest.find("::");
            components.emplace_back(rest.substr(0, separator));
            if (separator == std::string_view::npos) break;
            rest.remove_prefix(separator + 2);
        }
        auto found = std::optional<std::string>{};
        if (components.front().empty()) {
            if (components.size() < 2) return {};
            found = canonical("::" + components[1]);
            components.erase(components.begin());
        } else {
            while (!(found = canonical(prefix + "::" + components.front())) && !prefix.empty()) {
                prefix.resize(prefix.rfind("::"));
            }
        }
        for (auto position = std::size_t{1}; found && !found->empty() &&
             position < components.size(); ++position) {
            found = canonical(*found + "::" + components[position]);
        }
        return found.value_or("");
    };
    const auto declares = [](const ir_declaration& candidate, std::string_view name) {
        return candidate.kind == declaration_kind::using_declaration
            ? candidate.using_name.ends_with("::" + std::string{name})
            : candidate.name == name;
    };
    // `name` as declared in the members of the namespace `prefix` (or of a
    // type), or else as a using-directive among them brings it from the
    // namespace it names, unless the directives lead back to a namespace
    // being searched.
    auto nominated_followed = chain<std::string>{};
    const auto find_among = [&](const auto& self,
        const std::vector<std::pair<const std::vector<ir_declaration>*, std::string>>& blocks,
        std::string_view name) -> scope {
        auto result = scope{};
        for (const auto& [members, prefix] : blocks) {
            for (const auto& candidate : *members) {
                if (!declares(candidate, name)) continue;
                if (candidate.kind == declaration_kind::type ||
                    candidate.kind == declaration_kind::using_declaration) {
                    return {&candidate};
                }
                if (candidate.kind == declaration_kind::namespace_node) result.push_back(&candidate);
            }
        }
        if (!result.empty()) return result;
        // An anonymous namespace among them, in every block, is nominated.
        auto anonymous = std::vector<std::pair<const std::vector<ir_declaration>*, std::string>>{};
        for (const auto& [members, prefix] : blocks) {
            for (const auto& candidate : *members) {
                if (candidate.kind == declaration_kind::namespace_node && candidate.name == "_" &&
                    candidate.alias.empty()) {
                    anonymous.emplace_back(&candidate.members, prefix + "::_");
                }
            }
        }
        if (!anonymous.empty()) {
            result = self(self, anonymous, name);
            if (!result.empty()) return result;
        }
        for (const auto& [members, prefix] : blocks) {
            for (const auto& candidate : *members) {
                if (candidate.kind != declaration_kind::using_declaration ||
                    !candidate.using_name.ends_with("::_")) {
                    continue;
                }
                const auto nominated = namespace_named(namespace_named,
                    std::string_view{candidate.using_name}.substr(0, candidate.using_name.size() - 3),
                    prefix);
                const auto step = chain<std::string>::step{nominated_followed, nominated};
                if (!step.entered()) continue;
                auto inner = std::vector<std::pair<const std::vector<ir_declaration>*, std::string>>{};
                for (const auto* declaration : declarations_named(nominated)) {
                    inner.emplace_back(&declaration->members, nominated);
                }
                result = self(self, inner, name);
                if (!result.empty()) return result;
            }
        }
        return result;
    };
    const auto find_in = [&](const scope& within, std::string_view name) -> scope {
        auto blocks = std::vector<std::pair<const std::vector<ir_declaration>*, std::string>>{};
        for (const auto* declaration : within) {
            blocks.emplace_back(&declaration->members,
                declaration->kind == declaration_kind::namespace_node ? qualified_name_of(*declaration)
                                                                      : std::string{});
        }
        return find_among(find_among, blocks, name);
    };
    // The scopes enclosing `parent`, outermost first, and `parent`'s.
    auto path = std::vector<const ir_declaration*>{};
    const auto find_path = [&](const auto& self, const std::vector<ir_declaration>& declarations)
        -> bool {
        for (const auto& candidate : declarations) {
            path.push_back(&candidate);
            if (&candidate == parent || self(self, candidate.members)) return true;
            path.pop_back();
        }
        return false;
    };
    if (parent != nullptr && !find_path(find_path, program.declarations) &&
        !find_path(find_path, program.included)) {
        path = {parent};
    }
    const auto at_file_scope = [&](std::string_view name) {
        return find_among(find_among,
            {{&program.declarations, std::string{}}, {&program.included, std::string{}}}, name);
    };
    auto enclosing = std::vector<scope>{};
    for (const auto* step : path) {
        auto within = step->kind != declaration_kind::namespace_node ? scope{step}
            : enclosing.empty() ? at_file_scope(step->name) : find_in(enclosing.back(), step->name);
        enclosing.push_back(within.empty() ? scope{step} : std::move(within));
    }
    // The type that an alias's value or a using-declaration's target names,
    // seen from where it is declared.
    const auto named = [&](const ir_declaration& value) -> const ir_declaration* {
        const auto step = chain<const ir_declaration*>::step{followed, &value};
        if (!step.entered()) return nullptr;
        const auto value_path = declaration_path(program, value);
        const auto* value_parent = value_path.size() < 2 ? nullptr : value_path[value_path.size() - 2];
        return find_type_declaration(program,
            value_parent != nullptr && value_parent->kind == declaration_kind::type ? *value_parent
                                                                                    : value,
            value_parent,
            parse_type(value.kind == declaration_kind::using_declaration ? value.using_name
                                                                         : value.alias),
            false, followed);
    };
    const auto through_using = [&](scope value) {
        if (value.size() != 1) return value;
        if (value.front()->kind == declaration_kind::namespace_node &&
            !value.front()->alias.empty()) {
            const auto* alias = value.front();
            const auto name = qualified_name_of(*alias);
            return declarations_named(namespace_named(namespace_named, alias->alias,
                name.substr(0, name.size() - std::min(name.size(), alias->name.size() + 2))));
        }
        if (value.front()->kind != declaration_kind::using_declaration) return value;
        const auto* target = named(*value.front());
        return target != nullptr ? scope{target} : scope{};
    };
    const auto& first = type.components.front().identifier;
    auto found = type.is_global ? scope{} : find_in({&type_scope}, first);
    for (auto within = enclosing.rbegin(); found.empty() && !type.is_global &&
         within != enclosing.rend(); ++within) {
        found = find_in(*within, first);
    }
    if (found.empty()) found = at_file_scope(first);
    found = through_using(std::move(found));
    for (auto position = std::size_t{1}; !found.empty() && position < type.components.size();
         ++position) {
        found = through_using(find_in(found, type.components[position].identifier));
    }
    if (found.size() != 1 || found.front()->kind != declaration_kind::type) return nullptr;
    const auto& alias = *found.front();
    return alias.alias.empty() || keep_alias ? &alias : named(alias);
}

auto find_type_declaration(const ir_program& program, const ir_declaration& type_scope,
                           const ir_declaration* parent, const type_id& type, bool keep_alias)
    -> const ir_declaration* {
    auto followed = chain<const ir_declaration*>{};
    return find_type_declaration(program, type_scope, parent, type, keep_alias, followed);
}

// Likewise a non-member `++` or `--` whose operand is a type declared here
// that cannot be copied, or an alias of one; one whose operand is a type not
// declared here gets a postfix form only for a copyable operand.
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

// `@sealed`: a `@polymorphic_base` or `@interface` whose derived types are all
// in this translation unit. The lowering is `seal_hierarchies`, once every type
// is reflected and the derived types are known.
auto apply_sealed(metafunction_context& context) -> void {
    const auto& type = context.type;
    if (!has_metaclass(type, "polymorphic_base") && !has_metaclass(type, "interface")) {
        context.diagnostics.push_back({
            "sealed-not-polymorphic", diagnostic_severity::error, type.span,
            "a @sealed type must also be @polymorphic_base or @interface"});
    }
    if (!type.template_parameters.empty()) {
        context.diagnostics.push_back({
            "sealed-template", diagnostic_severity::error, type.span,
            "a @sealed type cannot be a template"});
    }
    // A friend declaration cannot name a nested type declared after the base.
    if (context.parent != nullptr && context.parent->kind == declaration_kind::type) {
        context.diagnostics.push_back({
            "sealed-scope", diagnostic_severity::error, type.span,
            "a @sealed type must be declared at namespace scope"});
    }
}

// The declarations from file scope to `target`, outermost first, or empty
// when `target` is not among `declarations` and their members.
auto declaration_path(const std::vector<ir_declaration>& declarations,
                      const ir_declaration& target) -> std::vector<const ir_declaration*> {
    for (const auto& declaration : declarations) {
        if (&declaration == &target) return {&declaration};
        auto path = declaration_path(declaration.members, target);
        if (!path.empty()) {
            path.insert(path.begin(), &declaration);
            return path;
        }
    }
    return {};
}

// The `@sealed` lowering: the base's constructors become private and each
// derived type a friend, so a type in another translation unit cannot
// construct its base.
auto seal_hierarchies(ir_program& program, std::vector<diagnostic>& diagnostics) -> void {
    const auto outside_header = [&](const auto& self, const std::vector<ir_declaration>& declarations,
                                    const ir_declaration* parent) -> void {
        for (const auto& declaration : declarations) {
            self(self, declaration.members, &declaration);
            if (declaration.kind != declaration_kind::type) continue;
            for (const auto& member : declaration.members) {
                const auto* base = is_base_member(member)
                    ? find_type_declaration(program, declaration, parent, member.type) : nullptr;
                if (base == nullptr || !has_metaclass(*base, "sealed") ||
                    declaration_path(program.included, *base).empty()) {
                    continue;
                }
                diagnostics.push_back({
                    "sealed-derived-scope", diagnostic_severity::error, declaration.span,
                    "'" + declaration.name + "' derives from the @sealed type '" + base->name +
                        "' but is not declared in its header"});
            }
        }
    };
    if (!program.included.empty()) outside_header(outside_header, program.declarations, nullptr);
    auto sealed = std::vector<ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::type && has_metaclass(declaration, "sealed")) {
            sealed.push_back(&declaration);
        }
    });
    for (auto* base : sealed) {
        auto elsewhere = std::vector<const ir_declaration*>{};
        auto friends = std::string{};
        for (const auto* derived : sealed_derived_types(program, *base, &elsewhere)) {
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
                "sealed-derived-scope", diagnostic_severity::error, derived->span,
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

// A public member function of a delegated-to type that `@delegate` forwards:
// one called on an object, and not a constructor, assignment, destructor,
// operator or metafunction implementation function, which a generated
// `cpp2_` name, as `cpp2_adt_value`, is.
auto is_delegatable(const ir_declaration& member) -> bool {
    const auto* self = member.kind == declaration_kind::function ? receiver(member) : nullptr;
    return self != nullptr && !member.name.starts_with("operator") &&
        !(member.is_generated && member.name.starts_with("cpp2_")) &&
        member.special_member == ir_declaration::special_member_kind::none &&
        (member.access == access_kind::public_access ||
         member.access == access_kind::default_access) &&
        (self->passing == passing_style::in || self->passing == passing_style::inout);
}

// The same among the file's declarations and then its included headers'.
auto declaration_path(const ir_program& program, const ir_declaration& target)
    -> std::vector<const ir_declaration*> {
    auto path = declaration_path(program.declarations, target);
    return path.empty() ? declaration_path(program.included, target) : path;
}

// The name of the last declaration of `path` qualified from the global
// namespace, as `::lib::Point`, a template by its template parameters, as
// `::Outer<T>::Inner`. An anonymous namespace, which has no name, is
// skipped, as qualified lookup in the enclosing namespace finds its names.
auto qualified_name(std::span<const ir_declaration* const> path) -> std::string {
    auto result = std::string{};
    for (const auto* declaration : path) {
        if (declaration->kind == declaration_kind::namespace_node && declaration->name == "_") {
            continue;
        }
        result += "::" + declaration->name;
        for (std::size_t index = 0; index < declaration->template_parameters.size(); ++index) {
            const auto& value = declaration->template_parameters[index];
            result += std::string{index == 0 ? "<" : ", "} + value.name +
                (value.is_variadic ? "..." : "") +
                (index + 1 == declaration->template_parameters.size() ? ">" : "");
        }
    }
    return result;
}

// Every block of each declaration of `path`, as a namespace may be reopened.
auto path_blocks(const std::vector<ir_declaration>& declarations,
                 const std::vector<const ir_declaration*>& path)
    -> std::vector<std::vector<const ir_declaration*>> {
    auto result = std::vector<std::vector<const ir_declaration*>>{};
    for (std::size_t scope = 0; scope < path.size(); ++scope) {
        auto blocks = std::vector<const ir_declaration*>{};
        const auto add = [&](const std::vector<ir_declaration>& within) {
            for (const auto& candidate : within) {
                if (candidate.kind == declaration_kind::namespace_node &&
                    candidate.name == path[scope]->name) {
                    blocks.push_back(&candidate);
                }
            }
        };
        if (path[scope]->kind != declaration_kind::namespace_node) blocks = {path[scope]};
        else if (scope == 0) add(declarations);
        else for (const auto* parent : result.back()) add(parent->members);
        result.push_back(blocks.empty() ? std::vector{path[scope]} : std::move(blocks));
    }
    return result;
}

// `text` with each unqualified name declared in a declaration of `path`, in
// any of its `blocks`, or at file scope, in `file_scope`, qualified from the
// global namespace, as `::lib::Point` or `::Point`, so it means the same
// outside `path`. The names `hidden` and the template parameters of the
// declarations of `path`, which `qualified_name` names, are not qualified.
auto qualify_names(const std::string& text, const std::vector<const ir_declaration*>& path,
                   const std::vector<std::vector<const ir_declaration*>>& blocks,
                   const std::vector<ir_declaration>& file_scope,
                   const std::vector<std::string>& hidden) -> std::string {
    using members = std::vector<ir_declaration>;
    const auto parsed = parse_expression_text(text);
    auto result = std::string{};
    auto previous = std::string_view{};
    for (const auto& token : parsed.tokens) {
        result += token.leading;
        const auto qualifies = token.kind == expression_token_kind::identifier &&
            previous != "::" && previous != "." && std::ranges::find(hidden, token.text) == hidden.end();
        // Whether `block`, the members of a scope, declares the name, or a
        // using-declaration in it names it, or a using-directive in it names
        // a namespace declared in one of `siblings`, the blocks of that scope,
        // that does, as qualified lookup in the scope finds each of these. A
        // constructor, named like its type, does not declare the type's name,
        // which the enclosing scope declares.
        // Through the namespaces `nominating` not yet searched.
        auto nominating = chain<const ir_declaration*>{};
        const auto declares = [&](const auto& self, const members& block,
                                  const std::vector<const members*>& siblings) -> bool {
            return std::any_of(block.begin(), block.end(), [&](const ir_declaration& member) {
                if (member.kind != declaration_kind::using_declaration) {
                    return member.name == token.text && !is_constructor(member);
                }
                if (member.using_name.ends_with("::" + token.text)) return true;
                const auto nominated = member.using_name.substr(
                    0, member.using_name.size() - std::min<std::size_t>(3, member.using_name.size()));
                if (!member.using_name.ends_with("::_")) return false;
                return std::any_of(siblings.begin(), siblings.end(), [&](const members* sibling) {
                    return std::any_of(sibling->begin(), sibling->end(),
                                       [&](const ir_declaration& value) {
                        if (value.kind != declaration_kind::namespace_node || !value.alias.empty() ||
                            value.name != nominated) {
                            return false;
                        }
                        const auto step = chain<const ir_declaration*>::step{nominating, &value};
                        return step.entered() && self(self, value.members, {&value.members});
                    });
                });
            });
        };
        auto found = !qualifies;
        for (auto scope = path.size(); !found && scope-- > 0;) {
            found = std::ranges::any_of(path[scope]->template_parameters,
                [&](const auto& value) { return value.name == token.text; });
            if (found) break;
            auto siblings = std::vector<const members*>{};
            for (const auto* block : blocks[scope]) siblings.push_back(&block->members);
            if (std::any_of(siblings.begin(), siblings.end(), [&](const members* block) {
                    return declares(declares, *block, siblings);
                })) {
                result += qualified_name(std::span{path}.first(scope + 1)) + "::";
                found = true;
            }
        }
        if (!found && declares(declares, file_scope, {&file_scope})) result += "::";
        result += token.text;
        previous = token.text;
    }
    return result;
}

// The forwarding function `name: (this, params...) -> R = { return this.member.name(args...); }`
// of `type` for `function` of `source`, the type of `member` or a base of it,
// at `path`, whose declarations' blocks are `blocks`, in a program whose file
// scope is `file_scope`. Its parameter and return types are qualified to mean
// what they mean in `source`. It takes the first `count` parameters after
// `this`, without their default arguments, which may name what only `source`
// can.
auto make_forwarding_function(const ir_declaration& type, std::string_view member,
                              const ir_declaration& function, std::size_t count,
                              const std::vector<const ir_declaration*>& path,
                              const std::vector<std::vector<const ir_declaration*>>& blocks,
                              const std::vector<ir_declaration>& file_scope) -> ir_declaration {
    const auto kept = std::min(function.parameters.size(), count + 1);
    // `<T, Ts...>`, an unnamed template parameter by the name Cpp1 gives it.
    auto arguments = std::string{};
    for (std::size_t index = 0; index < function.template_parameters.size(); ++index) {
        const auto& value = function.template_parameters[index];
        arguments += std::string{index == 0 ? "<" : ", "} + (value.name.empty()
            ? "UnnamedTemplateParam" + std::to_string(index + 1) + "_" + function.name
            : value.name) + (value.is_variadic ? "..." : "");
    }
    if (!arguments.empty()) arguments += ">";
    auto call = "this." + std::string{member} + "." + function.name + arguments + "(";
    for (std::size_t index = 0; index < kept; ++index) {
        const auto& value = function.parameters[index];
        if (is_this_parameter(value)) continue;
        if (call.back() != '(') call += ", ";
        // A `copy` or `move` parameter is moved as a definite last use. An
        // unnamed one is named as Cpp1 names it.
        if (value.passing == passing_style::out) call += "out ";
        if (value.passing == passing_style::forward) call += "forward ";
        call += value.name == "_" ? "unnamed_param_" + std::to_string(index + 1) : value.name;
        if (value.is_variadic) call += "...";
    }
    call += ")";
    // The function's template parameters and parameters hide the names of `path`.
    auto hidden = std::vector<std::string>{};
    for (const auto& value : function.template_parameters) hidden.push_back(value.name);
    for (const auto& value : function.parameters) hidden.push_back(value.name);
    const auto qualify = [&](const std::string& text) {
        return qualify_names(text, path, blocks, file_scope, hidden);
    };
    // A reparsed type takes `typename` where it names a member of a template
    // parameter in scope, of `type` or the function.
    auto in_scope = type.template_names_in_scope;
    for (const auto& value : function.template_parameters) in_scope.push_back(value.name);
    const auto reparsed = [&](const std::string& text) {
        auto result = parse_type(text);
        mark_dependent_names(result, in_scope);
        return result;
    };
    const auto qualified = [&](const type_id& value) {
        auto text = qualify(value.text);
        return text == value.text ? value : reparsed(text);
    };
    auto forwarding = ir_declaration{};
    forwarding.kind = declaration_kind::function;
    forwarding.name = function.name;
    // A function with named return values returns the struct `source`
    // declares, which takes a function template's template parameters.
    if (function.named_returns.empty()) forwarding.type = qualified(function.type);
    else {
        forwarding.type = reparsed(qualified_name(path) + "::" + named_return_type(function).text + arguments);
        if (!function.error_type.empty()) {
            forwarding.type = expected_type(std::move(forwarding.type), qualified(function.error_type));
        }
    }
    forwarding.deduction = function.deduction;
    const auto qualify_expression = [&](parsed_expression& value) {
        if (auto text = qualify(value.source()); text != value.source()) {
            value = parsed_expression{std::move(text)};
        }
    };
    forwarding.template_parameters = function.template_parameters;
    for (auto& value : forwarding.template_parameters) {
        value.type = qualified(value.type);
        value.default_type = qualified(value.default_type);
        value.constraint = qualified(value.constraint);
        qualify_expression(value.default_value);
    }
    forwarding.requires_clause = function.requires_clause;
    qualify_expression(forwarding.requires_clause);
    forwarding.requires_message = function.requires_message;
    forwarding.requires_span = function.requires_span;
    forwarding.parameters.assign(function.parameters.begin(),
                                 function.parameters.begin() + static_cast<std::ptrdiff_t>(kept));
    for (auto& value : forwarding.parameters) {
        value.type = qualified(value.type);
        value.default_value = {};
    }
    forwarding.parameters.front() = parameter{function.parameters.front().passing,
                                              parse_type(type.name), "this"};
    forwarding.scope = declaration_scope::type_scope;
    forwarding.access = access_kind::public_access;
    forwarding.span = type.span;
    forwarding.is_generated = true;
    const auto form = return_form_of(function);
    // An expression body forwards as one, so the return type is deduced alike.
    if (form == return_form::implicit_deduced) {
        forwarding.body = parsed_expression{std::move(call)};
        return forwarding;
    }
    auto body = std::make_shared<function_body>();
    auto& added = body->statements.emplace_back(std::make_unique<statement>(
        form == return_form::implicit_void ? statement_kind::expression
                                           : statement_kind::return_statement));
    added->span = type.span;
    added->as<statement::expression_form>().text = parsed_expression{std::move(call)};
    forwarding.function_statements = std::move(body);
    return forwarding;
}

// `@delegate<member>` or `@delegate<member, f, g, ...>`: a forwarding function
// for every delegatable function of the type of the data member `member`, or
// for the named ones. A function the type already has is not forwarded; one
// that two `@delegate`s would forward is ambiguous.
auto apply_delegate(metafunction_context& context) -> void {
    if (precedes_distinct_type(context)) return;
    auto& type = context.type;
    const auto error = [&](std::string id, std::string message) {
        context.diagnostics.push_back({std::move(id), diagnostic_severity::error, type.span,
                                       std::move(message)});
    };
    auto names = context.arguments();
    for (auto& name : names) name = unescaped_names(std::move(name));
    if (names.empty()) {
        return error("delegate-unknown-member",
                     "@delegate needs the name of a data member, as in @delegate<m>");
    }
    const auto& member_name = names.front();
    const auto member = std::find_if(type.members.begin(), type.members.end(),
        [&](const ir_declaration& candidate) {
            return candidate.kind == declaration_kind::object && candidate.name == member_name &&
                !is_base_member(candidate);
        });
    if (member == type.members.end()) {
        return error("delegate-unknown-member",
                     "'" + type.name + "' has no data member named '" + member_name + "'");
    }
    const auto* source = find_type_declaration(context.program, type, context.parent, member->type);
    if (source == nullptr) {
        // A trait's `dyn_Trait` is generated after the metafunctions run.
        const auto& name = member->type.kind == type_kind::name && !member->type.components.empty()
            ? member->type.components.back().identifier : std::string{};
        const auto trait = std::find_if(context.traits.traits.begin(), context.traits.traits.end(),
            [&](const auto& entry) { return name == "dyn_" + entry.second.name; });
        if (trait != context.traits.traits.end()) {
            return error("delegate-unknown-type", "cannot delegate to '" + member_name +
                         "' because its type '" + member->type.text + "' is generated by the "
                         "trait '" + trait->second.name + "'; write the functions that "
                         "forward to it");
        }
        return error("delegate-unknown-type", "the type '" + member->type.text + "' of '" +
                     member_name + "' is not declared in this translation unit");
    }
    if (!source->template_parameters.empty()) {
        return error("delegate-template-type", "cannot delegate to '" + member_name +
                     "' because its type '" + source->name + "' is a template");
    }
    const auto within = declaration_path(context.program.declarations, type);
    // A template enclosing `forwarded` is named by its template parameters,
    // so it must enclose `type` too; the template that does not, or empty.
    const auto foreign_template = [&](const std::vector<const ir_declaration*>& path) {
        for (const auto* enclosing : path) {
            if (!enclosing->template_parameters.empty() &&
                std::find(within.begin(), within.end(), enclosing) == within.end()) {
                return enclosing->name;
            }
        }
        return std::string{};
    };
    // Its metafunctions, applied first, would add members around `type` while it is reflected.
    if (std::find(within.begin(), within.end(), source) != within.end()) {
        return error("delegate-enclosing-type", "cannot delegate to '" + member_name +
                     "' because its type '" + source->name + "' encloses '" + type.name + "'");
    }
    const auto path = declaration_path(context.program.declarations, *source);
    if (const auto enclosing = foreign_template(path); !enclosing.empty()) {
        return error("delegate-template-type", "cannot delegate to '" + member_name +
                     "' because its type '" + source->name + "' is nested in the template '" +
                     enclosing + "'");
    }
    // A forwarded type is reflected first, so that the functions its
    // metafunctions generate are forwarded wherever it is declared.
    const auto reflect = [&](const std::vector<const ir_declaration*>& at) {
        if (!at.empty() && !context.reflected.contains(at.back()->symbol)) {
            // `at` is part of `context.program`, which is not const.
            auto* parent = at.size() > 1 ? const_cast<ir_declaration*>(at[at.size() - 2])
                                         : nullptr;
            reflect_nested(context, const_cast<ir_declaration&>(*at.back()), parent);
        }
    };
    reflect(path);
    // The member's type and its bases declared here that are no templates,
    // each with its path, derived before base; a function of a derived type
    // hides a base's of its name.
    auto forwarded_types = std::vector<std::vector<const ir_declaration*>>{path};
    for (std::size_t index = 0; index < forwarded_types.size(); ++index) {
        const auto at = forwarded_types[index];
        for (const auto& base : at.back()->members) {
            if (!is_base_member(base)) continue;
            const auto* found = find_type_declaration(
                context.program, *at.back(), at.size() > 1 ? at[at.size() - 2] : nullptr,
                base.type);
            if (found == nullptr || !found->template_parameters.empty()) continue;
            auto base_path = declaration_path(context.program.declarations, *found);
            if (base_path.empty() || !foreign_template(base_path).empty() ||
                std::ranges::any_of(forwarded_types, [&](const auto& at) { return at.back() == found; })) {
                continue;
            }
            reflect(base_path);
            forwarded_types.push_back(std::move(base_path));
        }
    }
    const auto selection = std::vector<std::string>{names.begin() + 1, names.end()};
    for (const auto& name : selection) {
        const auto has = [&](auto predicate) {
            return std::any_of(forwarded_types.begin(), forwarded_types.end(),
                [&](const auto& at) {
                    return std::any_of(at.back()->members.begin(), at.back()->members.end(),
                        [&](const ir_declaration& candidate) {
                            return candidate.name == name && predicate(candidate);
                        });
                });
        };
        if (!has([](const ir_declaration& candidate) {
                return candidate.kind == declaration_kind::function;
            })) {
            error("delegate-unknown-function",
                  "'" + source->name + "' has no function named '" + name + "'");
        }
        else if (!has(is_delegatable)) {
            error("delegate-not-forwardable",
                  "'" + source->name + "::" + name + "' is not a public function taking an 'in' "
                  "or 'inout' 'this', so @delegate cannot forward it");
        }
    }
    const auto named = [](const std::vector<std::string>& values, std::string_view name) {
        return std::find(values.begin(), values.end(), name) != values.end();
    };
    auto existing = std::vector<std::string>{};
    for (const auto& value : type.members) {
        if (!named(context.delegated, value.name)) existing.push_back(value.name);
    }
    auto ambiguous = std::vector<std::string>{};
    auto forwarded = std::vector<std::string>{};
    // The names of the forwarded types' members, which hide their bases'.
    auto hiding = std::vector<std::string>{};
    // Added after the loop: `source` may be a member of `type`.
    auto pending = std::vector<ir_declaration>{};
    for (const auto& at : forwarded_types) {
        const auto blocks = path_blocks(context.program.declarations, at);
        auto declared = std::vector<std::string>{};
        for (const auto& function : at.back()->members) {
            declared.push_back(function.name);
            if (!is_delegatable(function) ||
                (!selection.empty() && !named(selection, function.name)) ||
                named(existing, function.name) || named(hiding, function.name)) {
                continue;
            }
            if (named(context.delegated, function.name)) {
                if (!named(ambiguous, function.name)) {
                    ambiguous.push_back(function.name);
                    error("delegate-ambiguous", "'" + function.name + "' is forwarded by more "
                          "than one @delegate of '" + type.name + "'");
                }
                continue;
            }
            if (!named(forwarded, function.name)) forwarded.push_back(function.name);
            // One for each number of the trailing parameters with defaults it
            // passes.
            for (auto at_least = function.parameters.size() - 1; ; --at_least) {
                pending.push_back(make_forwarding_function(type, member_name, function,
                                                           at_least, at, blocks,
                                                           context.program.declarations));
                if (at_least == 0 || function.parameters[at_least].default_value.empty()) break;
            }
        }
        hiding.insert(hiding.end(), declared.begin(), declared.end());
    }
    for (auto& function : pending) add_member(context.program, type, std::move(function));
    context.delegated.insert(context.delegated.end(), forwarded.begin(), forwarded.end());
}

struct metafunction final {
    std::string_view name;
    // Null for one applied elsewhere.
    void (*apply)(metafunction_context&);
    // The experiment that provides it, if any; unsupported unless enabled.
    std::optional<experiment_id> experiment = std::nullopt;
    // The most arguments it reads, as `u8` in `@enum<u8>`.
    std::size_t arguments = 0;
};

constexpr auto any_arguments = std::numeric_limits<std::size_t>::max();

// Cpp1 copies a type whose special members an earlier metafunction left to it,
// so the metafunction being applied, which makes it not copyable, is reported.
auto leaves_type_copyable(metafunction_context& context) -> bool {
    if (context.generation != member_generation::initialization &&
        context.generation != member_generation::memberwise) {
        return false;
    }
    context.diagnostics.push_back({
        "metafunction-combination", diagnostic_severity::error, context.type.span,
        "'@" + std::string{context.name} + "' cannot follow '@" +
            std::string{context.lowered_by} + "', which leaves the type copyable"});
    return true;
}

// The supported metafunctions. `@autodiff` is applied to the whole program
// before the others, and `@print` by the translator after them.
constexpr auto metafunctions = std::to_array<metafunction>({
    {"ordered", apply_ordered_value},
    {"weakly_ordered", apply_ordered_value},
    {"partially_ordered", apply_ordered_value},
    {"value", apply_ordered_value},
    {"weakly_ordered_value", apply_ordered_value},
    {"partially_ordered_value", apply_ordered_value},
    {"basic_value", [](metafunction_context& context) {
        apply_basic_value(context.program, context.type, context.name, context.diagnostics);
    }},
    {"copyable", [](metafunction_context& context) {
        static_cast<void>(apply_copyable(context.program, context.type, context.name,
                                         context.diagnostics));
    }},
    {"copy_constructible", [](metafunction_context& context) {
        apply_copy_constructible(context.program, context.type, context.diagnostics);
    }},
    {"hashable", [](metafunction_context& context) {
        if (precedes_distinct_type(context)) return;
        apply_hashable(context.program, context.aliases, context.type, context.diagnostics);
    }},
    {"interface", [](metafunction_context& context) {
        // Its functions stay pure virtual after a combination error.
        auto reported = std::vector<diagnostic>{};
        apply_interface(context.program, context.type,
                        leaves_type_copyable(context) ? reported : context.diagnostics,
                        context.experiments.enabled("interface-defaults"));
    }},
    {"polymorphic_base", [](metafunction_context& context) {
        if (leaves_type_copyable(context)) return;
        apply_polymorphic_base(context.program, context.type, context.diagnostics);
    }},
    {"singleton", [](metafunction_context& context) {
        apply_singleton(context.program, context.type, context.diagnostics);
    }},
    {"linear", [](metafunction_context& context) {
        if (leaves_type_copyable(context)) return;
        apply_linear(context.program, context.type, context.argument_span(0), context.experiments,
                     context.diagnostics);
    }, experiment_id{"linear"}, 1},
    {"noncopyable", [](metafunction_context& context) {
        if (leaves_type_copyable(context)) return;
        apply_noncopyable(context.program, context.type, context.diagnostics);
    }},
    {"encapsulated", [](metafunction_context& context) {
        apply_encapsulated(context.type, context.diagnostics);
    }},
    {"cpp1_rule_of_zero", [](metafunction_context& context) {
        apply_cpp1_rule_of_zero(context.type, context.diagnostics);
        context.lower(member_generation::initialization);
    }},
    // `noforward` is upstream's option for GCC 10, which changes nothing here.
    {"struct", [](metafunction_context& context) {
        if (const auto arguments = context.arguments();
            !arguments.empty() && arguments.front() != "noforward") {
            context.diagnostics.push_back({
                "metafunction-argument", diagnostic_severity::error,
                context.argument_span(0),
                "the argument of '@struct' can only be 'noforward', not '" +
                    arguments.front() + "'"});
        }
        apply_struct(context.program, context.type, context.diagnostics);
        context.lower(member_generation::memberwise);
    }, std::nullopt, 1},
    {"enum", [](metafunction_context& context) {
        apply_enum(context.program, context.type, context.experiments, context.diagnostics);
        context.lower(member_generation::initialization);
    }, std::nullopt, 1},
    {"flag_enum", [](metafunction_context& context) {
        apply_enum(context.program, context.type, context.experiments, context.diagnostics);
        context.lower(member_generation::initialization);
    }, std::nullopt, 1},
    {"union", [](metafunction_context& context) {
        apply_union(context.program, context.type, context.experiments, context.diagnostics);
    }},
    {"adt", apply_adt},
    {"regex", [](metafunction_context& context) {
        add_generated_members(context.program, context.type,
                              apply_regex(context.type, context.diagnostics),
                              context.experiments, context.diagnostics);
        reflect_generated_types(context);
    }},
    {"newtype", apply_newtype, experiment_id{"newtype"}, 1},
    {"quantity", apply_newtype, experiment_id{"newtype"}, 1},
    {"unit", apply_unit, experiment_id{"newtype"}, any_arguments},
    {"sample_traverser", apply_sample_traverser},
    {"trait", [](metafunction_context& context) {
        auto generated = apply_trait(context.program, context.type, context.parent,
                                     context.experiments, context.diagnostics);
        // A trait that failed becomes no Cpp1, so its bodyless functions are not checked.
        if (context.type.kind != declaration_kind::concept_declaration) {
            context.type.members.clear();
        }
        for (auto* declarations : {&generated.before, &generated.after}) {
            for (auto& declaration : *declarations) {
                if (declaration.kind == declaration_kind::type) {
                    reflect_nested(context, declaration, context.parent);
                }
            }
        }
        context.surrounding.emplace_back(context.type.symbol, std::move(generated));
        context.lower(member_generation::none);
    }, experiment_id{"trait"}},
    {"impl", [](metafunction_context& context) {
        const auto path = declaration_path(context.program.declarations, context.type);
        const auto in_template = std::any_of(path.begin(), path.end(),
            [&](const ir_declaration* enclosing) {
                return enclosing != &context.type && !enclosing->template_parameters.empty();
            });
        if (apply_impl(context.program, context.type, in_template, context.traits,
                       context.experiments, context.diagnostics)) {
            context.lower(member_generation::none);
        }
    }, experiment_id{"trait"}, any_arguments},
    {"given", [](metafunction_context& context) {
        context.surrounding.emplace_back(context.type.symbol,
            apply_given(context.program, context.type, context.parent, context.traits,
                        context.experiments, context.diagnostics));
        context.lower(member_generation::none);
    }, experiment_id{"given"}, any_arguments},
    {"delegate", apply_delegate, experiment_id{"delegate"}, any_arguments},
    {"sealed", apply_sealed},
    {"autodiff", nullptr, std::nullopt, any_arguments},
    {"print", nullptr},
});

auto find_metafunction(std::string_view name, const experiment_set& experiments)
    -> const metafunction* {
    const auto found = std::find_if(metafunctions.begin(), metafunctions.end(),
        [name](const metafunction& candidate) { return candidate.name == name; });
    if (found == metafunctions.end()) return nullptr;
    return !found->experiment || experiments.enabled(*found->experiment) ? &*found : nullptr;
}

// A name a metafunction generated (in `generated_by`, with that metafunction)
// is reserved for it: another member may have the name only when both are
// functions, which overload, and the name does not begin with `_`, as the
// implementation's own names do. Generated functions overload each other, as
// the accessors of a `@union` alternative `_x` do.
auto check_generated_names(const ir_declaration& type,
                           const std::map<std::string, std::string, std::less<>>& generated_by,
                           std::vector<diagnostic>& diagnostics) -> void {
    const auto clash = [&](const ir_declaration& a, const ir_declaration& b) {
        if (!a.is_generated && !b.is_generated) return false;
        return a.kind != declaration_kind::function || b.kind != declaration_kind::function ||
            (a.name.starts_with('_') && (!a.is_generated || !b.is_generated));
    };
    const auto reserved = [&](source_span span, const std::string& name,
                              const std::string& metafunction) {
        diagnostics.push_back({
            "metafunction-reserved-name", diagnostic_severity::error, span,
            "in a '@" + metafunction + "' type, the name '" + name + "' is reserved for use "
            "by the '@" + metafunction + "' implementation"});
    };
    for (const auto& [name, metafunction] : generated_by) {
        // The type's constructors overload; another generated member, as a
        // `@union` accessor `set_a` of a type `set_a`, clashes with the type.
        if (name == type.name) {
            if (std::any_of(type.members.begin(), type.members.end(), [&](const auto& member) {
                    return member.name == name && member.is_generated &&
                        (member.kind != declaration_kind::function ||
                         member.parameters.empty() ||
                         !is_this_parameter(member.parameters.front()) ||
                         member.parameters.front().passing != passing_style::out);
                })) {
                reserved(type.span, name, metafunction);
            }
            continue;
        }
        auto named = std::vector<const ir_declaration*>{};
        for (const auto& member : type.members) {
            if (member.name == name) named.push_back(&member);
        }
        // A member the user wrote, or one generated from it where it is written.
        const auto written = [&](const ir_declaration& member) {
            return !member.is_generated || member.span.begin.line != type.span.begin.line ||
                member.span.begin.column != type.span.begin.column;
        };
        const ir_declaration* user = nullptr;
        auto found = false;
        for (std::size_t i = 0; i < named.size(); ++i) {
            for (std::size_t j = i + 1; j < named.size(); ++j) {
                // Two written members are a redeclaration, left to Cpp1.
                if (!clash(*named[i], *named[j]) ||
                    (written(*named[i]) && written(*named[j]))) {
                    continue;
                }
                found = true;
                if (user == nullptr && written(*named[i])) user = named[i];
                if (user == nullptr && written(*named[j])) user = named[j];
            }
        }
        if (found) reserved(user != nullptr ? user->span : type.span, name, metafunction);
    }
}

// The Cpp1 type of `parameter` of a function of `type`, whose enclosing
// declaration is `parent`, through the aliases of this translation unit,
// without a top-level `const` of one passed by value, which does not change
// a signature. An `in` parameter of a fundamental, pointer or function type
// is passed by value, and of a type declared here, a class, by `const`
// reference; of any other type it is `cpp2::impl::in<T>`, which is either.
auto cpp1_parameter_type(const ir_program& program, const alias_names& aliases,
                         const ir_declaration& type, const ir_declaration* parent,
                         const parameter& parameter) -> std::string {
    auto constant = false;
    const auto unqualify = [&](type_id named) {
        if (named.kind != type_kind::constant || named.children.empty()) return named;
        constant = true;
        return named.children.front();
    };
    const auto value = unqualify(without_aliases(program, aliases, type,
                                                 unqualify(parameter.type)));
    const auto unqualified = render_cpp1_type(value, nullptr);
    const auto qualified = constant ? unqualified + " const" : unqualified;
    const auto suffix = parameter.is_variadic ? "..." : "";
    switch (parameter.passing) {
    case passing_style::in:
        if (value.kind == type_kind::fundamental || value.kind == type_kind::pointer ||
            value.kind == type_kind::function) {
            return unqualified + suffix;
        }
        if (const auto* found = value.kind == type_kind::name
                ? find_type_declaration(program, type, parent, value) : nullptr;
            found != nullptr && found->alias.empty()) {
            return unqualified + " const&" + suffix;
        }
        return "cpp2::impl::in<" + unqualified + ">" + suffix;
    case passing_style::copy: return unqualified + suffix;
    case passing_style::in_ref: return unqualified + " const&" + suffix;
    case passing_style::inout: return qualified + "&" + suffix;
    case passing_style::move: return qualified + "&&" + suffix;
    case passing_style::out: return "cpp2::impl::out<" + qualified + ">" + suffix;
    case passing_style::forward: return "forward " + qualified + suffix;
    }
    return qualified + suffix;
}

// A virtual member function of `type` has no ref-qualifier in Cpp1, which
// forbids one beside a ref-qualified function of the same name and
// parameter types, so a virtual function and one that is not cannot have
// the same Cpp1 parameter types other than `this` (`virtual-this-overload`,
// reported at the second).
auto check_virtual_overloads(const ir_program& program, const alias_names& aliases,
                             const ir_declaration& type, const ir_declaration* parent,
                             std::vector<diagnostic>& diagnostics)
    -> void {
    // The names and parameter types of the functions before, with whether virtual.
    auto seen = std::set<std::pair<std::string, bool>>{};
    for (const auto& function : type.members) {
        const auto* self = receiver(function);
        if (function.kind != declaration_kind::function || self == nullptr ||
            function.special_member != ir_declaration::special_member_kind::none ||
            !function.template_parameters.empty()) {
            continue;
        }
        const auto is_virtual = self->this_specifier != virtual_specifier::none;
        auto key = function.name;
        for (const auto& parameter : function.parameters) {
            if (&parameter != self) {
                key += "\n" + cpp1_parameter_type(program, aliases, type, parent, parameter);
            }
        }
        seen.emplace(key, is_virtual);
        if (!seen.contains({key, !is_virtual})) continue;
        diagnostics.push_back({"virtual-this-overload", diagnostic_severity::error,
            self->name_span,
            "'" + function.name + "' has the parameters of " +
                (is_virtual ? "a function" : "a virtual function") + " '" + function.name +
                "' declared before it, and a virtual function cannot be overloaded on its "
                "'this' passing - rename one"});
    }
}

// Classifies the special members of the type `declaration`, applies its
// metafunctions in the order written, each to the type as the ones before it
// left it, and then generates what they leave to be generated.
// A member function of `type`, whose enclosing declaration is `parent`, that
// overrides a virtual function of a Cpp2 base, directly or through the base's
// bases, says so with `override` (`missing-override`), also one declared
// `virtual`. An `@interface`'s functions are virtual, also before it is
// reflected.
auto check_overrides(const ir_program& program, const alias_names& aliases,
                     const ir_declaration& type, const ir_declaration* parent,
                     std::vector<diagnostic>& diagnostics) -> void {
    const auto candidate = [](const ir_declaration& function) {
        const auto* self = receiver(function);
        return !function.is_generated && self != nullptr &&
            (self->this_specifier == virtual_specifier::none ||
             self->this_specifier == virtual_specifier::virtual_function) &&
            function.special_member == ir_declaration::special_member_kind::none &&
            function.template_parameters.empty();
    };
    if (std::ranges::none_of(type.members, candidate) ||
        std::ranges::none_of(type.members, is_base_member)) {
        return;
    }
    // Each base with its enclosing declaration.
    auto bases = std::vector<std::pair<const ir_declaration*, const ir_declaration*>>{};
    const auto add_bases = [&](const ir_declaration& derived, const ir_declaration* scope) {
        for (const auto& member : derived.members) {
            if (!is_base_member(member)) continue;
            const auto* base = find_type_declaration(program, derived, scope, member.type);
            if (base != nullptr && base != &type &&
                std::ranges::find(bases, base, &decltype(bases)::value_type::first) ==
                    bases.end()) {
                const auto path = declaration_path(program.declarations, *base);
                bases.emplace_back(base, path.size() > 1 ? path[path.size() - 2] : nullptr);
            }
        }
    };
    add_bases(type, parent);
    for (std::size_t index = 0; index < bases.size(); ++index) {
        add_bases(*bases[index].first, bases[index].second);
    }
    // The template parameters of a declaration and of those enclosing it,
    // which may stand for different types in the derived type and a base.
    auto template_names = std::set<std::string, std::less<>>{};
    const auto add_template_names = [&](const ir_declaration& declaration) {
        for (const auto* enclosing : declaration_path(program.declarations, declaration)) {
            for (const auto& parameter : enclosing->template_parameters) {
                template_names.insert(parameter.name);
            }
        }
    };
    add_template_names(type);
    for (const auto& [base, base_parent] : bases) add_template_names(*base);
    // Whether `named`, written alike in `type` and in `base`, names one type
    // from both: every name in it is the same declaration from each, or none
    // in this translation unit, and no name is a template parameter.
    const auto same_type = [&](const auto& self, const type_id& named,
                               const ir_declaration& base,
                               const ir_declaration* base_parent) -> bool {
        switch (named.kind) {
        case type_kind::fundamental:
            return true;
        case type_kind::pointer:
        case type_kind::constant:
        case type_kind::reference:
        case type_kind::pack:
        case type_kind::function:
            return std::ranges::all_of(named.children, [&](const type_id& child) {
                return self(self, child, base, base_parent);
            });
        case type_kind::name:
            if (named.components.empty() ||
                (!named.is_global &&
                 template_names.contains(named.components.front().identifier))) {
                return false;
            }
            for (const auto& component : named.components) {
                for (const auto& argument : component.arguments) {
                    if (!self(self, argument, base, base_parent)) return false;
                }
            }
            return find_type_declaration(program, type, parent, named) ==
                find_type_declaration(program, base, base_parent, named);
        case type_kind::decltype_of:
        case type_kind::expression: {
            // Each name `a::b` in it, but a member after `.`, as a name type.
            const auto& text = named.text;
            for (auto at = std::size_t{0}; at < text.size();) {
                if (!std::isalpha(static_cast<unsigned char>(text[at])) && text[at] != '_') {
                    const auto start = at;
                    ++at;
                    if (std::isdigit(static_cast<unsigned char>(text[start]))) {
                        while (at < text.size() && detail::is_identifier_continue(text[at])) ++at;
                    }
                    continue;
                }
                const auto member = at > 0 && text[at - 1] == '.';
                auto name = type_id{};
                name.kind = type_kind::name;
                while (true) {
                    const auto start = at;
                    while (at < text.size() && detail::is_identifier_continue(text[at])) ++at;
                    name.components.push_back({text.substr(start, at - start), {}});
                    if (text.compare(at, 2, "::") != 0 || at + 2 >= text.size() ||
                        !(std::isalpha(static_cast<unsigned char>(text[at + 2])) ||
                          text[at + 2] == '_')) {
                        break;
                    }
                    at += 2;
                }
                if (!member && !self(self, name, base, base_parent)) return false;
            }
            return true;
        }
        default:
            return false;
        }
    };
    const auto same_parameters = [&](const ir_declaration& function, const ir_declaration& other,
                                     const ir_declaration& base,
                                     const ir_declaration* base_parent) {
        return std::ranges::equal(function.parameters, other.parameters,
            [&](const parameter& a, const parameter& b) {
                if ((a.name == "this") != (b.name == "this")) return false;
                if (a.name == "this") return a.passing == b.passing;
                return a.type.text == b.type.text &&
                    same_type(same_type, a.type, base, base_parent) &&
                    cpp1_parameter_type(program, aliases, type, parent, a) ==
                        cpp1_parameter_type(program, aliases, base, base_parent, b);
            });
    };
    for (const auto& function : type.members) {
        if (!candidate(function)) continue;
        const auto* self = receiver(function);
        for (const auto& [base, base_parent] : bases) {
            const auto overridden = std::ranges::find_if(base->members, [&](const auto& other) {
                const auto* other_self = receiver(other);
                return other.kind == declaration_kind::function && other.name == function.name &&
                    other_self != nullptr &&
                    (other_self->this_specifier != virtual_specifier::none ||
                     (has_metaclass(*base, "interface") && other.special_member ==
                          ir_declaration::special_member_kind::none)) &&
                    same_parameters(function, other, *base, base_parent);
            });
            if (overridden == base->members.end()) continue;
            diagnostics.push_back({"missing-override", diagnostic_severity::error, self->name_span,
                receiver(*overridden)->this_specifier == virtual_specifier::final_function
                    ? "'" + function.name + "' has the parameters of a final function of the "
                      "base '" + base->name + "', which cannot be overridden - rename it"
                    : "'" + function.name + "' overrides a virtual function of the base '" +
                          base->name + "' - write '" +
                          (self->passing == passing_style::inout ? "override inout this"
                           : self->passing == passing_style::move ? "override move this"
                                                                  : "override this") +
                          "' to say so"});
            break;
        }
    }
}

// For `@print`, the Cpp2 text of the functions without a body that the
// metafunctions built rather than parsed, as the memberwise
// `operator=: (out this, that) = { }` and the defaulted `operator<=>`.
auto add_printed_members(ir_declaration& type, const std::vector<source_span>& written)
    -> void {
    for (const auto& span : written) {
        const auto kept = std::ranges::any_of(type.members, [&](const ir_declaration& member) {
            return !member.is_generated && member.generated_by.empty() &&
                member.span.begin.line == span.begin.line &&
                member.span.begin.column == span.begin.column;
        });
        if (!kept) type.replaced_members.push_back(span);
    }
    auto parsed = std::set<symbol_id>{};
    for (const auto& printed : type.generated_members) {
        parsed.insert(printed.symbols.begin(), printed.symbols.end());
    }
    const auto passing = [](passing_style value) -> std::string_view {
        switch (value) {
        case passing_style::in: return "in";
        case passing_style::in_ref: return "in_ref";
        case passing_style::copy: return "copy";
        case passing_style::inout: return "inout";
        case passing_style::out: return "out";
        case passing_style::move: return "move";
        case passing_style::forward: return "forward";
        }
        return "in";
    };
    for (const auto& member : type.members) {
        if (member.generated_by.empty() || member.kind != declaration_kind::function ||
            parsed.contains(member.symbol) ||
            (member.function_statements && !member.function_statements->statements.empty()) ||
            !member.body.empty() || !member.cpp1_body.empty() ||
            // A generated destructor's defaulted Cpp1 text is the empty body.
            (!member.cpp1_text.empty() &&
             member.special_member != ir_declaration::special_member_kind::destructor)) {
            continue;
        }
        const auto special = member.special_member != ir_declaration::special_member_kind::none;
        auto text = std::string{member.access == access_kind::protected_access ? "protected "
                                : member.access == access_kind::private_access ? "private "
                                                                                : ""} +
            (special ? std::string{"operator="} : member.name) + ": (";
        // A default constructor is built without its `this`.
        if (special && member.parameters.empty()) text += "out this";
        auto separator = "";
        for (const auto& parameter : member.parameters) {
            text += std::exchange(separator, ", ");
            switch (parameter.this_specifier) {
            case virtual_specifier::virtual_function: text += "virtual "; break;
            case virtual_specifier::override_function: text += "override "; break;
            case virtual_specifier::final_function: text += "final "; break;
            case virtual_specifier::none: break;
            }
            text += std::string{passing(parameter.passing)} + " " + parameter.name;
            if (parameter.name != "this" && parameter.name != "that") {
                text += ": " + parameter.type.text;
            }
        }
        text += ")";
        if (!member.type.text.empty() && member.type.text != "void") {
            text += " -> " + member.type.text;
        }
        text += special || member.name == "operator=" ? " = { }" : ";";
        type.generated_members.push_back({std::move(text), std::nullopt, {member.symbol}});
    }
}

auto reflect_type(ir_program& program, ir_declaration& declaration, ir_declaration* parent,
                  std::vector<std::pair<ir_declaration*, ir_declaration>>& namespace_members,
                  std::vector<std::pair<symbol_id, surrounding_declarations>>& surrounding,
                  std::set<symbol_id>& reflected, const trait_table& traits,
                  const alias_names& aliases, partially_ordered_types& partially_ordered,
                  const experiment_set& experiments, std::vector<diagnostic>& diagnostics) -> void {
    // A generated type has no symbol yet, and is reflected once where it is added.
    if (declaration.symbol != invalid_symbol && !reflected.insert(declaration.symbol).second) {
        return;
    }
    classify_special_members(program, parent, declaration, diagnostics);
    auto context = metafunction_context{program, declaration, parent, {}, diagnostics,
                                        member_generation::all, {}, namespace_members,
                                        surrounding, reflected, traits, aliases,
                                        partially_ordered, experiments};
    // Each name a metafunction generated, with the first metafunction that did.
    auto generated_by = std::map<std::string, std::string, std::less<>>{};
    auto earlier = std::set<std::string, std::less<>>{};
    for (const auto& member : declaration.members) {
        if (member.is_generated) earlier.insert(member.name);
    }
    // The written members, for `@print` to leave out those a metafunction replaces.
    auto written = std::vector<source_span>{};
    if (declaration.printed) {
        for (const auto& member : declaration.members) {
            if (!member.is_generated) written.push_back(member.span);
        }
    }
    for (const auto& name : declaration.metaclasses) {
        context.index = static_cast<std::size_t>(&name - declaration.metaclasses.data());
        // Where `@name` is written.
        const auto& named_at = context.index < declaration.metaclass_spans.size()
            ? declaration.metaclass_spans[context.index] : declaration.span;
        const auto* found = find_metafunction(name, experiments);
        if (found == nullptr) {
            const auto earlier = declaration.metaclasses.begin() +
                static_cast<std::ptrdiff_t>(context.index);
            // Reported once for each name.
            if (std::find(declaration.metaclasses.begin(), earlier, name) != earlier) continue;
            const auto known = std::find_if(metafunctions.begin(), metafunctions.end(),
                [&](const metafunction& candidate) { return candidate.name == name; });
            // The metafunction that `name` misspells, within two edits.
            auto nearest = std::string_view{};
            for (const auto& candidate : metafunctions) {
                const auto distance = detail::edit_distance(name, candidate.name);
                if (distance <= 2 && distance < name.size() &&
                    (nearest.empty() ||
                     distance < detail::edit_distance(name, nearest))) {
                    nearest = candidate.name;
                }
            }
            diagnostics.push_back({
                "unsupported-metaclass", diagnostic_severity::error, named_at,
                "'@" + name + "' " + (known == metafunctions.end()
                    ? "is not supported" +
                          (nearest.empty() ? std::string{}
                                           : " - did you mean '@" + std::string{nearest} + "'?")
                    : "requires '-experiment=" +
                          std::string{all_experiments[known->experiment->index()].name} + "'")});
            continue;
        }
        // Applied again with the same arguments, it would generate its members twice.
        const auto arguments_at = [&](std::size_t index) {
            return index < declaration.metaclass_arguments.size()
                ? declaration.metaclass_arguments[index] : std::vector<std::string>{};
        };
        auto repeated = false;
        for (std::size_t other = 0; other < context.index; ++other) {
            repeated |= declaration.metaclasses[other] == name &&
                arguments_at(other) == arguments_at(context.index);
        }
        if (repeated) {
            diagnostics.push_back({
                "metafunction-repeated", diagnostic_severity::error, named_at,
                "'@" + name + "' is applied twice"});
            continue;
        }
        // An argument no metafunction reads is a mistake, often template
        // parameters written without a space before the `<`.
        if (const auto arguments = arguments_at(context.index);
            arguments.size() > found->arguments) {
            diagnostics.push_back({
                "metafunction-argument", diagnostic_severity::error,
                context.argument_span(found->arguments),
                "'@" + name + "' takes " +
                    (found->arguments == 0 ? std::string{"no arguments"} : "one argument") +
                    ", and '" + arguments[found->arguments] + "' would be ignored" +
                    (found->arguments == 0 ? "; template parameters follow a space, as in '@" +
                                                 name + " <T> type'"
                                           : "")});
        }
        context.name = name;
        if (found->apply == nullptr) continue;
        auto present = std::set<symbol_id>{};
        for (const auto& member : declaration.members) present.insert(member.symbol);
        found->apply(context);
        for (auto& member : declaration.members) {
            if (member.symbol != invalid_symbol && !present.contains(member.symbol)) {
                member.generated_by = name;
            }
        }
        for (const auto& member : declaration.members) {
            if (member.is_generated && !earlier.contains(member.name)) {
                generated_by.try_emplace(member.name, name);
            }
        }
    }
    // A function another metafunction generates, as `@hashable`'s `hash`, is
    // the type's own, which `@delegate` does not forward, also when applied
    // first.
    auto generated_names = std::set<std::string, std::less<>>{};
    for (const auto& member : declaration.members) {
        if (!member.generated_by.empty() && member.generated_by != "delegate") {
            generated_names.insert(member.name);
        }
    }
    std::erase_if(declaration.members, [&](const ir_declaration& member) {
        return member.generated_by == "delegate" && generated_names.contains(member.name);
    });
    check_generated_names(declaration, generated_by, diagnostics);
    check_virtual_overloads(program, aliases, declaration, parent, diagnostics);
    check_overrides(program, aliases, declaration, parent, diagnostics);
    add_defaulted_equality(program, declaration, parent);
    if (declaration.printed) add_printed_members(declaration, written);
    switch (context.generation) {
    case member_generation::all:
        finish_type(program, context.aliases, declaration, parent, diagnostics);
        break;
    case member_generation::initialization:
        apply_member_initialization(program, context.aliases, declaration, diagnostics);
        apply_moves_from_that(program, declaration);
        mark_postfix_counterparts(declaration);
        mark_zero_argument_constructors(declaration);
        break;
    case member_generation::memberwise:
        // A `@struct` whose copy and move members a later metafunction
        // generates is no aggregate, so it gets the memberwise constructor and
        // every generated member.
        if (has_constructor_with_that(declaration)) {
            if (std::none_of(declaration.members.begin(), declaration.members.end(),
                             is_base_member)) {
                add_memberwise_constructor(program, declaration);
            }
            finish_type(program, context.aliases, declaration, parent, diagnostics);
        }
        else apply_member_initialization(program, context.aliases, declaration, diagnostics);
        break;
    case member_generation::none:
        break;
    }
    if (context.generation != member_generation::none) {
        add_virtual_destructor(program, declaration,
            context.generation == member_generation::initialization ||
                (context.generation == member_generation::memberwise &&
                 !has_constructor_with_that(declaration)));
    }
}

// The declaration list holding the declaration with symbol `id`, and its index there.
auto locate(std::vector<ir_declaration>& declarations, symbol_id id)
    -> std::pair<std::vector<ir_declaration>*, std::size_t> {
    for (auto index = std::size_t{0}; index < declarations.size(); ++index) {
        if (declarations[index].symbol == id) return {&declarations, index};
        if (auto found = locate(declarations[index].members, id); found.first != nullptr) {
            return found;
        }
    }
    return {nullptr, 0};
}

}

auto sealed_derived_types(const ir_program& program, const ir_declaration& base,
                          std::vector<const ir_declaration*>* elsewhere)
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
            else if (elsewhere != nullptr) elsewhere->push_back(type);
        }
    }
    return result;
}

auto metafunction_names(const experiment_set& experiments) -> std::vector<std::string_view> {
    auto result = std::vector<std::string_view>{};
    for (const auto& value : metafunctions) {
        if (!value.experiment || experiments.enabled(*value.experiment)) result.push_back(value.name);
    }
    return result;
}

auto apply_reflection(ir_program input, const experiment_set& experiments) -> reflection_result {
    auto result = reflection_result{std::move(input), {}};
    auto& program = result.program;
    // The functions the source declares, other than members of a type with
    // an unsupported metafunction, which might have given them their bodies.
    auto declared_functions = std::vector<symbol_id>{};
    auto unjudged = std::vector<symbol_id>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (value.kind == declaration_kind::function && value.symbol != invalid_symbol) {
            declared_functions.push_back(value.symbol);
        }
        if (std::any_of(value.metaclasses.begin(), value.metaclasses.end(),
                [&](const std::string& name) { return !find_metafunction(name, experiments); })) {
            for (const auto& member : value.members) unjudged.push_back(member.symbol);
        }
    });
    std::erase_if(declared_functions, [&](symbol_id symbol) {
        return std::find(unjudged.begin(), unjudged.end(), symbol) != unjudged.end();
    });
    std::sort(declared_functions.begin(), declared_functions.end());
    apply_autodiff(program, experiments, result.diagnostics);
    const auto traits = experiments.enabled("trait") ? collect_traits(program) : trait_table{};
    auto aliases = alias_names{};
    const auto add_alias = [&](const ir_declaration& value) {
        if (value.kind == declaration_kind::type && !value.alias.empty()) aliases.insert(value.name);
    };
    ir_detail::visit_declarations(program.declarations, add_alias);
    ir_detail::visit_declarations(program.included, add_alias);
    auto namespace_members = std::vector<std::pair<ir_declaration*, ir_declaration>>{};
    auto surrounding = std::vector<std::pair<symbol_id, surrounding_declarations>>{};
    auto reflected = std::set<symbol_id>{};
    auto partially_ordered = partially_ordered_types{};
    // Each declaration after its members, so a type's nested types are complete.
    const auto visit = [&](const auto& self, std::vector<ir_declaration>& declarations,
                           ir_declaration* parent) -> void {
        for (auto& declaration : declarations) {
            declaration.printed = declaration.kind == declaration_kind::type &&
                ((parent != nullptr && parent->printed) || has_metaclass(declaration, "print"));
            self(self, declaration.members, &declaration);
            if (declaration.kind == declaration_kind::type) {
                reflect_type(program, declaration, parent, namespace_members, surrounding,
                             reflected, traits, aliases, partially_ordered, experiments,
                             result.diagnostics);
                continue;
            }
            for (std::size_t index = 0; index < declaration.metaclasses.size(); ++index) {
                result.diagnostics.push_back({
                    "metafunction-requires-type", diagnostic_severity::error,
                    index < declaration.metaclass_spans.size()
                        ? declaration.metaclass_spans[index] : declaration.span,
                    "'@" + declaration.metaclasses[index] +
                        "' can only be applied to a type declaration"});
            }
        }
    };
    visit(visit, program.declarations, nullptr);
    // Namespaces are not inside types, so no member vector holding one changed.
    for (auto& [target, member] : namespace_members) {
        add_member(program, *target, std::move(member));
    }
    for (auto& [around, declarations] : surrounding) {
        const auto [siblings, index] = locate(program.declarations, around);
        const auto* preceding = find_symbol(program, around);
        if (siblings == nullptr || preceding == nullptr) continue;
        for (auto* inserted : {&declarations.before, &declarations.after}) {
            for (auto& declaration : *inserted) {
                if (declaration.symbol != invalid_symbol) continue;
                declaration.symbol = add_symbol(program, {
                    invalid_symbol, declaration.name, declaration.kind, preceding->parent, 0,
                    declaration.type, declaration.span, true});
            }
        }
        const auto position = static_cast<std::ptrdiff_t>(index);
        siblings->insert(siblings->begin() + position + 1,
                         std::make_move_iterator(declarations.after.begin()),
                         std::make_move_iterator(declarations.after.end()));
        siblings->insert(siblings->begin() + position,
                         std::make_move_iterator(declarations.before.begin()),
                         std::make_move_iterator(declarations.before.end()));
    }
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        // A function the source declares without a body is virtual, or a
        // member defaultable as Cpp1's `= default`.
        if (value.kind == declaration_kind::function && value.body.empty() &&
            std::binary_search(declared_functions.begin(), declared_functions.end(),
                               value.symbol) &&
            !value.function_statements &&
            ((value.name != "operator==" && value.name != "operator<=>") ||
             value.scope != declaration_scope::type_scope) &&
            (value.parameters.empty() ||
             (value.parameters.front().this_specifier != virtual_specifier::virtual_function &&
              value.parameters.front().this_specifier != virtual_specifier::override_function))) {
            result.diagnostics.push_back({
                "missing-function-body", diagnostic_severity::error, value.span,
                "a function must have a body ('=' initializer), unless it is virtual (has a "
                "'virtual this' parameter) or is a defaultable member (operator== or operator<=>)"});
        }
        // Contracts are checked in a body, so a pure virtual or defaulted
        // function would drop them.
        else if (value.kind == declaration_kind::function && !value.contracts.empty() &&
            value.body.empty() && !value.function_statements && value.cpp1_body.empty()) {
            result.diagnostics.push_back({
                "contract-without-body", diagnostic_severity::error, value.span,
                "a function without a body cannot have contracts, which are checked in its "
                "body"});
        }
        // `++` and `--` update their operand in place (common.md), and the
        // postfix form is generated.
        if (value.kind == declaration_kind::function &&
            (value.name == "operator++" || value.name == "operator--") &&
            (value.parameters.size() != 1 ||
             value.parameters.front().passing != passing_style::inout)) {
            result.diagnostics.push_back({
                "increment-parameters", diagnostic_severity::error, value.span,
                "an " + value.name + " must have a single 'inout' parameter; its postfix form "
                "is generated"});
        }
        // `&&`, `||` and `,` would lose their sequencing and short-circuiting,
        // and unary `&` its built-in meaning.
        if (value.kind == declaration_kind::function &&
            (value.name == "operator&&" || value.name == "operator||" ||
             value.name == "operator," ||
             (value.name == "operator&" && value.parameters.size() < 2))) {
            result.diagnostics.push_back({
                "operator-overload", diagnostic_severity::error, value.span,
                "overloading '" + value.name + "' is not allowed"});
        }
        if (value.kind == declaration_kind::function &&
            (value.name == "operator==" || value.name == "operator<=>") &&
            value.body.source() == "default") {
            result.diagnostics.push_back({
                "comparison-default", diagnostic_severity::error, value.span,
                "Cpp2 has no '= default' - an '" + value.name + "' without a body is "
                "memberwise by default"});
        }
        // Cpp1 does not allow a virtual function to deduce its return type,
        // also one declared `-> const _`, `-> *_` or `-> forward const _`.
        if (const auto form = return_form_of(value);
            value.kind == declaration_kind::function && !value.parameters.empty() &&
            value.parameters.front().this_specifier != virtual_specifier::none &&
            form != return_form::implicit_void &&
            ((form != return_form::declared && form != return_form::declared_forwarding) ||
             value.type.core().is_wildcard())) {
            result.diagnostics.push_back({
                "virtual-deduced-return", diagnostic_severity::error, value.span,
                "a virtual function cannot deduce its return type; declare it, as in "
                "'f: (virtual this) -> int = 1;'"});
        }
        // Template parameters, a `forward` parameter, a parameter pack whose
        // type expands no enclosing class's pack, or a deduced parameter type
        // make a template, which Cpp1 does not allow to be virtual.
        if (value.kind == declaration_kind::function && !value.parameters.empty() &&
            value.parameters.front().this_specifier != virtual_specifier::none &&
            (!value.template_parameters.empty() ||
             std::any_of(std::next(value.parameters.begin()), value.parameters.end(),
                 [&](const parameter& item) {
                     return item.passing == passing_style::forward ||
                         (item.is_variadic &&
                          std::ranges::none_of(value.enclosing_packs, [&](const auto& name) {
                              return expands_name(item.type, name);
                          })) ||
                         (item.type.core().is_wildcard() && item.name != "that");
                 }))) {
            result.diagnostics.push_back({
                "virtual-template", diagnostic_severity::error, value.span,
                "a virtual function cannot be a template, which template parameters, a "
                "'forward' parameter, a parameter pack or a deduced parameter type make it"});
        }
        // Each class would declare its own result type, which Cpp1 rejects
        // as an invalid covariant return type.
        if (value.kind == declaration_kind::function && !value.parameters.empty() &&
            value.parameters.front().this_specifier != virtual_specifier::none &&
            !value.named_returns.empty()) {
            result.diagnostics.push_back({
                "virtual-named-returns", diagnostic_severity::error, value.span,
                "a virtual function cannot have named return values; declare a return type, as in "
                "'f: (virtual this) -> std::pair<int, int>'"});
        }
        // A deduced parameter's default function expression is a value of
        // its closure type, made without the values a capture would hold.
        for (const auto& item : value.parameters) {
            const auto* expression = value.kind == declaration_kind::function
                ? find_function_expression(program.function_expressions, closure_default(item))
                : nullptr;
            if (expression == nullptr || expression->captures.empty()) continue;
            result.diagnostics.push_back({
                "deduced-default-capture", diagnostic_severity::error, item.name_span,
                "the function expression that is the default of deduced parameter '" +
                    item.name + "' cannot capture, since its closure type is the parameter's "
                    "type - name the object without '$', or declare the parameter's type, such as "
                    "a 'std::function'"});
        }
    });
    mark_free_postfix_counterparts(program);
    seal_hierarchies(program, result.diagnostics);
    if (experiments.enabled("trait")) check_trait_uses(program, traits, result.diagnostics);
    return result;
}

}
