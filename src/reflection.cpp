#include <cppfrontier/pipeline.hpp>

#include "autodiff_metafunction.hpp"
#include "cpp1_text.hpp"
#include "declaration_rules.hpp"
#include "diagnostic_codes.hpp"
#include "generated_members.hpp"
#include "ir_walk.hpp"
#include "metafunction_names.hpp"
#include "passing_words.hpp"
#include "regex_metafunction.hpp"
#include "trait_metafunction.hpp"
#include "metafunctions/delegate.hpp"
#include "metafunctions/distinct_types.hpp"
#include "metafunctions/enums.hpp"
#include "metafunctions/generated_text.hpp"
#include "metafunctions/interfaces.hpp"
#include "metafunctions/member_checks.hpp"
#include "metafunctions/member_initialization.hpp"
#include "metafunctions/metafunction.hpp"
#include "metafunctions/ordering.hpp"
#include "metafunctions/special_members.hpp"
#include "metafunctions/sum_types.hpp"
#include "metafunctions/type_lookup.hpp"
#include "metafunctions/type_rules.hpp"
#include "metafunctions/value_set.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier {

using namespace reflection_detail;

namespace {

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
    if (!has_metafunction(declaration, metafunction_name::singleton)) {
        generate_value_set(program, aliases, declaration, unassignable.empty());
    }
    if (has_metafunction(declaration, metafunction_name::interface)) {
        for (auto& member : declaration.members) {
            if (is_copy_or_move(member)) member.access = access_kind::protected_access;
        }
    }
    // A metafunction that generates the assignments cannot assign a base
    // without one, as it cannot a `const` member; a written one may leave it.
    const auto copier = std::ranges::find_if(declaration.metafunctions, [](const std::string& name) {
        return name == metafunction_name::copyable || name == metafunction_name::basic_value ||
            name == metafunction_name::value || name == metafunction_name::weakly_ordered_value || name == metafunction_name::partially_ordered_value;
    }, &metafunction_use::name);
    if (!unassignable.empty() && copier != declaration.metafunctions.end() &&
        !has_assignment(declaration)) {
        const auto base = std::ranges::find_if(declaration.members, [&](const ir_declaration& member) {
            return is_base_member(member) && member.type.text == unassignable;
        });
        diagnostics.push_back({generated_assignment_member_code, diagnostic_severity::error,
            base != declaration.members.end() ? base->span : declaration.span,
            "the base '" + unassignable + "' has no assignment, so the 'operator=: (inout "
            "this, that)' that @" + copier->name + " generates cannot assign it - "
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
                diagnostics.push_back({generated_assignment_member_code,
                    diagnostic_severity::error,
                    base != declaration.members.end() ? base->span : declaration.span,
                    "the base '" + unassignable + "' has no assignment, so the '" +
                        assignment_signature(function) + "' that @" + metafunction +
                        " generates cannot assign it"});
                break;
            }
            diagnostics.push_back({generated_assignment_member_code, diagnostic_severity::error,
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
    add_1.body = parsed_expression{"x+1", {}};
    context.state.namespace_members.emplace_back(parent, std::move(add_1));
}

// `@regex`: each regex data member becomes a matcher type and its object.
auto apply_regex_members(metafunction_context& context) -> void {
    add_generated_members(context.state.program, context.type,
                          apply_regex(context.type, context.state.diagnostics),
                          context.state.experiments, context.state.diagnostics);
    reflect_generated_types(context);
}

// `@trait`, with the types generated around it reflected.
auto apply_trait_type(metafunction_context& context) -> void {
    auto generated = apply_trait(context.state.program, context.type, context.parent,
                                 context.state.traits, context.state.experiments, context.state.diagnostics);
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
    context.state.surrounding.emplace_back(context.type.symbol, std::move(generated));
    context.lower(member_generation::none);
}

// `@impl<Trait>` and `@impl<Trait, Type>`.
auto apply_implementation(metafunction_context& context) -> void {
    const auto path = declaration_path(context.state.program.declarations, context.type);
    const auto in_template = std::any_of(path.begin(), path.end(),
        [&](const ir_declaration* enclosing) {
            return enclosing != &context.type && !enclosing->template_parameters.empty();
        });
    if (auto functions = apply_impl(context.state.program, context.type, context.parent,
                                    context.index, in_template, context.state.traits,
                                    context.state.experiments, context.state.diagnostics)) {
        context.state.surrounding.emplace_back(context.type.symbol, std::move(*functions));
        context.lower(member_generation::none);
    }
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

// The supported metafunctions. `@autodiff` is applied to the whole program
// before the others, and `@print` by the translator after them.
constexpr auto metafunctions = std::to_array<metafunction>({
    {metafunction_name::ordered, apply_ordered_value},
    {metafunction_name::weakly_ordered, apply_ordered_value},
    {metafunction_name::partially_ordered, apply_ordered_value},
    {metafunction_name::value, apply_ordered_value},
    {metafunction_name::weakly_ordered_value, apply_ordered_value},
    {metafunction_name::partially_ordered_value, apply_ordered_value},
    {metafunction_name::basic_value, apply_basic_value},
    {metafunction_name::copyable, apply_copyable},
    {metafunction_name::copy_constructible, apply_copy_constructible},
    {metafunction_name::hashable, apply_hashable},
    {metafunction_name::interface, apply_interface},
    {metafunction_name::polymorphic_base, apply_polymorphic_base},
    {metafunction_name::singleton, apply_singleton},
    {metafunction_name::linear, apply_linear, experiment_id{"linear"}, 1},
    {metafunction_name::noncopyable, apply_noncopyable},
    {metafunction_name::encapsulated, apply_encapsulated},
    {metafunction_name::cpp1_rule_of_zero, apply_cpp1_rule_of_zero},
    {metafunction_name::struct_type, apply_struct, std::nullopt, 1},
    {metafunction_name::enum_type, apply_enum, std::nullopt, 1},
    {metafunction_name::flag_enum, apply_enum, std::nullopt, 1},
    {metafunction_name::union_type, apply_union},
    {metafunction_name::adt, apply_adt},
    {metafunction_name::regex, apply_regex_members},
    {metafunction_name::newtype, apply_newtype, experiment_id{"newtype"}, 1},
    {metafunction_name::quantity, apply_newtype, experiment_id{"newtype"}, 1},
    {metafunction_name::unit, apply_unit, experiment_id{"newtype"}, any_arguments},
    {metafunction_name::sample_traverser, apply_sample_traverser},
    {metafunction_name::trait, apply_trait_type, experiment_id{"trait"}},
    {metafunction_name::impl, apply_implementation, experiment_id{"trait"}, any_arguments},
    {metafunction_name::delegate, apply_delegate, experiment_id{"delegate"}, any_arguments},
    {metafunction_name::sealed, apply_sealed},
    {metafunction_name::autodiff, nullptr, std::nullopt, any_arguments},
    {metafunction_name::print, nullptr},
});

auto find_metafunction(std::string_view name, const experiment_set& experiments)
    -> const metafunction* {
    const auto found = std::find_if(metafunctions.begin(), metafunctions.end(),
        [name](const metafunction& candidate) { return candidate.name == name; });
    if (found == metafunctions.end()) return nullptr;
    return !found->experiment || experiments.enabled(*found->experiment) ? &*found : nullptr;
}

// Marks each type with `@print` or nested in one, `within` one or not.
auto mark_printed(std::vector<ir_declaration>& declarations, bool within) -> void {
    for (auto& declaration : declarations) {
        const auto printed = declaration.kind == declaration_kind::type &&
            (within || has_metafunction(declaration, metafunction_name::print));
        if (printed) declaration.printed.emplace();
        mark_printed(declaration.members, printed);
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
        if (!kept) type.printed->replaced.push_back(span);
    }
    auto parsed = std::set<symbol_id>{};
    for (const auto& printed : type.printed->generated) {
        parsed.insert(printed.symbols.begin(), printed.symbols.end());
    }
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
            text += std::string{passing_word(parameter.passing)} + " " + parameter.name;
            if (parameter.name != "this" && parameter.name != "that") {
                text += ": " + parameter.type.text;
            }
        }
        text += ")";
        if (!member.type.text.empty() && member.type.text != "void") {
            text += " -> " + member.type.text;
        }
        text += special || member.name == "operator=" ? " = { }" : ";";
        type.printed->generated.push_back({std::move(text), std::nullopt, {member.symbol}});
    }
}

// Classifies the special members of the type `declaration`, applies its
// metafunctions in the order written, each to the type as the ones before it
// left it, and then generates what they leave to be generated.
auto reflect_type(reflection_state& state, ir_declaration& declaration, ir_declaration* parent) -> void {
    // A generated type has no symbol yet, and is reflected once where it is added.
    if (declaration.symbol != invalid_symbol && !state.reflected.insert(declaration.symbol).second) {
        return;
    }
    auto& program = state.program;
    auto& diagnostics = state.diagnostics;
    const auto& aliases = state.aliases;
    const auto& experiments = state.experiments;
    classify_special_members(program, parent, declaration, diagnostics);
    auto context = metafunction_context{state, declaration, parent, {}};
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
    for (const auto& use : declaration.metafunctions) {
        const auto& name = use.name;
        context.index = static_cast<std::size_t>(&use - declaration.metafunctions.data());
        const auto earlier_uses = std::span{declaration.metafunctions}.first(context.index);
        const auto* found = find_metafunction(name, experiments);
        if (found == nullptr) {
            // Reported once for each name.
            if (std::ranges::find(earlier_uses, name, &metafunction_use::name) != earlier_uses.end()) {
                continue;
            }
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
                "unsupported-metaclass", diagnostic_severity::error, use.span,
                "'@" + name + "' " + (known == metafunctions.end()
                    ? "is not supported" +
                          (nearest.empty() ? std::string{}
                                           : " - did you mean '@" + std::string{nearest} + "'?")
                    : "requires '-experiment=" +
                          std::string{all_experiments[known->experiment->index()].name} + "'")});
            continue;
        }
        // Applied again with the same arguments, it would generate its members twice.
        if (std::ranges::any_of(earlier_uses, [&](const metafunction_use& other) {
                return other.name == name && other.has_arguments_of(use);
            })) {
            diagnostics.push_back({
                "metafunction-repeated", diagnostic_severity::error, use.span,
                "'@" + name + "' is applied twice"});
            continue;
        }
        // An argument no metafunction reads is a mistake, often template
        // parameters written without a space before the `<`.
        if (use.arguments.size() > found->arguments) {
            const auto& ignored = use.arguments[found->arguments];
            diagnostics.push_back({
                metafunction_argument_code, diagnostic_severity::error,
                ignored.span,
                "'@" + name + "' takes " +
                    (found->arguments == 0 ? std::string{"no arguments"} : "one argument") +
                    ", and '" + ignored.text + "' would be ignored" +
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
        if (!member.generated_by.empty() && member.generated_by != metafunction_name::delegate) {
            generated_names.insert(member.name);
        }
    }
    std::erase_if(declaration.members, [&](const ir_declaration& member) {
        return member.generated_by == metafunction_name::delegate && generated_names.contains(member.name);
    });
    check_generated_names(declaration, generated_by, diagnostics);
    check_virtual_overloads(program, aliases, declaration, parent, diagnostics);
    check_overrides(program, aliases, declaration, parent, diagnostics);
    add_defaulted_equality(program, declaration, parent);
    if (declaration.printed) add_printed_members(declaration, written);
    switch (context.generation) {
    case member_generation::all:
        finish_type(program, aliases, declaration, parent, diagnostics);
        break;
    case member_generation::initialization:
        apply_member_initialization(program, aliases, declaration, diagnostics);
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
            finish_type(program, aliases, declaration, parent, diagnostics);
        }
        else apply_member_initialization(program, aliases, declaration, diagnostics);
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

namespace reflection_detail {

auto leaves_type_copyable(metafunction_context& context) -> bool {
    if (context.generation != member_generation::initialization &&
        context.generation != member_generation::memberwise) {
        return false;
    }
    context.state.diagnostics.push_back({
        metafunction_combination_code, diagnostic_severity::error, context.type.span,
        "'@" + std::string{context.name} + "' cannot follow '@" +
            std::string{context.lowered_by} + "', which leaves the type copyable"});
    return true;
}

auto reflect_nested(metafunction_context& context, ir_declaration& type, ir_declaration* parent)
    -> void {
    for (auto& member : type.members) {
        if (member.kind == declaration_kind::type) reflect_nested(context, member, &type);
    }
    reflect_type(context.state, type, parent);
}

auto reflect_generated_types(metafunction_context& context) -> void {
    for (auto& member : context.type.members) {
        if (member.is_generated && member.kind == declaration_kind::type) {
            reflect_nested(context, member, &context.type);
        }
    }
}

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
        if (std::ranges::any_of(value.metafunctions, [&](const metafunction_use& use) {
                return !find_metafunction(use.name, experiments);
            })) {
            for (const auto& member : value.members) unjudged.push_back(member.symbol);
        }
    });
    std::erase_if(declared_functions, [&](symbol_id symbol) {
        return std::find(unjudged.begin(), unjudged.end(), symbol) != unjudged.end();
    });
    std::sort(declared_functions.begin(), declared_functions.end());
    mark_printed(program.declarations, false);
    apply_autodiff(program, experiments, result.diagnostics);
    auto state = reflection_state{program, experiments, result.diagnostics,
                                  experiments.enabled("trait") ? collect_traits(program) : trait_table{}};
    const auto add_alias = [&](const ir_declaration& value) {
        if (value.kind == declaration_kind::type && !value.alias.empty()) {
            state.aliases.insert(value.name);
        }
    };
    ir_detail::visit_declarations(program.declarations, add_alias);
    ir_detail::visit_declarations(program.included, add_alias);
    // Each declaration after its members, so a type's nested types are complete.
    const auto visit = [&](const auto& self, std::vector<ir_declaration>& declarations,
                           ir_declaration* parent) -> void {
        for (auto& declaration : declarations) {
            self(self, declaration.members, &declaration);
            if (declaration.kind == declaration_kind::type) {
                reflect_type(state, declaration, parent);
                continue;
            }
            for (const auto& use : declaration.metafunctions) {
                result.diagnostics.push_back({
                    "metafunction-requires-type", diagnostic_severity::error, use.span,
                    "'@" + use.name +
                        "' can only be applied to a type declaration"});
            }
        }
    };
    visit(visit, program.declarations, nullptr);
    // Namespaces are not inside types, so no member vector holding one changed.
    for (auto& [target, member] : state.namespace_members) {
        add_member(program, *target, std::move(member));
    }
    for (auto& [around, declarations] : state.surrounding) {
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
    check_reflected_declarations(program, declared_functions, result.diagnostics);
    mark_free_postfix_counterparts(program);
    seal_hierarchies(program, result.diagnostics);
    if (experiments.enabled("trait")) {
        check_trait_uses(program, state.traits, result.diagnostics);
        declare_trait_operators(program, state.traits, experiments, result.diagnostics);
    }
    return result;
}

}
